#pragma once

/// @file export_table.hpp
/// @brief Export registration as data: constexpr rows bound to a context,
///        and per-DLL wrappers that treat every kind of entry alike.
///
/// A registration function used to push one std::function per export. A
/// table is the same list as data: each row names an export, its ordinal and
/// x86 stdcall bytes, and a plain function `void(void* ctx, Marshaler&)`
/// generated from the implementation (Bind). append_rows binds a table to
/// its context object and appends the entries in row order, so the thunk
/// addresses (which follow the order of DllExports::entries) do not move.
///

#include "winapi/core/thunk_registry.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace vitreo::winapi {

// =============================================================================
// Rows
// =============================================================================

/// Which guest bitness a row is registered for.
enum class Bits : u8 { X86 = 1, X64 = 2, Both = 3 };

/// Bind<F>::call is the HostFn for implementation F; Bind<F>::Ctx is the
/// context type F needs (void when it needs none). The four shapes:
///
///   void f(Marshaler&)                 Ctx = void
///   void f(C&, Marshaler&)             Ctx = C
///   void f(Marshaler&, C&)             Ctx = C      impl_X(m, mgr)
///   void (C::*)(Marshaler&)            Ctx = C      mgr.impl_X(m)
///
/// (and a const member function, with Ctx = C). Anything else -- another
/// return type, extra parameters, an overloaded name -- gets a named static
/// function of one of these shapes.
template <auto F>
struct Bind;

template <void (*F)(Marshaler&)>
struct Bind<F> {
    using Ctx = void;
    static void call(void* /*ctx*/, Marshaler& m) { F(m); }
};

template <class C, void (*F)(C&, Marshaler&)>
struct Bind<F> {
    using Ctx = C;
    static void call(void* ctx, Marshaler& m) { F(*static_cast<C*>(ctx), m); }
};

template <class C, void (*F)(Marshaler&, C&)>
struct Bind<F> {
    using Ctx = C;
    static void call(void* ctx, Marshaler& m) { F(m, *static_cast<C*>(ctx)); }
};

template <class C, void (C::*F)(Marshaler&)>
struct Bind<F> {
    using Ctx = C;
    static void call(void* ctx, Marshaler& m) { (static_cast<C*>(ctx)->*F)(m); }
};

template <class C, void (C::*F)(Marshaler&) const>
struct Bind<F> {
    using Ctx = C;
    static void call(void* ctx, Marshaler& m) {
        (static_cast<const C*>(ctx)->*F)(m);
    }
};

/// One export of a table whose context is a `Ctx` (void: no context).
template <class Ctx>
struct ExportRow {
    std::string_view name;
    u16 ordinal;
    u16 stdcall_bytes;
    Bits bits{Bits::Both};
    InChainClass in_chain{InChainClass::None};
    bool internal{false};
    HostFn fn;
};

/// A row for implementation F in a table of context Ctx:
///   row<Ws2Manager, impl_bind>("bind", 2, 12)
/// F must need no context or exactly a Ctx.
template <class Ctx, auto F>
consteval ExportRow<Ctx> row(std::string_view name, u16 ordinal,
                             u16 stdcall_bytes, Bits bits = Bits::Both) {
    static_assert(std::is_void_v<typename Bind<F>::Ctx> ||
                      std::is_same_v<typename Bind<F>::Ctx, Ctx>,
                  "row<Ctx, F>: F takes a different context than the table's");
    return {name, ordinal, stdcall_bytes, bits, InChainClass::None, false,
            &Bind<F>::call};
}

/// row<Ctx, F>(...) as an internal entry (ExportEntry::internal).
template <class Ctx, auto F>
consteval ExportRow<Ctx> internal_row(std::string_view name, u16 ordinal,
                                      u16 stdcall_bytes,
                                      Bits bits = Bits::Both) {
    ExportRow<Ctx> r = row<Ctx, F>(name, ordinal, stdcall_bytes, bits);
    r.internal = true;
    return r;
}

/// @p r with its in-chain class set (ExportEntry::in_chain: from the export's
/// documented contract, never from a run).
template <class Ctx>
consteval ExportRow<Ctx> with_in_chain(ExportRow<Ctx> r, InChainClass cls) {
    r.in_chain = cls;
    return r;
}

namespace export_detail {

/// A table with a bitness-specific row was appended without the guest's
/// bitness: ends the process (registration runs once, at startup).
[[noreturn]] inline void abort_bitness_needed(std::string_view row) noexcept {
    std::fprintf(stderr,
                 "[vitreo] BUG append_rows: row %.*s is bitness-specific but "
                 "no guest bitness was passed\n",
                 static_cast<int>(row.size()), row.data());
    std::fflush(stderr);
    std::abort();
}

template <class Ctx>
void append_rows_bound(DllExports& out, std::span<const ExportRow<Ctx>> rows,
                       void* ctx, const std::shared_ptr<const void>& keepalive,
                       std::optional<bool> is64) {
    for (const ExportRow<Ctx>& r : rows) {
        if (!is64.has_value()) {
            if (r.bits != Bits::Both) abort_bitness_needed(r.name);
        } else {
            const Bits want = *is64 ? Bits::X64 : Bits::X86;
            if ((static_cast<u8>(r.bits) & static_cast<u8>(want)) == 0) continue;
        }
        ExportEntry e{std::string(r.name), r.ordinal,
                      ExportHandler{HostCall{r.fn, ctx}, keepalive},
                      r.stdcall_bytes};
        e.in_chain = r.in_chain;
        e.internal = r.internal;
        out.entries.push_back(std::move(e));
    }
}

template <class Ctx>
[[nodiscard]] void* context_pointer(Ctx& ctx) noexcept {
    return const_cast<void*>(static_cast<const void*>(&ctx));
}

}  // namespace export_detail

