/// @file test_crt_m1a.cpp
/// @brief memcpy_s / memmove_s / wmemcpy_s / wmemmove_s, wcstok_s, the
///        _i64toa_s family, strto(u)imax / wcsto(u)imax, the strtol family's
///        _l forms (and their plain twins) and _strerror_s against real-Windows
///        msvcrt.dll AND ucrtbase.dll outputs, both ABIs. Expected values:
///        oracle/crt_m1a_probe.c run on winoracle (crt_m1a_oracle.inc is
///        generated from its output).

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/msvcrt/crt_ordinals.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/msvcrt/runtime/crt_init.hpp"
#include "winapi/msvcrt/text/crt_string.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {
#include "crt_m1a_oracle.inc"

constexpr GuestAddr kBase = 0x10000;
constexpr GuestAddr kStack = 0x18000;
constexpr GuestAddr kBuf = 0x11000;     // destination / token buffer / output
constexpr GuestAddr kSrc = 0x11400;     // source / second token buffer / prefix
constexpr GuestAddr kCtx = 0x11800;     // wcstok_s context, strto endptr
constexpr GuestAddr kDelims = 0x11900;
constexpr GuestAddr kLocale = 0x0C10CA1E;  // any _locale_t: Vitreo's is "C" only
constexpr GuestAddr kHandler = 0x1234;
constexpr GuestAddr kSentinel = 0x5e5e5e;

struct Harness {
    GuestMemory memory;
    capsule::Vfs vfs;
    CrtMemoryManager crt{memory, 0x20000000, 0x10000};
    CrtStringManager strings;
    CrtDataBlock crt_data;
    HandleTable handles;
    ThreadManager threads{handles};
    ProcessManager process;
    DllExports exports;
    cpu::CpuState cpu;
    Marshaler m{memory};
    bool x64;
    u32 dll = 1;
    unsigned iph_calls = 0, iph_errno = 0;
    std::vector<u32> handler_errnos;
    std::optional<u32> terminated;

    explicit Harness(bool is64) : x64(is64) {
        EXPECT_TRUE(memory.map_region(kBase, 0x10000, MemoryProtection::ReadWrite).is_ok());
        EXPECT_TRUE(crt_data.initialize(memory));
        const auto add = [this](DllExports part) {
            for (auto& e : part.entries) exports.entries.push_back(std::move(e));
        };
        add(create_crt_string_thunks(strings, crt, vfs));
        add(create_crt_process_thunks(process, crt_data, threads, crt));
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        m.attach_cpu(cpu);
        // Installed through ucrtbase only: msvcrt.dll has no
        // _set_invalid_parameter_handler, so its rows never call it.
        crt.exchange_invalid_parameter_handler(kHandler);
        crt.set_guest_caller([this](GuestAddr fn, const u64*, usize count) -> u64 {
            EXPECT_EQ(fn, kHandler);
            EXPECT_EQ(count, 5u);
            ++iph_calls;
            iph_errno = crt.get_errno();
            handler_errnos.push_back(iph_errno);
            return 0;
        });
        crt.set_process_terminator([this](u32 status) { terminated = status; });
    }

    void reset() {
        iph_calls = iph_errno = 0;
        handler_errnos.clear();
        terminated.reset();
        crt.set_errno(0x1234);
    }

    /// Call `name` as the DLL `dll` exports it (CrtDllFlavorScope, as
    /// register_crt_dlls wraps it). Arguments are pointer-sized slots: on x86
    /// a 64-bit value is passed as two (low dword first). Returns EDX:EAX on
    /// x86, RAX on x64.
    u64 call(const char* name, std::initializer_list<u64> args) {
        cpu.gpr.rdx = 0xDEADBEEFDEADBEEFull;  // EDX half of an x86 64-bit return
        usize i = 0;
        for (u64 a : args) {
            if (x64) {
                switch (i) {
                    case 0: cpu.gpr.rcx = a; break;
                    case 1: cpu.gpr.rdx = a; break;
                    case 2: cpu.gpr.r8 = a; break;
                    case 3: cpu.gpr.r9 = a; break;
                    default: EXPECT_TRUE(memory.write_u64(kStack + 8 * (i + 1), a).is_ok());
                }
            } else {
                EXPECT_TRUE(memory.write_u32(kStack + 4 + 4 * i, static_cast<u32>(a)).is_ok());
            }
            ++i;
        }
        cpu.gpr.rax = 0xDEADBEEFDEADBEEFull;
        const ExportEntry* found = nullptr;
        for (const auto& e : exports.entries) if (e.name == name) found = &e;
        EXPECT_NE(found, nullptr) << name;
        if (found) {
            CrtDllFlavorScope scope(dll == 0 ? CrtDllFlavor::Msvcrt : CrtDllFlavor::Ucrt);
            found->handler(m);
        }
        if (x64) return cpu.gpr.rax;
        return (static_cast<u64>(static_cast<u32>(cpu.gpr.rdx)) << 32) |
               static_cast<u32>(cpu.gpr.rax);
    }

