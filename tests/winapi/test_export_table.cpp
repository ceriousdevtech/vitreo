/// @file test_export_table.cpp
/// @brief HostCall, ExportHandler, table rows (export_table.hpp) and the
///        per-DLL wrappers: a table-backed entry and a lambda-backed one must
///        register, wrap and dispatch alike.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/core/export_table.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/core/thunk_registry.hpp>
#include <core/memory/guest_memory.hpp>

#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

// ---- implementations, one per Bind shape ------------------------------------

struct Counter {
    int free_calls{0};
    int ctx_first_calls{0};
    int ctx_last_calls{0};
    int member_calls{0};
    mutable int const_member_calls{0};

    void member(Marshaler&) { ++member_calls; }
    void const_member(Marshaler&) const { ++const_member_calls; }
};

int g_free_calls = 0;

void impl_free(Marshaler&) { ++g_free_calls; }
void impl_ctx_first(Counter& c, Marshaler&) { ++c.ctx_first_calls; }
void impl_ctx_last(Marshaler&, Counter& c) { ++c.ctx_last_calls; }

using Row = ExportRow<Counter>;

constexpr Row kShapes[] = {
    row<Counter, impl_free>("Free", 1, 0),
    row<Counter, impl_ctx_first>("CtxFirst", 2, 4),
    row<Counter, impl_ctx_last>("CtxLast", 3, 8),
    row<Counter, &Counter::member>("Member", 4, 12),
    row<Counter, &Counter::const_member>("ConstMember", 0, 16),
};

constexpr Row kBitness[] = {
    row<Counter, impl_ctx_last>("Both", 1, 4),
    row<Counter, impl_ctx_last>("Only32", 2, 8, Bits::X86),
    row<Counter, impl_ctx_last>("Only64", 3, 0, Bits::X64),
    internal_row<Counter, impl_ctx_last>("Internal", 0, 4),
    with_in_chain(row<Counter, impl_ctx_last>("InChain", 5, 4), InChainClass::A),
};

constexpr ExportRow<void> kNoContext[] = {
    row<void, impl_free>("Free", 7, 4),
};

std::vector<std::string> names_of(const DllExports& exports) {
    std::vector<std::string> names;
    for (const ExportEntry& e : exports.entries) names.push_back(e.name);
    return names;
}

// A closure that counts its own copies and destruction.
struct Tracked {
    std::shared_ptr<int> copies;
    std::shared_ptr<int> destroyed;
    int* calls;
    Tracked(std::shared_ptr<int> c, std::shared_ptr<int> d, int* n)
        : copies(std::move(c)), destroyed(std::move(d)), calls(n) {}
    Tracked(const Tracked& o)
        : copies(o.copies), destroyed(o.destroyed), calls(o.calls) {
        ++*copies;
    }
    Tracked(Tracked&& o) noexcept = default;
    ~Tracked() {
        if (destroyed) ++*destroyed;
    }
    void operator()(Marshaler&) const { ++*calls; }
};

class ExportTableTest : public ::testing::Test {
protected:
    static constexpr GuestAddr THUNK_BASE = 0x70000000;

    GuestMemory memory;
    Marshaler m{memory};
};

// ---- HostCall ---------------------------------------------------------------

TEST_F(ExportTableTest, HostCallIsTwoWordsAndTrivial) {
    static_assert(sizeof(HostCall) == 2 * sizeof(void*));
    static_assert(std::is_trivially_copyable_v<HostCall>);
    HostCall empty;
    EXPECT_FALSE(static_cast<bool>(empty));

    Counter c;
    const HostCall call{&Bind<impl_ctx_last>::call, &c};
    EXPECT_TRUE(static_cast<bool>(call));
    call(m);
    const HostCall* pointer = &call;
    (*pointer)(m);  // the dispatcher's call shape
    EXPECT_EQ(c.ctx_last_calls, 2);
}

// ---- ExportHandler ----------------------------------------------------------

