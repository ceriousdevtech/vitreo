// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - the XState CONTEXT contract (core/cpu/state/xstate_context) replayed
// against the Windows 11 recordings tools/oracle_probe/xstate_context_probe
// .expected (x64) and .x86.expected (x86).
//
// The recordings were made on a VM whose XSAVE has compaction (XSAVEC) and
// XCR0 = x87|SSE|AVX; the replay runs the contract with that configuration
// (taken from the recording's own CPU lines) and regenerates every line that
// does not need a live thread, then checks Vitreo's own configuration, which
// comes from its CPUID (no XSAVEC), against the same layout rules.

#include "core/cpu/state/xstate_context.hpp"

#include "core/cpu/state/context32_record.hpp"
#include "core/cpu/state/context64_record.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::cpu;

namespace {

constexpr GuestAddr kBufA = 0x10000;  // both 64-byte aligned, as the probe's
constexpr GuestAddr kBufB = 0x20000;
constexpr u32 kBufBytes = 0x10000;

std::string hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof(b), "%llx", static_cast<unsigned long long>(v));
    return b;
}
std::string shex(i64 v) { return v < 0 ? "-" + hex(static_cast<u64>(-v)) : hex(static_cast<u64>(v)); }

std::vector<std::string> read_lines(const std::string& name) {
    std::ifstream f(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/" + name);
    std::vector<std::string> out;
    for (std::string l; std::getline(f, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        out.push_back(l);
    }
    return out;
}

/// Value of "key=<hex>" in @p line (signed hex allowed).
bool field(const std::string& line, const std::string& key, i64& v) {
    const auto p = line.find(" " + key + "=");
    if (p == std::string::npos) return false;
    const char* s = line.c_str() + p + key.size() + 2;
    bool neg = *s == '-';
    if (neg) ++s;
    v = static_cast<i64>(std::strtoull(s, nullptr, 16));
    if (neg) v = -v;
    return true;
}

/// The configuration the recording's VM reported (its CPU lines).
XStateConfig vm_config(const std::vector<std::string>& lines) {
    XStateConfig c;
    for (const auto& l : lines) {
        i64 v = 0;
        if (l.rfind("CPU xcr0=", 0) == 0) c.enabled = std::strtoull(l.c_str() + 9, nullptr, 16);
        if (l.rfind("CPU cpuid_d_0 ", 0) == 0 && field(l, "ebx", v)) c.standard_size = static_cast<u32>(v);
        if (l.rfind("CPU cpuid_d_1 ", 0) == 0 && field(l, "eax", v)) c.compaction = (v >> 1) & 1;
        if (l.rfind("CPU cpuid_d_", 0) == 0 && l.find(" size=") != std::string::npos) {
            const u32 i = static_cast<u32>(std::strtoul(l.c_str() + 12, nullptr, 16));
            i64 size = 0, off = 0, ecx = 0;
            field(l, "size", size);
            field(l, "off", off);
            field(l, "ecx", ecx);
            if (i < 64 && ((c.enabled >> i) & 1)) {
                c.size[i] = static_cast<u32>(size);
                c.offset[i] = static_cast<u32>(off);
                if ((ecx >> 1) & 1) c.aligned |= 1ull << i;
            }
        }
    }
    return c;
}

struct Arch {
    ContextArch arch;
    u32 archf, other, size, flags_off, xstatef, all;
};
constexpr Arch kX64{ContextArch::X64, 0x100000, 0x10000, 0x4D0, 0x30, 0x100040, 0x10001F};
constexpr Arch kX86{ContextArch::X86, 0x10000, 0x100000, 0x2CC, 0, 0x10040, 0x1003F};

class Replay {
public:
    Replay(const Arch& a, const XStateConfig& c) : m_a(a), m_c(c) {
        EXPECT_TRUE(m_mem.map_region(kBufA, kBufBytes, MemoryProtection::ReadWrite).is_ok());
        EXPECT_TRUE(m_mem.map_region(kBufB, kBufBytes, MemoryProtection::ReadWrite).is_ok());
    }

    void fill(GuestAddr base, u8 v) {
        std::vector<u8> bytes(kBufBytes, v);
        ASSERT_TRUE(m_mem.write_bytes(base, bytes.data(), bytes.size()).is_ok());
    }
    u32 d(GuestAddr a) { return m_mem.read_u32(a).value_or(0xDEADDEAD); }
    u64 q(GuestAddr a) { return m_mem.read_u64(a).value_or(0xDEADDEAD); }
    u32 flags(GuestAddr ctx) { return d(ctx + m_a.flags_off); }

    struct Init {
        bool ok;
        u32 err;
        u32 len;
        GuestAddr ctx;
    };
    Init init(GuestAddr buf, u32 fl, u32 len, const u64* cmask) {
        const auto r = initialize_context(m_mem, buf, fl, len, cmask, m_c);
        Init out{r.status == XStateStatus::Ok, error(r.status), len, r.context};
        if (r.status == XStateStatus::Ok || r.status == XStateStatus::InsufficientBuffer) out.len = r.required;
        return out;
    }
    static u32 error(XStateStatus s) {
        switch (s) {
            case XStateStatus::Ok: return 0;
            case XStateStatus::InvalidParameter: return 0x57;
            case XStateStatus::NotSupported: return 0x32;
            case XStateStatus::InsufficientBuffer: return 0x7A;
            case XStateStatus::MoreData: return 0xEA;
            case XStateStatus::Fault: return 0x3E6;
        }
        return ~0u;
    }

    // The probe's dump_ex / dump_other.
    std::string dump(GuestAddr base, GuestAddr c) {
        std::string s = "  EX ctxoff=" + hex(c - base);
        u32 size = m_a.size;
        if ((flags(c) & m_a.archf) != m_a.archf) {
            const bool x64 = m_a.arch == ContextArch::X64;
            const u32 foff = x64 ? 0 : 0x30;
            size = x64 ? 0x2CC : 0x4D0;
            s += " OtherArchContextFlags=" + hex(d(c + foff));
        } else {
            s += " ContextFlags=" + hex(flags(c));
        }
        const GuestAddr x = c + size;
        auto chunk = [&](const char* n, u32 o) {
            s += std::string(" ") + n + "=" + shex(static_cast<i32>(d(x + o))) + "/" + hex(d(x + o + 4));
        };
        chunk("All", 0);
        chunk("Legacy", 8);
        chunk("XState", 16);
        if (size == m_a.size && d(x + 20) >= 64) {
            const GuestAddr h = x + static_cast<i32>(d(x + 16));
            s += " hdr.Mask=" + hex(q(h)) + " hdr.CompactionMask=" + hex(q(h + 8));
            s += " xstateoff_from_ctx=" + shex(static_cast<i64>(h - c)) + " align64=" + hex(h & 63);
        }
        return s;
    }

    std::string locate_all(const std::string& tag, GuestAddr c) {
        std::string s;
        for (u32 id = 0; id <= 20; ++id) {
            u32 len = 0xCCCCCCCC;
            const GuestAddr p = locate_xstate_feature(m_mem, c, m_a.arch, id, len, m_c);
            s += tag + " id=" + hex(id) + " ptr=" + (p ? shex(static_cast<i64>(p - c)) : "null") +
                 " len=" + hex(len) + " err=0\n";
        }
        u32 len = 0;
        const GuestAddr p = locate_xstate_feature(m_mem, c, m_a.arch, 2, len, m_c);
        s += tag + " id=2 nulllen ptr=" + (p ? shex(static_cast<i64>(p - c)) : "null") + "\n";
        return s;
    }

    std::string getmask(const std::string& tag, GuestAddr c) {
        u64 m = 0xCCCC;
        const auto st = get_xstate_features_mask(m_mem, c, m_a.arch, m, m_c);
        return tag + " " + hex(st == XStateStatus::Ok) + " " + hex(error(st)) + " mask=" + hex(m) + "\n";
    }

    GuestAddr setup(GuestAddr buf, u32 fl, u8 fillv = 0) {
        fill(buf, fillv);
        return init(buf, fl, 0x10000, nullptr).ctx;
    }
    void set_mask(GuestAddr c, u64 m) { (void)set_xstate_features_mask(m_mem, c, m_a.arch, m, m_c); }

    GuestMemory m_mem;
    Arch m_a;
    XStateConfig m_c;
};

/// Regenerates the INIT, SETUP, LOCATE, GETMASK, SETMASK and COPY sections of
/// the recording and compares them line by line.
void replay(const std::string& file, const Arch& a) {
    const auto lines = read_lines(file);
    ASSERT_GT(lines.size(), 200u) << file;
    const XStateConfig cfg = vm_config(lines);
    ASSERT_EQ(cfg.enabled, 0x7u);
    ASSERT_TRUE(cfg.compaction);
    Replay r(a, cfg);
    const u64 enabled = cfg.enabled;

    std::vector<std::string> want;  // the lines this replay can regenerate
    std::string got;
    // ---- INIT: driven by the recorded case parameters ----
    for (usize i = 0; i < lines.size(); ++i) {
        const std::string& l = lines[i];
        if (l.rfind("INIT ", 0) != 0 || l.find(" query: ") == std::string::npos) continue;
        i64 fl = 0, cm = 0;
        field(l, "flags", fl);
        field(l, "cmask", cm);
        const bool v2 = l.find(" v2 ") != std::string::npos;
        const u64 cmask = static_cast<u64>(cm);
        const std::string head = l.substr(0, l.find(" flags="));
        want.push_back(l);
        const auto q = r.init(0, static_cast<u32>(fl), 0, v2 ? &cmask : nullptr);
        got += head + " flags=" + hex(static_cast<u32>(fl)) + " cmask=" + hex(cmask) +
               " query: " + hex(q.ok) + " " + hex(q.err) + " len=" + hex(q.len) + " ctxout=1111\n";
        if (i + 1 >= lines.size() || lines[i + 1].find(" bufadj=") == std::string::npos) continue;
        const std::string& b = lines[++i];
        want.push_back(b);
        i64 adj = 0, lenadj = 0;
        field(b, "bufadj", adj);
        field(b, "lenadj", lenadj);
        r.fill(kBufA, 0xCC);
        const GuestAddr buf = kBufA + static_cast<u64>(adj);
        const auto res = r.init(buf, static_cast<u32>(fl), static_cast<u32>(q.len + lenadj),
                                v2 ? &cmask : nullptr);
        got += head + " flags=" + hex(static_cast<u32>(fl)) + " bufadj=" + hex(static_cast<u64>(adj)) +
               " lenadj=" + shex(lenadj) + " buf: " + hex(res.ok) + " " + hex(res.err) +
               " len=" + hex(res.len) + " ctx=" + (res.ok ? shex(static_cast<i64>(res.ctx - buf)) : "null") + "\n";
        if (res.ok) {
            want.push_back(lines[++i]);
            got += r.dump(buf, res.ctx) + "\n";
        }
    }
    {
        const auto q = r.init(0, a.all | a.xstatef, 0x10000, nullptr);
        got += "INIT nullbuf_bigLen " + hex(q.ok) + " " + hex(q.err) + " len=" + hex(q.len) + "\n";
    }
    // ---- LOCATE / GETMASK / SETMASK on fresh records ----
    GuestAddr ca = r.setup(kBufA, a.all | a.xstatef);
    got += "SETUP ca 1 len=" + hex(r.init(0, a.all | a.xstatef, 0, nullptr).len) + "\n";
    got += r.locate_all("LOCATE initmask", ca);
    got += r.getmask("GETMASK fresh_init", ca);
    r.set_mask(ca, enabled);
    got += r.locate_all("LOCATE enabledmask", ca);
    {
        GuestAddr cb = r.setup(kBufB, a.all);
        got += r.locate_all("LOCATE noxstate_ctx", cb);
        got += r.getmask("GETMASK noxstate_ctx", cb);
        const auto st = set_xstate_features_mask(r.m_mem, cb, a.arch, 4, cfg);
        got += "SETMASK noxstate_ctx 4 " + hex(st == XStateStatus::Ok) + " " + hex(Replay::error(st)) +
               " flags=" + hex(r.flags(cb)) + "\n";
    }
    {
        r.fill(kBufB, 0);
        const u64 m4 = 4;
        const auto res = r.init(kBufB, a.all | a.xstatef, 0x10000, &m4);
        got += "SETUP init2_cmask4 " + hex(res.ok) + " len=" + hex(res.len) + "\n";
        got += r.dump(kBufB, res.ctx) + "\n";
        r.set_mask(res.ctx, enabled);
        got += r.locate_all("LOCATE init2_cmask4", res.ctx);
    }
    for (const u64 in : {0ull, 4ull, enabled, 8ull, enabled | 8ull, 1ull, 2ull, 3ull, 1ull << 63, enabled & ~3ull}) {
        ca = r.setup(kBufA, a.all | a.xstatef);
        const auto st = set_xstate_features_mask(r.m_mem, ca, a.arch, in, cfg);
        u64 m = 0xCCCC;
        const auto gs = get_xstate_features_mask(r.m_mem, ca, a.arch, m, cfg);
        u32 len = 0;
        (void)len;
        const GuestAddr x = ca + a.size;
        const GuestAddr h = x + static_cast<i32>(r.d(x + 16));
        got += "SETMASK in=" + hex(in) + " " + hex(st == XStateStatus::Ok) + " " + hex(Replay::error(st)) +
               " flags=" + hex(r.flags(ca)) + " getmask: " + hex(gs == XStateStatus::Ok) + " mask=" + hex(m) +
               " hdr.Mask=" + hex(r.q(h)) + " hdr.Compaction=" + hex(r.q(h + 8)) + "\n";
    }
    // ---- COPY: the probe's sources come from GetThreadContext of the
    // running thread, which here is a record with a non-zero PC and
    // accumulator and AVX upper halves in their initial state (hdr.Mask 0).
    struct Case {
        const char* n;
        u32 dinit, cflags;
        u64 dmask, smask;
    };
    const u32 X = a.xstatef, ALL = a.all;
    const Case cases[] = {
        {"x->x ALL|XSTATE", ALL | X, ALL | X, 0, ~0ull},
        {"x->x ALL", ALL | X, ALL, 0, ~0ull},
        {"x->x CONTROL", ALL | X, a.archf | 1, 0, ~0ull},
        {"x->x XSTATE", ALL | X, X, 0, ~0ull},
        {"x->x ALL|XSTATE dmask4", ALL | X, ALL | X, 4, ~0ull},
        {"x->x ALL|XSTATE smask0", ALL | X, ALL | X, ~0ull, 0},
        {"x->noX ALL|XSTATE", ALL, ALL | X, 0, ~0ull},
        {"x->noX ALL", ALL, ALL, 0, ~0ull},
        {"x->noX XSTATE", ALL, X, 0, ~0ull},
        {"x->CONTROLonly ALL", a.archf | 1, ALL, 0, ~0ull},
        {"x->x ZERO", ALL | X, 0, 0, ~0ull},
        {"x->x OTHERARCH", ALL | X, a.other | 1, 0, ~0ull},
        {"x->x ALL|0x200", ALL | X, ALL | 0x200, 0, ~0ull},
        {"noX->x ALL|XSTATE", ALL | X, ALL | X, 0, 1ull << 63},
    };
    const bool x64 = a.arch == ContextArch::X64;
    const u32 pc_off = x64 ? 0xF8 : 0xB8, ax_off = x64 ? 0x78 : 0xB0;
    for (const Case& c : cases) {
        const bool src_nox = c.smask == (1ull << 63);
        GuestAddr s = r.setup(kBufA, src_nox ? ALL : (ALL | X));
        GuestAddr dd = r.setup(kBufB, c.dinit);
        const u64 sm = c.smask == ~0ull ? enabled : c.smask;
        // GetThreadContext(s): the registers, and XINUSE = 0 for AVX.
        ASSERT_TRUE(r.m_mem.write_u64(s + pc_off, 0x401000).is_ok());
        ASSERT_TRUE(r.m_mem.write_u32(s + ax_off, 0x1234).is_ok());
        if (!src_nox) {
            u32 l = 0;
            const GuestAddr y = locate_xstate_feature(r.m_mem, s, a.arch, 2, l, cfg);
            ASSERT_NE(y, 0u);
            std::vector<u8> fillv(l, 0x5A);
            ASSERT_TRUE(r.m_mem.write_bytes(y, fillv.data(), l).is_ok());
            r.set_mask(s, sm);
        }
        if ((c.dinit & X) == X && c.dmask) r.set_mask(dd, c.dmask == ~0ull ? enabled : c.dmask);
        const auto st = copy_context(r.m_mem, dd, c.cflags, s, a.arch, cfg);
        u64 m = 0xCCCC;
        const auto gs = get_xstate_features_mask(r.m_mem, dd, a.arch, m, cfg);
        u32 l = 0;
        const GuestAddr y = locate_xstate_feature(r.m_mem, dd, a.arch, 2, l, cfg);
        const u32 yv = y ? (r.m_mem.read_u8(y).value_or(0) == 0x5A && r.m_mem.read_u8(y + l - 1).value_or(0) == 0x5A)
                         : 0xFF;
        const bool pc = r.q(dd + pc_off) == r.q(s + pc_off);
        const bool ax = r.d(dd + ax_off) == r.d(s + ax_off);
        const bool xmm0 = r.q(dd + 0x1A0) == r.q(s + 0x1A0) && r.q(dd + 0x1A8) == r.q(s + 0x1A8);
        got += std::string("COPY ") + c.n + " cflags=" + hex(c.cflags) + " " + hex(st == XStateStatus::Ok) + " " +
               hex(Replay::error(st)) + " dflags=" + hex(r.flags(dd)) + " dgetmask: " + hex(gs == XStateStatus::Ok) +
               " mask=" + hex(m) + (x64 ? " rip_copied=" : " eip_copied=") + hex(pc) +
               (x64 ? " rax_copied=" : " eax_copied=") + hex(ax) + (x64 ? std::string(" xmm0_copied=") + hex(xmm0) : std::string()) +
               " d_ymmh_5a=" + hex(yv) + "\n";
    }

    // The recorded lines for the same sections, in order.
    for (usize i = 0; i < lines.size(); ++i) {
        const std::string& l = lines[i];
        if (l.rfind("INIT nullbuf", 0) == 0 || l.rfind("SETUP", 0) == 0 || l.rfind("LOCATE", 0) == 0 ||
            l.rfind("GETMASK", 0) == 0 || l.rfind("SETMASK", 0) == 0 || l.rfind("COPY", 0) == 0) {
            want.push_back(l);
            if (l.rfind("SETUP init2", 0) == 0) want.push_back(lines[++i]);
        }
    }
    std::vector<std::string> mine;
    for (usize p = 0, n; (n = got.find('\n', p)) != std::string::npos; p = n + 1) mine.push_back(got.substr(p, n - p));
    // INIT lines were collected first in both lists; order matches the file.
    ASSERT_EQ(mine.size(), want.size()) << file;
    for (usize i = 0; i < mine.size(); ++i) EXPECT_EQ(mine[i], want[i]) << file << " line " << i;
}

} // namespace

TEST(XStateContextReplay, X64MatchesWindowsRecording) { replay("xstate_context_probe.expected", kX64); }

TEST(XStateContextReplay, X86MatchesWindowsRecording) { replay("xstate_context_probe.x86.expected", kX86); }

// Vitreo's own processor: CPUID leaf 0Dh with XCR0 = x87|SSE|AVX, the value
// XGETBV returns, and XSAVEOPT without XSAVEC.
TEST(XStateContextVitreo, ConfigComesFromTheGuestCpuid) {
    for (const bool long_mode : {true, false}) {
        const XStateConfig& c = guest_xstate_config(long_mode);
        CpuState cpu;
        EXPECT_EQ(c.enabled, cpu.xcr0);
        EXPECT_EQ(c.enabled, 0x7u);
        EXPECT_FALSE(c.compaction);
        EXPECT_EQ(c.standard_size, 0x340u);
        EXPECT_EQ(c.offset[2], 0x240u);
        EXPECT_EQ(c.size[2], 0x100u);
    }
}

// Without compaction the area has the standard layout: CompactionMask 0, and
// InitializeContext2's mask is not used (Learn InitializeContext2).
TEST(XStateContextVitreo, StandardLayoutIgnoresTheCompactionMask) {
    const XStateConfig& c = guest_xstate_config(true);
    GuestMemory mem;
    ASSERT_TRUE(mem.map_region(kBufA, kBufBytes, MemoryProtection::ReadWrite).is_ok());
    for (const u64 m : {0ull, 3ull, 4ull, ~0ull}) {
        const auto r = initialize_context(mem, kBufA, 0x10005F, 0x10000, &m, c);
        ASSERT_EQ(r.status, XStateStatus::Ok);
        EXPECT_EQ(r.required, 0x66Fu);
        EXPECT_EQ(mem.read_u32(kBufA + 0x4D0 + 16).value(), 0x30u);
        EXPECT_EQ(mem.read_u32(kBufA + 0x4D0 + 20).value(), 0x140u);
        EXPECT_EQ(mem.read_u64(kBufA + 0x508).value(), 0u);
        u32 len = 0;
        EXPECT_EQ(locate_xstate_feature(mem, kBufA, ContextArch::X64, 2, len, c), kBufA + 0x540);
        EXPECT_EQ(len, 0x100u);
    }
}

// CONTEXT_XSTATE in Get/SetThreadContext (store/load_context64 and 32): the
// header Mask selects AVX; a store reports it only while the upper halves
// are not in their initial state (the recording: GetThreadContext after the
// probe's AVX code left them zero reports hdr.Mask=0).
TEST(XStateContextVitreo, ThreadContextStoresAndLoadsAvx) {
    for (const bool x64 : {true, false}) {
        const XStateConfig& c = guest_xstate_config(x64);
        const ContextArch arch = x64 ? ContextArch::X64 : ContextArch::X86;
        const u32 fl = x64 ? 0x10005F : 0x1007F;
        const u32 size = x64 ? kContext64Size : kContext32Size;
        GuestMemory mem;
        ASSERT_TRUE(mem.map_region(kBufA, kBufBytes, MemoryProtection::ReadWrite).is_ok());
        const auto r = initialize_context(mem, kBufA, fl, 0x10000, nullptr, c);
        ASSERT_EQ(r.status, XStateStatus::Ok);
        ASSERT_EQ(set_xstate_features_mask(mem, r.context, arch, 7, c), XStateStatus::Ok);
        CpuState cpu;
        if (x64) cpu.init_long_mode();
        auto store = [&] {
            return x64 ? store_context64(mem, r.context, cpu, fl) == Context64Status::Ok
                       : store_context32(mem, r.context, cpu, fl) == Context32Status::Ok;
        };
        const GuestAddr header = r.context + size + mem.read_u32(r.context + size + 16).value();
        ASSERT_TRUE(store());
        EXPECT_EQ(mem.read_u64(header).value(), 0u) << x64;  // AVX in its initial state
        cpu.avx.ymm_high[3].u64_[1] = 0x1122334455667788ull;
        ASSERT_TRUE(set_xstate_features_mask(mem, r.context, arch, 7, c) == XStateStatus::Ok);
        ASSERT_TRUE(store());
        EXPECT_EQ(mem.read_u64(header).value(), 4u);
        EXPECT_EQ(mem.read_u64(header + 0x40 + 3 * 16 + 8).value(), 0x1122334455667788ull);
        // Load: Mask 4 brings the area in; Mask 0 leaves the registers alone.
        ASSERT_TRUE(mem.write_u64(header + 0x40 + 5 * 16, 0xABCDull).is_ok());
        CpuState next;
        if (x64) next.init_long_mode();
        const bool ok = x64 ? load_context64(mem, r.context, next, false) == Context64Status::Ok
                            : load_context32(mem, r.context, next) == Context32Status::Ok;
        ASSERT_TRUE(ok);
        EXPECT_EQ(next.avx.ymm_high[5].u64_[0], 0xABCDull);
        EXPECT_EQ(next.avx.ymm_high[3].u64_[1], 0x1122334455667788ull);
        ASSERT_TRUE(mem.write_u64(header, 0).is_ok());
        CpuState keep;
        if (x64) keep.init_long_mode();
        keep.avx.ymm_high[5].u64_[0] = 0x77;
        ASSERT_TRUE(x64 ? load_context64(mem, r.context, keep, false) == Context64Status::Ok
                        : load_context32(mem, r.context, keep) == Context32Status::Ok);
        EXPECT_EQ(keep.avx.ymm_high[5].u64_[0], 0x77u);
    }
}