    void fill(GuestAddr at, usize n, u8 v) {
        for (usize i = 0; i < n; ++i) EXPECT_TRUE(memory.write_u8(at + i, v).is_ok());
    }
    std::string hex_bytes(GuestAddr at, usize n) {
        static const char* digits = "0123456789abcdef";
        std::string s;
        for (usize i = 0; i < n; ++i) {
            const u8 b = memory.read_u8(at + i).value();
            s += digits[b >> 4];
            s += digits[b & 15];
        }
        return s;
    }
    void write_ptr(GuestAddr at, u64 v) {
        if (x64) EXPECT_TRUE(memory.write_u64(at, v).is_ok());
        else EXPECT_TRUE(memory.write_u32(at, static_cast<u32>(v)).is_ok());
    }
    u64 read_ptr(GuestAddr at) {
        return x64 ? memory.read_u64(at).value() : memory.read_u32(at).value();
    }
};

std::string where(bool x64, u32 dll, const char* what, u32 cse) {
    return std::string(x64 ? "x64 " : "x86 ") + (dll ? "ucrtbase " : "msvcrt ") + what +
           " case " + std::to_string(cse);
}

bool missing(u32 dll, const char* name) {
    for (const M1aMissing& x : kM1aMissing)
        if (x.dll == dll && std::strcmp(x.name, name) == 0) return true;
    return false;
}

}  // namespace

// ---- export surface ------------------------------------------------------------

// Every probed name is exported by exactly the DLLs whose Windows export table
// had it (GetProcAddress in the probe), at both widths.
TEST(CrtM1aTest, ExportSurfaceMatchesWindowsBothAbis) {
    std::vector<const char*> names(std::begin(kM1aMemNames), std::end(kM1aMemNames));
    names.push_back("wcstok_s");
    names.insert(names.end(), std::begin(kM1aXtoaNames), std::end(kM1aXtoaNames));
    for (const M1aStrtoFn& f : kM1aStrtoFns) names.push_back(f.name);
    names.push_back("_strerror_s");
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for (u32 dll : {0u, 1u}) {
            DllExports table = h.exports;
            if (dll == 0) apply_msvcrt_windows_ordinals(table, x64);
            else apply_ucrtbase_windows_ordinals(table, x64);
            for (const char* name : names) {
                const bool present = std::any_of(table.entries.begin(), table.entries.end(),
                    [name](const ExportEntry& e) { return e.name == name; });
                EXPECT_EQ(present, !missing(dll, name))
                    << (x64 ? "x64 " : "x86 ") << (dll ? "ucrtbase " : "msvcrt ") << name;
            }
        }
    }
}

// ---- memcpy_s / memmove_s / wmemcpy_s / wmemmove_s --------------------------------

TEST(CrtM1aTest, SecureMemoryCopiesMatchWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for (const M1aMemRow& r : kM1aMemRows) {
            SCOPED_TRACE(where(x64, r.dll, kM1aMemNames[r.fn], r.cse) + " " + r.kind);
            h.dll = r.dll;
            const u64 unit = r.fn >= 2 ? 2 : 1;
            const usize bytes = std::strlen(r.bytes) / 2;
            u64 ret;
            if (r.kind == 'm') {
                const M1aMemCase& c = kM1aMemCases[r.cse];
                h.fill(kBuf, 24, 0xaa);
                for (u32 i = 0; i < 12; ++i) {
                    if (unit == 1) EXPECT_TRUE(h.memory.write_u8(kSrc + i, static_cast<u8>('A' + i)).is_ok());
                    else EXPECT_TRUE(h.memory.write_u16(kSrc + 2 * i, static_cast<u16>('A' + i)).is_ok());
                }
                h.reset();
                ret = h.call(kM1aMemNames[r.fn], {c.null_dest ? 0 : kBuf, c.dest_size,
                                                  c.null_src ? 0 : kSrc, c.count});
            } else {
                for (u32 i = 0; i < 12; ++i) {
                    if (unit == 1) EXPECT_TRUE(h.memory.write_u8(kBuf + i, static_cast<u8>('0' + i)).is_ok());
                    else EXPECT_TRUE(h.memory.write_u16(kBuf + 2 * i, static_cast<u16>('0' + i)).is_ok());
                }
                h.reset();
                ret = r.cse == 0 ? h.call(kM1aMemNames[r.fn], {kBuf + 2 * unit, 8, kBuf, 6})
                                 : h.call(kM1aMemNames[r.fn], {kBuf, 8, kBuf + 2 * unit, 6});
            }
            EXPECT_EQ(static_cast<u32>(ret), r.ret);
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
            EXPECT_EQ(h.iph_errno, r.iph_errno);
            EXPECT_EQ(h.hex_bytes(kBuf, bytes), r.bytes);
        }
    }
}