/// Append the rows of @p rows, in row order, each bound to @p ctx.
///
/// @p is64 is the guest's bitness: a row is taken when its Bits include it.
/// A registration function that has no bitness leaves it out; every row must
/// then be Bits::Both.
///
/// @p ctx is not owned: it must outlive the registry the entries end up in
/// (a manager of the RuntimeContext does).
template <class Ctx>
void append_rows(DllExports& out, std::span<const ExportRow<Ctx>> rows,
                 std::type_identity_t<Ctx>& ctx,
                 std::optional<bool> is64 = std::nullopt) {
    export_detail::append_rows_bound<Ctx>(out, rows, export_detail::context_pointer(ctx),
                                   nullptr, is64);
}
template <class Ctx, usize N>
void append_rows(DllExports& out, const ExportRow<Ctx> (&rows)[N],
                 std::type_identity_t<Ctx>& ctx,
                 std::optional<bool> is64 = std::nullopt) {
    export_detail::append_rows_bound<Ctx>(out, std::span<const ExportRow<Ctx>>(rows),
                                   export_detail::context_pointer(ctx), nullptr, is64);
}

/// As above for a context the table owns (a struct of the several objects
/// the old lambdas captured, or state they captured by value): every entry's
/// handler shares ownership of @p ctx, so a copy of an entry in another
/// DllExports keeps it alive too.
template <class Ctx>
void append_rows(DllExports& out, std::span<const ExportRow<Ctx>> rows,
                 std::shared_ptr<std::type_identity_t<Ctx>> ctx,
                 std::optional<bool> is64 = std::nullopt) {
    void* const pointer = export_detail::context_pointer(*ctx);
    export_detail::append_rows_bound<Ctx>(out, rows, pointer, std::move(ctx), is64);
}
template <class Ctx, usize N>
void append_rows(DllExports& out, const ExportRow<Ctx> (&rows)[N],
                 std::shared_ptr<std::type_identity_t<Ctx>> ctx,
                 std::optional<bool> is64 = std::nullopt) {
    void* const pointer = export_detail::context_pointer(*ctx);
    export_detail::append_rows_bound<Ctx>(out, std::span<const ExportRow<Ctx>>(rows),
                                   pointer, std::move(ctx), is64);
}

/// A table of implementations that need no context (ExportRow<void>).
inline void append_rows(DllExports& out, std::span<const ExportRow<void>> rows,
                        std::optional<bool> is64 = std::nullopt) {
    export_detail::append_rows_bound<void>(out, rows, nullptr, nullptr, is64);
}

// =============================================================================
// Wrappers
// =============================================================================

/// A per-DLL wrapper (a lock, a pump, a trace) as one function: it receives
/// the wrapped export's call and runs it with `inner(m)`.
using WrapFn = void (*)(void* wctx, HostCall inner, Marshaler& m);

/// What a wrapped entry's HostCall points at.
struct Wrapped {
    WrapFn wrap;
    void* wctx;
    HostCall inner;
    /// Owns what `inner.ctx` points at (the wrapped handler's keepalive).
    std::shared_ptr<const void> inner_keepalive;
};

inline void call_wrapped(void* node, Marshaler& m) {
    const auto* w = static_cast<const Wrapped*>(node);
    w->wrap(w->wctx, w->inner, m);
}

/// @p inner run through @p wrap. The result owns its Wrapped node and with
/// it @p inner's closure, so it can be copied into any DllExports. An empty
/// @p inner is wrapped like any other: calling it ends the process inside
/// the wrapper, as an empty std::function inside a wrapping lambda did.
[[nodiscard]] inline ExportHandler wrap_handler(ExportHandler inner,
                                                WrapFn wrap, void* wctx) {
    auto node = std::make_shared<Wrapped>(
        Wrapped{wrap, wctx, inner.call(), inner.keepalive()});
    const HostCall call{&call_wrapped, node.get()};
    return ExportHandler{call, std::move(node)};
}

/// wrap_each predicate: every entry, an empty handler included.
[[nodiscard]] inline bool wrap_every_entry(const ExportEntry& /*entry*/) {
    return true;
}

/// Replace the handler of every entry @p want accepts with that handler run
/// through @p wrap. Without @p want: every entry that has a handler. An
/// entry backed by a table row and one backed by a lambda are wrapped
/// identically. @p wctx is not owned and must outlive the registry.
///
/// An entry defined by its direct entry (ExportEntry::direct) has no handler
/// to wrap: wrapping it anyway (wrap_every_entry) makes register_dll refuse
/// its direct entry, as it always did.
inline void wrap_each(DllExports& exports, WrapFn wrap, void* wctx,
                      bool (*want)(const ExportEntry&) = nullptr) {
    for (ExportEntry& entry : exports.entries) {
        if (want != nullptr ? !want(entry) : !entry.handler) continue;
        entry.handler = wrap_handler(std::move(entry.handler), wrap, wctx);
    }
}

}  // namespace vitreo::winapi
