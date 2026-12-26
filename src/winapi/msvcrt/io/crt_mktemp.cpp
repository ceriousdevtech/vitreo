// SPDX-License-Identifier: LGPL-2.1-only
/// @file crt_mktemp.cpp
/// @brief char* _mktemp(char*), wchar_t* _wmktemp(wchar_t*),
///        errno_t _mktemp_s(char*, size_t), errno_t _wmktemp_s(wchar_t*, size_t).
///
/// Contract: Learn "_mktemp, _wmktemp" and "_mktemp_s, _wmktemp_s", with the
/// details measured on Windows 11 for ucrtbase.dll and msvcrt.dll, x86 and
/// x64 (tools/oracle_probe/crt_fenv_mktemp_probe.c ->
/// tests/oracle_data/crt_fenv_mktemp.{x86,x64}.expected):
///  - The template's last six characters must be 'X'. The last five become
///    the calling THREAD's identifier modulo 100000, five decimal digits; the
///    sixth becomes 'a', then 'b'... while a file or directory of that name
///    exists. After 'z' the call fails with EEXIST. On success errno is left
///    as it was.
///  - _mktemp_s / _wmktemp_s (both CRTs) and the UCRT's _mktemp / _wmktemp:
///    a NULL template, a zero size, an unterminated buffer, fewer than six
///    characters or fewer than five trailing X's (then a non-X before them)
///    call the invalid-parameter handler and fail with EINVAL; every failure
///    after the NULL / size check leaves template[0] = '\0' (digits already
///    written stay behind it). _mktemp returns NULL on failure.
///  - msvcrt.dll's _mktemp / _wmktemp: a template shorter than six is left
///    untouched; otherwise the digits are written as far as the X's go and a
///    failure leaves them (and, for EEXIST, the last letter 'z') in place.
///  - A narrow template stops the X scan at a DBCS trail byte (_ismbstrail
///    under the CRT's multibyte code page).

#include "winapi/msvcrt/io/crt_mktemp.hpp"

#include "capsule/vfs/vfs.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>

namespace vitreo::winapi::inline msvcrt {

namespace {

constexpr u32 kEinval = 22;
constexpr u32 kEexist = 17;
constexpr u8 kMbLead = 0x04;  // _M1 in _mbctype

struct CrtMktempCtx {
    capsule::Vfs& vfs;
    CrtMemoryManager& memory_manager;
    const CrtDataBlock& crt_data;
};

/// The template as code units (bytes or UTF-16 units).
class Template {
public:
    Template(Marshaler& m, GuestAddr addr, bool wide) : m_(m), addr_(addr), wide_(wide) {}