// ---- wcstok_s --------------------------------------------------------------------

TEST(CrtM1aTest, WcstokSMatchesWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for (const M1aTokRow& r : kM1aTokRows) {
            SCOPED_TRACE(where(x64, r.dll, "wcstok_s", r.cse) + " step " + std::to_string(r.step));
            h.dll = r.dll;
            u64 ret;
            GuestAddr other = 0;
            if (r.cse < 0x10) {
                const M1aTokSeq& s = kM1aTokSeqs[r.cse];
                if (r.step == 0) {
                    for (u32 i = 0; i < 16; ++i) EXPECT_TRUE(h.memory.write_u16(kBuf + 2 * i, 0xcccc).is_ok());
                    for (u32 i = 0;; ++i) {
                        EXPECT_TRUE(h.memory.write_u16(kBuf + 2 * i, s.text[i]).is_ok());
                        if (!s.text[i]) break;
                    }
                    h.write_ptr(kCtx, 0);
                }
                for (u32 i = 0;; ++i) {
                    EXPECT_TRUE(h.memory.write_u16(kDelims + 2 * i, s.delims[i]).is_ok());
                    if (!s.delims[i]) break;
                }
                h.reset();
                ret = h.call("wcstok_s", {r.step == 0 ? kBuf : 0, kDelims, kCtx});
            } else {
                // The probe's error cases: buf "p q", other "x y", ctx = other+2
                // for cases 4..6.
                const u32 c = r.cse - 0x10;
                other = kSrc;
                const char16_t* p = u"p q";
                const char16_t* x = u"x y";
                for (u32 i = 0; i < 8; ++i) {
                    EXPECT_TRUE(h.memory.write_u16(kBuf + 2 * i, i < 4 ? p[i] : 0).is_ok());
                    EXPECT_TRUE(h.memory.write_u16(other + 2 * i, i < 4 ? x[i] : 0).is_ok());
                }
                EXPECT_TRUE(h.memory.write_u32(kDelims, u' ').is_ok());
                h.write_ptr(kCtx, c >= 4 ? other + 4 : 0);
                h.reset();
                switch (c) {
                case 0: ret = h.call("wcstok_s", {0, kDelims, kCtx}); break;
                case 1: ret = h.call("wcstok_s", {kBuf, 0, kCtx}); break;
                case 2: ret = h.call("wcstok_s", {kBuf, kDelims, 0}); break;
                case 3: ret = h.call("wcstok_s", {0, kDelims, 0}); break;
                case 4: ret = h.call("wcstok_s", {0, 0, kCtx}); break;
                case 5: ret = h.call("wcstok_s", {0, kDelims, kCtx}); break;
                default: ret = h.call("wcstok_s", {kBuf, kDelims, kCtx}); break;
                }
            }
            if (!x64) ret = static_cast<u32>(ret);
            const auto offset = [&](u64 p, u32 none) -> u32 {
                if (p == 0) return none;
                if (other != 0 && p >= other && p < other + 16) return 0x100 + static_cast<u32>((p - other) / 2);
                return static_cast<u32>((p - kBuf) / 2);
            };
            EXPECT_EQ(offset(ret, 0xff), r.ret);
            // With a NULL context argument the probe printed its own (NULL)
            // context variable; kCtx plays that part here.
            EXPECT_EQ(offset(h.read_ptr(kCtx), 0xffff), r.ctx);
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
            EXPECT_EQ(h.iph_errno, r.iph_errno);
            for (u32 i = 0; i < r.n; ++i)
                EXPECT_EQ(h.memory.read_u16(kBuf + 2 * i).value(), r.buf[i]) << "unit " << i;
        }
    }
}

// ---- _i64toa_s / _ui64toa_s / _i64tow_s / _ui64tow_s ---------------------------------