TEST_F(ExportTableTest, HandlerFromLambdaOwnsTheClosure) {
    int calls = 0;
    ExportHandler handler = [&calls](Marshaler&) { ++calls; };
    EXPECT_TRUE(static_cast<bool>(handler));
    EXPECT_NE(handler.keepalive(), nullptr);
    handler(m);
    handler.call()(m);
    EXPECT_EQ(calls, 2);
}

TEST_F(ExportTableTest, HandlerFromHostCallOwnsNothing) {
    Counter c;
    ExportHandler handler = HostCall{&Bind<&Counter::member>::call, &c};
    EXPECT_TRUE(static_cast<bool>(handler));
    EXPECT_EQ(handler.keepalive(), nullptr);
    handler(m);
    EXPECT_EQ(c.member_calls, 1);
    EXPECT_EQ(handler.call().ctx, &c);
}

TEST_F(ExportTableTest, HandlerFromFunctionPointerAndStdFunction) {
    g_free_calls = 0;
    ExportHandler from_function = impl_free;
    from_function(m);
    EXPECT_EQ(g_free_calls, 1);

    int calls = 0;
    ApiHandler function = [&calls](Marshaler&) { ++calls; };
    ExportHandler from_std_function = function;
    from_std_function(m);
    EXPECT_EQ(calls, 1);
}

TEST_F(ExportTableTest, EmptySourcesMakeAnEmptyHandler) {
    EXPECT_FALSE(static_cast<bool>(ExportHandler{}));
    EXPECT_FALSE(static_cast<bool>(ExportHandler{nullptr}));
    EXPECT_FALSE(static_cast<bool>(ExportHandler{HostCall{}}));
    EXPECT_FALSE(static_cast<bool>(ExportHandler{ApiHandler{}}));
    void (*null_function)(Marshaler&) = nullptr;
    EXPECT_FALSE(static_cast<bool>(ExportHandler{null_function}));
    EXPECT_TRUE(ExportHandler{} == nullptr);

    // An entry written the way make_direct_export and the tables write it.
    ExportEntry entry{"Empty", 0, ApiHandler{}, 4};
    EXPECT_FALSE(entry.handler);
    EXPECT_TRUE(!entry.handler);

    // Back to std::function: empty stays empty.
    const ExportHandler empty;
    const ApiHandler as_function = empty;
    EXPECT_FALSE(static_cast<bool>(as_function));
}

TEST_F(ExportTableTest, CopySharesTheClosure) {
    auto copies = std::make_shared<int>(0);
    auto destroyed = std::make_shared<int>(0);
    int calls = 0;
    {
        ExportHandler original = Tracked{copies, destroyed, &calls};
        const int copies_after_construction = *copies;
        ExportHandler copy = original;
        ExportEntry entry{"Copy", 0, original, 0};
        ExportEntry entry_copy = entry;
        // No copy of the closure: every handler calls the same object.
        EXPECT_EQ(*copies, copies_after_construction);
        EXPECT_EQ(copy.call().ctx, original.call().ctx);
        EXPECT_EQ(entry_copy.handler.call().ctx, original.call().ctx);
        original(m);
        copy(m);
        entry_copy.handler(m);
        EXPECT_EQ(calls, 3);
        const int destroyed_before = *destroyed;
        original = {};
        copy = {};
        entry = ExportEntry{};
        // The last handler still owns it.
        EXPECT_EQ(*destroyed, destroyed_before);
        entry_copy.handler(m);
        EXPECT_EQ(calls, 4);
    }
    EXPECT_GE(*destroyed, 1);
}

TEST_F(ExportTableTest, MoveLeavesTheSourceEmpty) {
    int calls = 0;
    ExportHandler source = [&calls](Marshaler&) { ++calls; };
    ExportHandler moved = std::move(source);
    EXPECT_FALSE(static_cast<bool>(source));  // NOLINT(bugprone-use-after-move)
    EXPECT_TRUE(static_cast<bool>(moved));
    ExportHandler assigned;
    assigned = std::move(moved);
    EXPECT_FALSE(static_cast<bool>(moved));  // NOLINT(bugprone-use-after-move)
    assigned(m);
    EXPECT_EQ(calls, 1);

    // A wrapper lambda written for std::function: `inner` is an
    // ExportHandler, and the entry it was moved out of reads as empty.
    ExportEntry entry{"Wrapped", 0, [&calls](Marshaler&) { ++calls; }, 0};
    entry.handler = [inner = std::move(entry.handler)](Marshaler& mm) {
        inner(mm);
        inner(mm);
    };
    entry.handler(m);
    EXPECT_EQ(calls, 3);
}