    [[nodiscard]] std::optional<u16> get(usize i) const {
        if (wide_) {
            const auto v = m_.read_u16(addr_ + i * 2);
            return v.is_ok() ? std::optional<u16>(v.value()) : std::nullopt;
        }
        const auto v = m_.read_u8(addr_ + i);
        return v.is_ok() ? std::optional<u16>(v.value()) : std::nullopt;
    }
    bool put(usize i, u16 unit) {
        return wide_ ? m_.write_u16(addr_ + i * 2, unit).is_ok()
                     : m_.write_u8(addr_ + i, static_cast<u8>(unit)).is_ok();
    }
    /// Length bounded by @p limit (limit when no terminator before it);
    /// nullopt on an unreadable unit.
    [[nodiscard]] std::optional<usize> length(usize limit) const {
        for (usize i = 0; i < limit; ++i) {
            const auto unit = get(i);
            if (!unit) return std::nullopt;
            if (*unit == 0) return i;
        }
        return limit;
    }
    [[nodiscard]] std::optional<std::string> path() const {
        auto v = wide_ ? m_.read_wide_string(addr_) : m_.read_ansi_string(addr_);
        if (v.is_err()) return std::nullopt;
        return v.value();
    }

private:
    Marshaler& m_;
    GuestAddr addr_;
    bool wide_;
};

/// _ismbstrail(start, start + index) under the CRT's _mbctype table.
bool is_trail_byte(Marshaler& m, const CrtDataBlock& crt_data, const Template& t, usize index) {
    usize i = 0;
    while (i < index) {
        const auto unit = t.get(i);
        if (!unit || *unit == 0) return false;
        const auto type = m.read_u8(crt_data.mbctype_addr() + 1 + (*unit & 0xFFu));
        const bool lead = type.is_ok() && (type.value() & kMbLead) != 0;
        i += lead ? 2 : 1;
    }
    return i > index;
}

enum class Outcome { Ok, Invalid, Exists, Fault };

/// The shared algorithm. @p reset: clear template[0] on a failure (all but
/// msvcrt.dll's _mktemp); @p length is the template's length.
Outcome generate(Marshaler& m, CrtMktempCtx& ctx, Template& t, usize length, bool wide, bool reset) {
    u32 number = ThreadManager::get_current_thread_id_static();
    usize pos = length;
    usize replaced = 0;
    bool stopped_on_x = false;
    while (pos > 0) {
        --pos;
        const auto unit = t.get(pos);
        if (!unit) return Outcome::Fault;
        // The scan ends at a trail byte, a non-X or the sixth X; the
        // character it ends on must be an X for the letter.
        if ((!wide && is_trail_byte(m, ctx.crt_data, t, pos)) || *unit != 'X' || replaced >= 5) {
            stopped_on_x = *unit == 'X';
            break;
        }
        ++replaced;
        if (!t.put(pos, static_cast<u16>('0' + number % 10))) return Outcome::Fault;
        number /= 10;
    }
    if (!stopped_on_x || replaced < 5) {
        if (reset) (void)t.put(0, 0);
        return Outcome::Invalid;
    }
    for (u16 letter = 'a'; letter <= 'z'; ++letter) {
        if (!t.put(pos, letter)) return Outcome::Fault;
        const auto path = t.path();
        if (!path) return Outcome::Fault;
        if (ctx.vfs.stat(*path).is_err()) return Outcome::Ok;
    }
    if (reset) (void)t.put(0, 0);
    return Outcome::Exists;
}

// errno_t _mktemp_s(char* template, size_t size) / _wmktemp_s
template <bool Wide>
void crt_mktemp_s(Marshaler& m, CrtMktempCtx& ctx) {
    const GuestAddr addr = m.arg_ptr(0);
    const u64 size = m.cpu_is_64bit() ? m.arg(1) : m.arg32(1);
    const auto invalid = [&] {
        ctx.memory_manager.set_errno(kEinval);
        if (!ctx.memory_manager.invalid_parameter()) return;
        m.set_return(kEinval);
    };
    if (addr == 0 || size == 0) return invalid();
    Template t(m, addr, Wide);
    const usize limit = static_cast<usize>(std::min<u64>(size, u64{1} << 30));
    const auto length = t.length(limit);
    if (!length) {
        (void)m.raise_access_violation(false, addr);
        return;
    }
    if (*length >= limit || *length < 6) {
        (void)t.put(0, 0);
        return invalid();
    }
    switch (generate(m, ctx, t, *length, Wide, true)) {
    case Outcome::Ok: return m.set_return(0);
    case Outcome::Invalid: return invalid();
    case Outcome::Exists:
        ctx.memory_manager.set_errno(kEexist);
        return m.set_return(kEexist);
    case Outcome::Fault: (void)m.raise_access_violation(true, addr); return;
    }
}

// char* _mktemp(char* template) / wchar_t* _wmktemp(wchar_t*)
template <bool Wide>
void crt_mktemp(Marshaler& m, CrtMktempCtx& ctx) {
    const GuestAddr addr = m.arg_ptr(0);
    const bool msvcrt = CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt;
    m.set_return(0);
    const auto invalid = [&] {
        ctx.memory_manager.set_errno(kEinval);
        (void)ctx.memory_manager.invalid_parameter();
    };
    if (addr == 0) return invalid();
    Template t(m, addr, Wide);
    const auto length = t.length(usize{1} << 30);
    if (!length) {
        (void)m.raise_access_violation(false, addr);
        return;
    }
    if (*length < 6) {
        if (!msvcrt) (void)t.put(0, 0);
        return invalid();
    }
    switch (generate(m, ctx, t, *length, Wide, !msvcrt)) {
    case Outcome::Ok: return m.set_return(addr);
    case Outcome::Invalid: return invalid();
    case Outcome::Exists: ctx.memory_manager.set_errno(kEexist); return;
    case Outcome::Fault: (void)m.raise_access_violation(true, addr); return;
    }
}

constexpr ExportRow<CrtMktempCtx> kCrtMktempExports[] = {
    row<CrtMktempCtx, crt_mktemp<false>>("_mktemp", 0, 0),
    row<CrtMktempCtx, crt_mktemp<true>>("_wmktemp", 0, 0),
    row<CrtMktempCtx, crt_mktemp_s<false>>("_mktemp_s", 0, 0),
    row<CrtMktempCtx, crt_mktemp_s<true>>("_wmktemp_s", 0, 0),
};

}  // namespace

DllExports create_crt_mktemp_thunks(capsule::Vfs& vfs, CrtMemoryManager& memory_manager,
                                    const CrtDataBlock& crt_data) {
    DllExports exports;
    auto ctx = std::make_shared<CrtMktempCtx>(CrtMktempCtx{vfs, memory_manager, crt_data});
    append_rows(exports, kCrtMktempExports, ctx);
    return exports;
}

} // namespace vitreo::winapi::msvcrt