TEST(CrtM1aTest, I64ToaSMatchesWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for (const M1aXtoaRow& r : kM1aXtoaRows) {
            SCOPED_TRACE(where(x64, r.dll, kM1aXtoaNames[r.fn], r.cse));
            h.dll = r.dll;
            const M1aXtoaCase& c = kM1aXtoaCases[r.cse];
            const GuestAddr buf = c.null_buf ? 0 : kBuf;
            h.fill(kBuf, 160, 0xaa);
            h.reset();
            const u64 ret = x64
                ? h.call(kM1aXtoaNames[r.fn], {c.value, buf, c.size, static_cast<u32>(c.radix)})
                : h.call(kM1aXtoaNames[r.fn], {c.value & 0xffffffffu, c.value >> 32, buf, c.size,
                                               static_cast<u32>(c.radix)});
            EXPECT_EQ(static_cast<u32>(ret), r.ret);
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
            EXPECT_EQ(h.iph_errno, r.iph_errno);
            EXPECT_EQ(h.hex_bytes(kBuf, std::strlen(r.bytes) / 2), r.bytes);
        }
    }
}

// ---- strto(u)imax, the _l forms and their plain twins -----------------------------

TEST(CrtM1aTest, StrtoIntegerFormsMatchWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for (const M1aStrtoRow& r : kM1aStrtoRows) {
            const M1aStrtoFn& f = kM1aStrtoFns[r.fn];
            const M1aStrtoCase& c = kM1aStrtoCases[r.cse];
            SCOPED_TRACE(where(x64, r.dll, f.name, r.cse) + " loc " + std::to_string(r.loc));
            h.dll = r.dll;
            const u64 unit = f.wide ? 2 : 1;
            for (u32 i = 0;; ++i) {
                if (f.wide) EXPECT_TRUE(h.memory.write_u16(kSrc + 2 * i, c.text[i]).is_ok());
                else EXPECT_TRUE(h.memory.write_u8(kSrc + i, c.text[i]).is_ok());
                if (!c.text[i]) break;
            }
            const GuestAddr str = c.null_text ? 0 : kSrc;
            h.write_ptr(kCtx, kSentinel);
            const GuestAddr end = c.null_end ? 0 : kCtx;
            h.reset();
            u64 ret = f.locale
                ? h.call(f.name, {str, end, static_cast<u32>(c.base), r.loc ? kLocale : 0})
                : h.call(f.name, {str, end, static_cast<u32>(c.base)});
            if (f.kind < 2) ret = static_cast<u32>(ret);
            EXPECT_EQ(ret, r.ret);
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
            EXPECT_EQ(h.iph_errno, r.iph_errno);
            u32 end_off = 0x5e5e;
            const u64 e = h.read_ptr(kCtx);
            if (!c.null_end && e != kSentinel)
                end_off = e == 0 ? 0xffff : static_cast<u32>((e - str) / unit);
            EXPECT_EQ(end_off, r.end);
        }
    }
}

// ---- _strerror_s -------------------------------------------------------------------

TEST(CrtM1aTest, StrerrorSMatchesWindowsBothAbis) {
    for (bool x64 : {false, true}) {
        Harness h(x64);
        for (const M1aErrRow& r : kM1aErrRows) {
            const M1aErrCase& c = kM1aErrCases[r.cse];
            SCOPED_TRACE(where(x64, r.dll, "_strerror_s", r.cse));
            h.dll = r.dll;
            h.fill(kBuf, 160, 0xaa);
            GuestAddr msg = 0;
            if (c.msg) {
                msg = kSrc;
                for (usize i = 0;; ++i) {
                    EXPECT_TRUE(h.memory.write_u8(kSrc + i, static_cast<u8>(c.msg[i])).is_ok());
                    if (!c.msg[i]) break;
                }
            }
            h.reset();
            h.crt.set_errno(static_cast<u32>(c.errnum));
            const u32 ret = static_cast<u32>(h.call("_strerror_s", {c.null_buf ? 0 : kBuf, c.size, msg}));
            EXPECT_EQ(h.terminated.value_or(0), r.exit);
            EXPECT_EQ(h.handler_errnos.size(), r.has_row ? r.iph : r.handler_calls);
            if (!r.has_row) {
                for (u32 e : h.handler_errnos) EXPECT_EQ(e, r.handler_errno);
                continue;
            }
            EXPECT_EQ(ret, r.ret);
            EXPECT_EQ(h.crt.get_errno(), r.err);
            EXPECT_EQ(h.iph_calls, r.iph);
            EXPECT_EQ(h.iph_errno, r.iph_errno);
            EXPECT_EQ(h.hex_bytes(kBuf, 160), r.bytes);
        }
    }
}