TEST_F(ExportTableTest, ConvertsToStdFunctionSharingTheClosure) {
    int calls = 0;
    const ExportHandler handler = [&calls](Marshaler&) { ++calls; };
    ApiHandler function = handler;
    ASSERT_TRUE(static_cast<bool>(function));
    function(m);
    handler(m);
    EXPECT_EQ(calls, 2);
}

// ---- append_rows ------------------------------------------------------------

TEST_F(ExportTableTest, AppendRowsBindsEveryShape) {
    g_free_calls = 0;
    Counter c;
    DllExports exports;
    append_rows(exports, kShapes, c, false);
    ASSERT_EQ(names_of(exports),
              (std::vector<std::string>{"Free", "CtxFirst", "CtxLast", "Member",
                                        "ConstMember"}));
    const u16 ordinals[] = {1, 2, 3, 4, 0};
    const u16 bytes[] = {0, 4, 8, 12, 16};
    for (usize i = 0; i < exports.entries.size(); ++i) {
        const ExportEntry& e = exports.entries[i];
        EXPECT_EQ(e.ordinal, ordinals[i]) << e.name;
        EXPECT_EQ(e.stdcall_bytes, bytes[i]) << e.name;
        EXPECT_FALSE(e.internal) << e.name;
        EXPECT_EQ(e.in_chain, InChainClass::None) << e.name;
        EXPECT_EQ(e.direct.fn, nullptr) << e.name;
        ASSERT_TRUE(static_cast<bool>(e.handler)) << e.name;
        EXPECT_EQ(e.handler.keepalive(), nullptr) << e.name;
        e.handler(m);
        call_export(e, m);
    }
    EXPECT_EQ(g_free_calls, 2);
    EXPECT_EQ(c.ctx_first_calls, 2);
    EXPECT_EQ(c.ctx_last_calls, 2);
    EXPECT_EQ(c.member_calls, 2);
    EXPECT_EQ(c.const_member_calls, 2);
}

TEST_F(ExportTableTest, AppendRowsFiltersByBitnessAndKeepsOrder) {
    Counter c;
    DllExports x86;
    x86.entries.push_back(ExportEntry{"Before", 0, [](Marshaler&) {}, 0});
    append_rows(x86, kBitness, c, false);
    EXPECT_EQ(names_of(x86),
              (std::vector<std::string>{"Before", "Both", "Only32", "Internal",
                                        "InChain"}));
    DllExports x64;
    append_rows<Counter>(x64, std::span<const Row>(kBitness), c, true);
    EXPECT_EQ(names_of(x64),
              (std::vector<std::string>{"Both", "Only64", "Internal", "InChain"}));
    EXPECT_TRUE(x64.entries[2].internal);
    EXPECT_EQ(x64.entries[3].in_chain, InChainClass::A);
    EXPECT_EQ(x64.entries[1].ordinal, 3);
    EXPECT_EQ(x64.entries[1].stdcall_bytes, 0);
}

TEST_F(ExportTableTest, AppendRowsWithoutBitnessTakesEveryRow) {
    Counter c;
    DllExports exports;
    append_rows(exports, kShapes, c);
    EXPECT_EQ(exports.entries.size(), std::size(kShapes));
}

TEST_F(ExportTableTest, AppendRowsWithoutContext) {
    g_free_calls = 0;
    DllExports exports;
    append_rows(exports, kNoContext, true);
    ASSERT_EQ(exports.entries.size(), 1u);
    EXPECT_EQ(exports.entries[0].ordinal, 7);
    exports.entries[0].handler(m);
    EXPECT_EQ(g_free_calls, 1);
}

TEST_F(ExportTableTest, OwnedContextLivesAsLongAsAnyEntry) {
    auto destroyed = std::make_shared<int>(0);
    struct Owned : Counter {
        std::shared_ptr<int> destroyed;
        ~Owned() { ++*destroyed; }
    };
    static constexpr ExportRow<Counter> kRows[] = {
        row<Counter, impl_ctx_last>("A", 0, 0),
        row<Counter, impl_ctx_last>("B", 0, 0),
    };
    ExportEntry survivor{};
    {
        auto owned = std::make_shared<Owned>();
        owned->destroyed = destroyed;
        DllExports exports;
        // The entries own the context through their handlers, so a copy of
        // one in another DllExports keeps it alive.
        append_rows<Counter>(exports, kRows, std::shared_ptr<Counter>(owned), false);
        owned.reset();
        ASSERT_EQ(exports.entries.size(), 2u);
        EXPECT_NE(exports.entries[0].handler.keepalive(), nullptr);
        survivor = exports.entries[1];
    }
    EXPECT_EQ(*destroyed, 0);
    survivor.handler(m);
    survivor = ExportEntry{};
    EXPECT_EQ(*destroyed, 1);
}

// ---- wrap_each --------------------------------------------------------------

struct WrapLog {
    int before{0};
    int after{0};
};

void counting_wrapper(void* wctx, HostCall inner, Marshaler& m) {
    auto& log = *static_cast<WrapLog*>(wctx);
    ++log.before;
    inner(m);
    ++log.after;
}

bool name_starts_with_w(const ExportEntry& entry) {
    return entry.name.starts_with("W");
}

TEST_F(ExportTableTest, WrapEachWrapsTableAndLambdaEntriesAlike) {
    Counter c;
    int lambda_calls = 0;
    DllExports exports;
    append_rows(exports, kShapes, c, false);
    exports.entries.push_back(
        ExportEntry{"Lambda", 0, [&lambda_calls](Marshaler&) { ++lambda_calls; }, 0});
    exports.entries.push_back(ExportEntry{"Empty", 0, ApiHandler{}, 0});
    exports.entries.push_back(make_direct_export(
        "Direct", DirectHandler{[](void*, Marshaler&, u32) {}, nullptr, 0}, 4));

    WrapLog log;
    wrap_each(exports, &counting_wrapper, &log);
    int called = 0;
    for (const ExportEntry& e : exports.entries) {
        if (e.name == "Empty" || e.name == "Direct") {
            // No handler to wrap: left empty, so register_dll still derives
            // the direct export's handler and publishes its direct entry.
            EXPECT_FALSE(static_cast<bool>(e.handler)) << e.name;
            continue;
        }
        ASSERT_TRUE(static_cast<bool>(e.handler)) << e.name;
        e.handler(m);
        ++called;
    }
    EXPECT_EQ(called, 6);
    EXPECT_EQ(log.before, 6);
    EXPECT_EQ(log.after, 6);
    EXPECT_EQ(lambda_calls, 1);
    EXPECT_EQ(c.ctx_last_calls, 1);
    EXPECT_EQ(c.member_calls, 1);
}

TEST_F(ExportTableTest, WrapEachHonorsThePredicate) {
    Counter c;
    static constexpr Row kRows[] = {
        row<Counter, impl_ctx_last>("Wrapped", 0, 0),
        row<Counter, impl_ctx_last>("Plain", 0, 0),
    };
    DllExports exports;
    append_rows(exports, kRows, c, false);
    exports.entries.push_back(ExportEntry{"WLambda", 0, [](Marshaler&) {}, 0});
    exports.entries.push_back(ExportEntry{"Other", 0, [](Marshaler&) {}, 0});

    WrapLog log;
    wrap_each(exports, &counting_wrapper, &log, &name_starts_with_w);
    for (const ExportEntry& e : exports.entries) e.handler(m);
    EXPECT_EQ(log.before, 2);
    EXPECT_EQ(c.ctx_last_calls, 2);

    // wrap_every_entry wraps an empty handler too, as an unconditional
    // `entry.handler = [inner = std::move(entry.handler)]` loop did.
    DllExports with_empty;
    with_empty.entries.push_back(ExportEntry{"Empty", 0, ApiHandler{}, 0});
    wrap_each(with_empty, &counting_wrapper, &log, &wrap_every_entry);
    EXPECT_TRUE(static_cast<bool>(with_empty.entries[0].handler));
}

TEST_F(ExportTableTest, WrappersNestInApplicationOrder) {
    std::vector<int> order;
    struct Tag {
        std::vector<int>* order;
        int id;
    };
    Tag outer{&order, 1};
    Tag inner_tag{&order, 2};
    const WrapFn record = [](void* wctx, HostCall inner, Marshaler& mm) {
        const auto& tag = *static_cast<const Tag*>(wctx);
        tag.order->push_back(tag.id);
        inner(mm);
    };
    DllExports exports;
    exports.entries.push_back(
        ExportEntry{"F", 0, [&order](Marshaler&) { order.push_back(3); }, 0});
    wrap_each(exports, record, &inner_tag);
    wrap_each(exports, record, &outer);
    // A copy taken after wrapping owns the whole chain.
    ExportEntry copy = exports.entries[0];
    exports = DllExports{};
    copy.handler(m);
    EXPECT_EQ(order, (std::vector<int>{1, 2, 3}));
}

TEST_F(ExportTableTest, WrapHandlerOwnsTheWrappedClosure) {
    auto copies = std::make_shared<int>(0);
    auto destroyed = std::make_shared<int>(0);
    int calls = 0;
    WrapLog log;
    ExportHandler wrapped;
    {
        ExportHandler inner = Tracked{copies, destroyed, &calls};
        wrapped = wrap_handler(std::move(inner), &counting_wrapper, &log);
    }
    const int destroyed_before = *destroyed;
    wrapped(m);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(log.after, 1);
    wrapped = {};
    EXPECT_EQ(*destroyed, destroyed_before + 1);
}

// ---- the registry -----------------------------------------------------------

TEST_F(ExportTableTest, RegistryDispatchesTableAndLambdaEntries) {
    ThunkRegistry registry{THUNK_BASE};
    Counter c;
    int lambda_calls = 0;
    WrapLog log;
    {
        DllExports exports;
        append_rows(exports, kShapes, c, false);
        exports.entries.push_back(ExportEntry{
            "Lambda", 9, [&lambda_calls](Marshaler&) { ++lambda_calls; }, 4});
        wrap_each(exports, &counting_wrapper, &log);
        ASSERT_TRUE(registry.register_dll("table.dll", std::move(exports)).is_ok());
    }
    for (const char* name : {"CtxLast", "Member", "Lambda"}) {
        const auto stub = registry.get_thunk_address("table.dll", name);
        ASSERT_TRUE(stub.is_ok()) << name;
        const auto handler = registry.resolve_handler(stub.value());
        ASSERT_TRUE(handler.is_ok()) << name;
        const HostCall* call = handler.value();
        ASSERT_NE(call, nullptr);
        (*call)(m);
    }
    EXPECT_EQ(c.ctx_last_calls, 1);
    EXPECT_EQ(c.member_calls, 1);
    EXPECT_EQ(lambda_calls, 1);
    EXPECT_EQ(log.after, 3);
    EXPECT_EQ(registry.resolve_stdcall_bytes(
                  registry.get_thunk_address("table.dll", "Member").value()),
              12);
    EXPECT_TRUE(registry.get_thunk_address("table.dll", u16{4}).is_ok());
}

TEST_F(ExportTableTest, RegistryKeepsDllKeepaliveAndClosures) {
    auto destroyed = std::make_shared<int>(0);
    struct Kept {
        std::shared_ptr<int> destroyed;
        int calls{0};
        ~Kept() { ++*destroyed; }
        void hit(Marshaler&) { ++calls; }
    };
    static constexpr ExportRow<Kept> kRows[] = {
        row<Kept, &Kept::hit>("Hit", 0, 0),
    };
    auto closure_copies = std::make_shared<int>(0);
    auto closure_destroyed = std::make_shared<int>(0);
    int closure_calls = 0;
    Kept* raw = nullptr;
    {
        ThunkRegistry registry{THUNK_BASE};
        {
            auto kept = std::make_shared<Kept>();
            kept->destroyed = destroyed;
            raw = kept.get();
            DllExports exports;
            // Bound by reference; the DllExports keeps the object alive and
            // register_dll hands that to the registry.
            append_rows(exports, kRows, *kept, false);
            exports.keepalive.push_back(std::move(kept));
            exports.entries.push_back(ExportEntry{
                "Closure", 0, Tracked{closure_copies, closure_destroyed, &closure_calls}, 0});
            ASSERT_TRUE(registry.register_dll("kept.dll", std::move(exports)).is_ok());
        }
        // The DllExports is gone; the registry owns context and closure.
        EXPECT_EQ(*destroyed, 0);
        const int closure_destroyed_before = *closure_destroyed;
        for (const char* name : {"Hit", "Closure"}) {
            const auto handler = registry.resolve_handler(
                registry.get_thunk_address("kept.dll", name).value());
            ASSERT_TRUE(handler.is_ok());
            (*handler.value())(m);
        }
        EXPECT_EQ(raw->calls, 1);
        EXPECT_EQ(closure_calls, 1);
        EXPECT_EQ(*closure_destroyed, closure_destroyed_before);
    }
    EXPECT_EQ(*destroyed, 1);
}

TEST_F(ExportTableTest, EnumerateSlotsListsEverySlotInAddressOrder) {
    ThunkRegistry registry{THUNK_BASE};
    Counter c;
    DllExports first;
    append_rows(first, kBitness, c, false);
    // A shadowed duplicate name and a nameless ordinal-only export.
    first.entries.push_back(ExportEntry{"Both", 0, [](Marshaler&) {}, 12});
    first.entries.push_back(ExportEntry{"", 77, [](Marshaler&) {}, 8});
    ASSERT_TRUE(registry.register_dll("First.DLL", std::move(first)).is_ok());
    DllExports second;
    second.entries.push_back(make_direct_export(
        "Direct", DirectHandler{[](void*, Marshaler&, u32) {}, nullptr, 0}, 4,
        InChainClass::A));
    ASSERT_TRUE(registry.register_dll("second.dll", std::move(second)).is_ok());
    (void)registry.register_missing_export("gone.dll", "Missing", 0);

    const auto slots = registry.enumerate_slots();
    ASSERT_EQ(slots.size(), 8u);
    EXPECT_EQ(slots.size(),
              (registry.next_thunk_address() - registry.thunk_base()) / 16u);
    EXPECT_EQ(slots[0].dll_name, "first.dll");
    EXPECT_EQ(slots[0].debug_name, "first.dll!Both");
    EXPECT_EQ(slots[0].ordinal, 1);
    EXPECT_EQ(slots[0].stdcall_bytes, 4);
    EXPECT_EQ(slots[1].debug_name, "first.dll!Only32");
    EXPECT_EQ(slots[2].debug_name, "first.dll!Internal");
    EXPECT_TRUE(slots[2].internal);
    EXPECT_EQ(slots[3].in_chain, InChainClass::A);
    EXPECT_FALSE(slots[3].direct);
    EXPECT_EQ(slots[4].debug_name, "first.dll!Both");  // the shadowing duplicate
    EXPECT_EQ(slots[4].stdcall_bytes, 12);
    EXPECT_EQ(slots[5].debug_name, "");
    EXPECT_EQ(slots[5].dll_name, "first.dll");
    EXPECT_EQ(slots[5].ordinal, 77);
    EXPECT_EQ(slots[6].dll_name, "second.dll");
    EXPECT_TRUE(slots[6].direct);
    EXPECT_EQ(slots[6].in_chain, InChainClass::A);
    EXPECT_EQ(slots[7].dll_name, "");
    EXPECT_EQ(slots[7].debug_name, "gone.dll!Missing");
}

}  // namespace
