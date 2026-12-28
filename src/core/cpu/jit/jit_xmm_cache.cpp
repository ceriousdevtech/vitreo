// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_xmm_cache.cpp
/// @brief The JIT XMM register cache
///
/// Split out of jit_compiler.cpp by pure code motion; see that file for
/// the JIT register convention.

#include "jit_crash_breadcrumbs.hpp"

#include "jit_compiler.hpp"
#include "jit_emit_internal.hpp"
#include "jit_symbol_map.hpp"
#include "jit_split_layout.hpp"
#include "ir/jit_ir.hpp"
#include "stencils.hpp"
#include "jit_coverage.hpp"
#include "jit_stats.hpp"
#include "core/cpu/decode/guest_mapped_reader.hpp"
#include "flag_liveness.hpp"
#include "jit_helpers.hpp"
#include "idiom_detector.hpp"
#include "direct_access.hpp"
#include "linear_fault.hpp"
#include "hot_block_dump.hpp"
#include "../../memory/jit_region_registry.hpp"
#include "core/cpu/lock_prefix.hpp"
#include "../../memory/mem_watch.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "core/math/host_fenv.hpp"
#include "core/base/perf_window.hpp"
#include "core/cpu/decode/opcodes.hpp"  // inlinable perf_window_active_fast()
#include "core/cpu/jit/core_jit_switches.hpp"
#include <vitreo/diagnostics.hpp>

#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <sys/mman.h>
#include <pthread.h>
#include <unistd.h>
#include <libkern/OSCacheControl.h>
#include <malloc/malloc.h>

namespace vitreo::cpu::jit {

using namespace jit_detail;

namespace {
// VITREO_JIT_XMM_CACHE_STATS=1: MEASUREMENT PROBE, not an optimisation.
// Compile-time, unweighted: per opcode, how often an instruction was
// cache-aware, and how many live cache entries a non-aware one dropped
// (helper call / VEX / written operand). Names the next lowering to make
// cache-aware. Dumped to stderr every 2^16 noted vector instructions.
struct XmmCacheStats {
    std::atomic<u64> aware[opcode_count()]{};
    std::atomic<u64> dropped[opcode_count()]{};
    std::atomic<u64> clobber[opcode_count()]{};
    std::atomic<u64> noted{0};
    std::atomic<u64> source_hit{0};   // xmm_cache_source found it cached
    std::atomic<u64> source_miss{0};  // ... and had to load it
};
XmmCacheStats* xmm_cache_stats() {
    static XmmCacheStats* const stats =
        switches::core_jit::jit_xmm_cache_stats.enabled()
            ? new XmmCacheStats()
            : nullptr;
    return stats;
}
void xmm_cache_stats_dump(XmmCacheStats& st) {
    struct Row { u64 key; usize op; };
    std::vector<Row> rows;
    for (usize op = 0; op < opcode_count(); ++op) {
        const u64 a = st.aware[op].load(std::memory_order_relaxed);
        const u64 d = st.dropped[op].load(std::memory_order_relaxed);
        const u64 c = st.clobber[op].load(std::memory_order_relaxed);
        if (a + d + c != 0) rows.push_back({d + c, op});
    }
    std::sort(rows.begin(), rows.end(),
              [](const Row& x, const Row& y) { return x.key > y.key; });
    std::fprintf(stderr,
                 "[jit-xmm-stats] noted=%llu source hit=%llu miss=%llu "
                 "top droppers:\n",
                 static_cast<unsigned long long>(st.noted.load()),
                 static_cast<unsigned long long>(st.source_hit.load()),
                 static_cast<unsigned long long>(st.source_miss.load()));
    for (usize i = 0; i < rows.size() && i < 40; ++i) {
        const usize op = rows[i].op;
        std::fprintf(stderr,
                     "[jit-xmm-stats]   %-28s aware=%llu dropped=%llu "
                     "clobbered=%llu\n",
                     opcode_name(static_cast<Opcode>(op)),
                     static_cast<unsigned long long>(st.aware[op].load()),
                     static_cast<unsigned long long>(st.dropped[op].load()),
                     static_cast<unsigned long long>(st.clobber[op].load()));
    }
}
}  // namespace

bool JitCompiler::xmm_cache_on() const noexcept {
    // The store-ring recorder (a diagnostic) calls C through a trampoline
    // on the hot path of every store, which may clobber V16-V31.
    return m_cfg.xmm_cache && m_block_is_64bit && !m_ir_emit_active &&
           !m_vec_lane_split && !m_vec_hi_lane && !m_current_original_vex &&
           !m_flushing_cold_arms && m_hot_end_pos == 0 && !m_store_ring_stores;
}

u8 JitCompiler::xmm_cache_source(u8 xmm) {
    const u8 v = static_cast<u8>(kXmmCacheBase + xmm);
    if (XmmCacheStats* st = xmm_cache_stats(); st != nullptr) {
        ((m_xmm_cache & (1u << xmm)) != 0 ? st->source_hit : st->source_miss)
            .fetch_add(1, std::memory_order_relaxed);
    }
    if ((m_xmm_cache & (1u << xmm)) == 0) {
        xmm_dse_forget(static_cast<u16>(1u << xmm));
        emit(arm64::ldr_q_uoff(v, REG_CPU_STATE, xmm_u64_off(xmm, 0) >> 4));
        m_xmm_cache = static_cast<u16>(m_xmm_cache | (1u << xmm));
    }
    return v;
}

void JitCompiler::emit_xmm_cache_reload(u16 mask) {
    AttrScope attr_scope(*this, EmitAttribution::GprState);
    xmm_dse_forget(mask);
    for (u8 n = 0; n < kXmmCacheCount; ++n) {
        if ((mask & (1u << n)) == 0) continue;
        emit(arm64::ldr_q_uoff(static_cast<u8>(kXmmCacheBase + n),
                               REG_CPU_STATE, xmm_u64_off(n, 0) >> 4));
    }
}


void JitCompiler::xmm_cache_note_instruction(
        const DecodedInstruction& instr) noexcept {
    // A dead-store candidate needs its XMM continuously in the cache from
    // the earlier store on: whatever the body below drops, it forgets.
    struct DseTail {
        JitCompiler& c;
        ~DseTail() {
            c.m_xmm_wt_pending =
                static_cast<u16>(c.m_xmm_wt_pending & c.m_xmm_cache);
        }
    } dse_tail{*this};
    if (m_vregs_clobbered) m_xmm_wt_pending = 0;
    if (XmmCacheStats* st = xmm_cache_stats(); st != nullptr &&
        static_cast<usize>(instr.opcode) < opcode_count()) {
        const usize op = static_cast<usize>(instr.opcode);
        if (m_xmm_cache_aware && !m_vregs_clobbered) {
            st->aware[op].fetch_add(1, std::memory_order_relaxed);
        }
        if (m_xmm_cache_aware || m_vregs_clobbered || instr.prefixes.vex) {
            if ((st->noted.fetch_add(1, std::memory_order_relaxed) &
                 ((1u << 16) - 1)) == 0) {
                xmm_cache_stats_dump(*st);
            }
        }
        if (m_vregs_clobbered && m_xmm_cache != 0) {
            st->clobber[op].fetch_add(
                static_cast<u64>(__builtin_popcount(m_xmm_cache)),
                std::memory_order_relaxed);
        }
    }
    if (m_xmm_cache == 0) return;
    if (m_vregs_clobbered) {
        m_xmm_cache = 0;
        return;
    }
    if (m_xmm_cache_aware) return;
    const u16 before = m_xmm_cache;
    xmm_cache_drop_written(instr);
    if (XmmCacheStats* st = xmm_cache_stats(); st != nullptr &&
        before != m_xmm_cache &&
        static_cast<usize>(instr.opcode) < opcode_count()) {
        st->dropped[static_cast<usize>(instr.opcode)].fetch_add(
            static_cast<u64>(__builtin_popcount(before & ~m_xmm_cache)),
            std::memory_order_relaxed);
    }
}

void JitCompiler::xmm_cache_drop_written(
        const DecodedInstruction& instr) noexcept {
    m_xmm_cache = static_cast<u16>(m_xmm_cache & ~xmm_cache_written_mask(instr));
}

u16 JitCompiler::xmm_cache_written_mask(
        const DecodedInstruction& instr) noexcept {
    // VEX and EVEX forms can write a register named outside the operand list
    // (VEX.vvvv, the is4 immediate), and the state-restore instructions name
    // none: all of them.
    if (instr.prefixes.vex || instr.prefixes.evex) return 0xFFFF;
    switch (instr.opcode) {
    case Opcode::FXRSTOR_M512:
    case Opcode::XRSTOR_M:
    case Opcode::VZEROALL:
        return 0xFFFF;
    default:
        break;
    }
    // A legacy-encoded instruction writes at most its first operand (Intel
    // SDM Vol. 2 operand order: destination first) -- none for the
    // read-only compares below -- plus XMM0 for the two string compares
    // whose mask result is implicit (PCMPESTRM/PCMPISTRM).
    // IsaMatrixExec.LegacyFormsWriteOnlyTheXmmsTheCacheDrops checks this
    // against the interpreter on every executable form.
    u16 mask = 0;
    // The compares that only set EFLAGS (COMISS/UCOMISS/COMISD/UCOMISD,
    // PTEST) and the index forms of the string compares (PCMPESTRI/
    // PCMPISTRI write ECX) read their first operand; they write no XMM.
    const bool reads_only = sse_writes_only_flags(instr.opcode) ||
        instr.opcode == Opcode::PCMPESTRI_XMM_XMMM128_IMM8 ||
        instr.opcode == Opcode::PCMPISTRI_XMM_XMMM128_IMM8;
    if (!reads_only && instr.operand_count > 0 &&
        instr.operands[0].type == OperandType::Reg128) {
        mask = static_cast<u16>(1u << (instr.operands[0].reg & 15));
    }
    if (instr.opcode == Opcode::PCMPESTRM_XMM_XMMM128_IMM8 ||
        instr.opcode == Opcode::PCMPISTRM_XMM_XMMM128_IMM8) {
        mask = static_cast<u16>(mask | 1u);
    }
    return mask;
}

u32 JitCompiler::xmm_rebind_v01(u32 enc, u8 d, u8 v0, u8 v1) noexcept {
    const u8 rd = static_cast<u8>(enc & 31u);
    const u8 rn = static_cast<u8>((enc >> 5) & 31u);
    const u8 rm = static_cast<u8>((enc >> 16) & 31u);
    assert(rd == 0 && rn <= 1 && rm <= 1 &&
           "xmm_rebind_v01 expects a three-register NEON word on V0/V1");
    (void)rd;
    const auto map = [&](u8 r) -> u32 { return r == 0 ? v0 : v1; };
    return (enc & ~(0x1Fu | (0x1Fu << 5) | (0x1Fu << 16))) |
           static_cast<u32>(d) | (map(rn) << 5) | (map(rm) << 16);
}

bool JitCompiler::xmm_cache_rr(u32 enc, u8 d, u8 s1, u8 s2) {
    if (!xmm_cache_fits(d, s1, s2)) return false;
    const u8 v1 = xmm_cache_source(s1);
    const u8 v2 = xmm_cache_source(s2);
    const u8 vd = static_cast<u8>(kXmmCacheBase + d);
    emit(xmm_rebind_v01(enc, vd, v1, v2));
    emit_xmm_wt_store(d);
    xmm_cache_publish(d);
    m_xmm_cache_aware = true;
    return true;
}

void JitCompiler::xmm_cache_rm(u32 enc, u8 d, u8 s1) {
    assert(xmm_cache_fits(d, s1));
    const u8 v1 = xmm_cache_source(s1);
    const u8 vd = static_cast<u8>(kXmmCacheBase + d);
    emit(xmm_rebind_v01(enc, vd, v1, 1));
    emit_xmm_wt_store(d);
    xmm_cache_publish(d);
    m_xmm_cache_aware = true;
}

bool JitCompiler::emit_xmm_cache_copy(u8 d, u8 s) {
    if (!xmm_cache_fits(d, s)) return false;
    const u8 vd = static_cast<u8>(kXmmCacheBase + d);
    if ((m_xmm_cache & (1u << s)) != 0) {
        if (s != d) {
            emit(arm64::mov_v16b(vd, static_cast<u8>(kXmmCacheBase + s)));
        }
    } else {
        xmm_dse_forget(static_cast<u16>(1u << s));
        emit(arm64::ldr_q_uoff(vd, REG_CPU_STATE, xmm_u64_off(s, 0) >> 4));
    }
    emit_xmm_wt_store(d);
    xmm_cache_publish(d);
    m_xmm_cache_aware = true;
    return true;
}

bool JitCompiler::emit_xmm_cache_binop(const DecodedInstruction& instr,
                                       const Operand& rm, u64 next_rip,
                                       u32 enc, u8 d, u8 s1,
                                       bool xor_zero_idiom) {
    if (is_register_operand(rm.type)) {
        const u8 s2 = static_cast<u8>(rm.reg & 15);
        if (!xmm_cache_fits(d, s1, s2)) return false;
        if (xor_zero_idiom && s2 == s1) {
            // A register XORed with itself is zero whatever it holds (Intel
            // SDM Vol. 2 PXOR/XORPS/XORPD), so the idiom reads no source.
            const u8 vd = static_cast<u8>(kXmmCacheBase + d);
            // MOVI, since EOR of a register with itself still waits for it.
            emit(arm64::movi_v16b(vd, 0));
            emit_xmm_wt_store(d);
            xmm_cache_publish(d);
            m_xmm_cache_aware = true;
            return true;
        }
        return xmm_cache_rr(enc, d, s1, s2);
    }
    if (!is_memory_operand(rm.type) || !xmm_cache_fits(d, s1) ||
        !m_block_is_64bit || !m_cfg.linear64 || !m_cfg.linear64_vec128 ||
        !m_linear_base_pinned) {
        return false;
    }
    // Legacy SSE needs a 16-byte-aligned m128 on these forms, measured on
    // silicon (tools/oracle_probe/sse_align_probe.c); VEX forms do not.
    // The VEX.128 bridge clears prefixes.vex, hence m_current_original_vex.
    const bool aligned = !instr.prefixes.vex && !m_current_original_vex;
    const u8 ea = emit_ea64(REG_SCRATCH2, rm.mem, next_rip);
    if (aligned) emit_align_check(ea, false);
    emit_linear64_load128(1, ea, aligned);
    xmm_cache_rm(enc, d, s1);
    return true;
}

bool JitCompiler::emit_xmm_cache_copy_lane0(u8 d, u8 s, bool qword) {
    if (!xmm_cache_fits(d, s) || m_vregs_clobbered) return false;
    if (d != s) {
        const u8 vs = xmm_cache_source(s);
        const u8 vd = xmm_cache_source(d);
        emit(arm64::ins_v_elem(vd, 0, vs, 0, qword ? arm64::VS_D : arm64::VS_S));
        emit_xmm_wt_store(d);
        xmm_cache_publish(d);
    }
    m_xmm_cache_aware = true;
    return true;
}

bool JitCompiler::emit_xmm_cache_insert_gpr(u8 d, u8 lane, u8 gpr, bool qword) {
    if (!xmm_cache_fits(d) || m_vregs_clobbered) return false;
    const u8 vd = xmm_cache_source(d);
    emit(arm64::ins_v_gpr(vd, lane, gpr, qword ? arm64::VS_D : arm64::VS_S));
    emit_xmm_wt_store(d);
    xmm_cache_publish(d);
    m_xmm_cache_aware = true;
    return true;
}

bool JitCompiler::emit_xmm_cache_zext_gpr64(u8 d, u8 gpr) {
    if (!xmm_cache_fits(d) || m_vregs_clobbered) return false;
    // FMOV D zeroes bits 127:64.
    emit(arm64::fmov_d_from_x(static_cast<u8>(kXmmCacheBase + d), gpr));
    emit_xmm_wt_store(d);
    xmm_cache_publish(d);
    m_xmm_cache_aware = true;
    return true;
}

// ---- VITREO_JIT_XMM_DSE --------------------------------------------------

namespace {
std::atomic<u64> g_dse_candidates{0};
std::atomic<u64> g_dse_applied{0};
std::atomic<u64> g_dse_refused[8]{};
enum DseRefusal : u8 {
    kDseBranch = 0,     // a branch that may leave the pair (exit, call, back)
    kDseUnknownWord,    // placeholder or trap word that is not a known stub
    kDseStubMismatch,   // a stub inside the pair does not hold the XMM live
    kDseMemory,         // a load/store whose base is not provably guest/ctx
    kDseCpuStateXmm,    // a CpuState access overlapping the XMM's slot
    kDseNoSite,         // a word outside every recorded fault site
    kDseFirstInsn,      // the storing instruction may fault after its store
    kDseOther,
};
const char* const kDseRefusalNames[8] = {
    "branch", "unknown-word", "stub-mismatch", "memory", "cpustate-xmm",
    "no-site", "first-insn", "other"};

struct DseStatsDump {
    ~DseStatsDump() {
        if (!switches::core_jit::jit_xmm_cache_stats.enabled()) return;
        std::fprintf(stderr,
                     "[jit-xmm-dse] candidates=%llu applied=%llu",
                     static_cast<unsigned long long>(g_dse_candidates.load()),
                     static_cast<unsigned long long>(g_dse_applied.load()));
        for (int i = 0; i < 8; ++i) {
            const u64 n = g_dse_refused[i].load();
            if (n != 0) {
                std::fprintf(stderr, " %s=%llu", kDseRefusalNames[i],
                             static_cast<unsigned long long>(n));
            }
        }
        std::fprintf(stderr, "\n");
    }
};
DseStatsDump g_dse_stats_dump;

[[nodiscard]] i64 sext(u32 v, unsigned bits) noexcept {
    const u32 sign = 1u << (bits - 1);
    return static_cast<i64>(static_cast<i32>((v ^ sign) - sign));
}

/// Byte range [off, off + bytes) a load/store with base register @p w
/// addresses, for the immediate forms emitted against X19. False when the
/// word is a form this does not decode (the caller refuses).
[[nodiscard]] bool ldst_imm_range(u32 w, i64& off, i64& bytes) noexcept {
    const u32 size = w >> 30;
    const bool simd = ((w >> 26) & 1u) != 0;
    const u32 opc = (w >> 22) & 3u;
    // LDR/STR (immediate, unsigned offset).
    if ((w & 0x3B000000u) == 0x39000000u) {
        u32 scale = size;
        if (simd && size == 0 && opc >= 2) scale = 4;
        off = static_cast<i64>((w >> 10) & 0xFFFu) << scale;
        bytes = i64{1} << scale;
        return true;
    }
    // LDUR/STUR (unscaled immediate).
    if ((w & 0x3B200C00u) == 0x38000000u) {
        u32 scale = size;
        if (simd && size == 0 && opc >= 2) scale = 4;
        off = sext((w >> 12) & 0x1FFu, 9);
        bytes = i64{1} << scale;
        return true;
    }
    // LDP/STP (signed offset only; pre/post-index would move the base).
    if ((w & 0x3B800000u) == 0x29000000u) {
        const u32 popc = w >> 30;
        u32 scale;
        if (simd) {
            if (popc == 3) return false;
            scale = 2 + popc;
        } else {
            if (popc == 0) scale = 2;
            else if (popc == 2) scale = 3;
            else return false;
        }
        off = sext((w >> 15) & 0x7Fu, 7) * (i64{1} << scale);
        bytes = i64{2} << scale;
        return true;
    }
    return false;
}

constexpr u32 kNop = 0xD503201Fu;
}  // namespace

void JitCompiler::xmm_cache_adopt_instruction(const DecodedInstruction& instr,
                                              usize start, u16 cached_in) {
    if (m_xmm_cache_aware || m_vregs_clobbered || !xmm_cache_on() ||
        instr.prefixes.vex || instr.prefixes.evex) {
        return;
    }
    const usize end = m_code_buf.size();
    if (end <= start) return;
    // XMMs whose cache register equals CpuState's slot at the word being
    // looked at: the entries the lowering found and has not dropped.
    u16 live = static_cast<u16>(m_xmm_cache & cached_in);
    bool skips_last = false;  // some path reaches `end` past the last word
    for (usize p = start; p < end; ++p) {
        const u32 w = m_code_buf[p];
        i64 disp = 0;
        if ((w & 0xFC000000u) == 0x14000000u) disp = sext(w & 0x3FFFFFFu, 26);
        else if ((w & 0xFF000010u) == 0x54000000u ||
                 (w & 0x7E000000u) == 0x34000000u) disp = sext((w >> 5) & 0x7FFFFu, 19);
        else if ((w & 0x7E000000u) == 0x36000000u) disp = sext((w >> 5) & 0x3FFFu, 14);
        else if ((w & 0x1C000000u) == 0x14000000u &&
                 (w & 0xFE000000u) == 0xD6000000u) return;  // BR/BLR/RET
        if (disp < 0) return;  // a loop: words do not run in order
        if (disp > 0 && static_cast<i64>(p) + disp >= static_cast<i64>(end)) {
            skips_last = true;
        }
    }
    for (const DeferredColdArm& arm : m_deferred_cold_arms) {
        if (arm.resume_pos == end) skips_last = true;
    }
    for (usize p = start; p < end; ++p) {
        const u32 w = m_code_buf[p];
        if ((w & 0x0A000000u) != 0x08000000u || ((w >> 5) & 31u) != REG_CPU_STATE) {
            continue;
        }
        i64 off = 0, bytes = 0;
        if (!ldst_imm_range(w, off, bytes)) return;
        const u8 rt = static_cast<u8>(w & 31u);
        const bool load_q = (w & 0xFFC00000u) == 0x3DC00000u;
        const bool load_d = (w & 0xFFC00000u) == 0xFD400000u;
        const bool load_s = (w & 0xFFC00000u) == 0xBD400000u;
        const bool store_q = (w & 0xFFC00000u) == 0x3D800000u;
        const bool is_load = load_q || load_d || load_s ||
            (((w >> 22) & 3u) != 0 && (w & 0x3F000000u) == 0x39000000u);
        for (u8 n = 0; n < kXmmCacheCount; ++n) {
            const i64 slot = xmm_u64_off(n, 0);
            if (off + bytes <= slot || off >= slot + 16) continue;
            const u16 bit = static_cast<u16>(1u << n);
            const u8 v = static_cast<u8>(kXmmCacheBase + n);
            if (is_load) {
                // The value is already in V<16+n>.
                if ((live & bit) == 0 || off != slot) continue;
                if (load_q) m_code_buf[p] = arm64::mov_v16b(rt, v);
                else if (load_d) m_code_buf[p] = arm64::fmov_d_from_d(rt, v);
                else if (load_s) m_code_buf[p] = arm64::fmov_s_from_s(rt, v);
                continue;
            }
            live = static_cast<u16>(live & ~bit);
            if (store_q && off == slot && p + 1 == end && !skips_last &&
                xmm_cache_written_mask(instr) == bit) {
                if (rt != v) emit(arm64::mov_v16b(v, rt));
                xmm_cache_publish(n);
                m_xmm_wt_pending = static_cast<u16>(m_xmm_wt_pending & ~bit);
                m_xmm_cache_aware = true;
                return;
            }
        }
    }
}

void JitCompiler::emit_xmm_wt_store(u8 d) {
    const u32 pos = static_cast<u32>(m_code_buf.size());
    emit(arm64::str_q_uoff(static_cast<u8>(kXmmCacheBase + d), REG_CPU_STATE,
                           xmm_u64_off(d, 0) >> 4));
    if (!m_cfg.xmm_dse || m_hot_end_pos != 0) return;
    const u16 bit = static_cast<u16>(1u << d);
    if ((m_xmm_wt_pending & bit) != 0 && !m_vregs_clobbered) {
        m_xmm_dse_kills.push_back({m_xmm_wt_pos[d], pos, d});
    }
    m_xmm_wt_pending = static_cast<u16>(m_xmm_wt_pending | bit);
    m_xmm_wt_pos[d] = pos;
}

void JitCompiler::emit_xmm_dse_flush(u16 mask) {
    for (u8 n = 0; n < kXmmCacheCount; ++n) {
        if ((mask & (1u << n)) == 0) continue;
        const u8 v = static_cast<u8>(kXmmCacheBase + n);
        const u32 slot = xmm_u64_off(n, 0) >> 4;
        // Neighbours leave together, inside STP's signed 7-bit reach.
        if (n + 1 < kXmmCacheCount && (mask & (2u << n)) != 0 && slot < 64) {
            emit(arm64::stp_q_off(v, static_cast<u8>(v + 1), REG_CPU_STATE, slot));
            ++n;
            continue;
        }
        emit(arm64::str_q_uoff(v, REG_CPU_STATE, slot));
    }
}

u16 JitCompiler::xmm_dse_dirty_at(usize pos) const noexcept {
    u16 dirty = 0;
    for (const XmmDseKill& k : m_xmm_dse_kills) {
        if (k.old_pos < pos && pos < k.new_pos) {
            dirty = static_cast<u16>(dirty | (1u << k.xmm));
        }
    }
    return dirty;
}

void JitCompiler::xmm_dse_resolve() {
    if (m_xmm_dse_resolved) return;
    m_xmm_dse_resolved = true;
    std::vector<XmmDseKill> candidates;
    candidates.swap(m_xmm_dse_kills);  // m_xmm_dse_kills: the applied ones
    if (candidates.empty()) return;
    g_dse_candidates.fetch_add(candidates.size(), std::memory_order_relaxed);
    const auto refuse_all = [&](DseRefusal why) {
        g_dse_refused[why].fetch_add(candidates.size(),
                                     std::memory_order_relaxed);
    };
    if (!m_cfg.xmm_dse || m_residency_variant || m_xmm_dse_site_overflow ||
        !m_block_is_64bit || m_insn_pos_count == 0) {
        refuse_all(kDseOther);
        return;
    }
    constexpr usize npos = static_cast<usize>(-1);

    // Hot placeholder words (still 0) that the cold flush will patch into
    // branches to a stub which stores xmm_flush first: position -> stub.
    struct StubRef {
        usize pos;
        u32 index;
        enum : u8 { Mem, Align, Field } kind;
    };
    std::vector<StubRef> stub_refs;
    for (u32 i = 0; i < m_cold_mem_stubs.size(); ++i) {
        const ColdMemStub& st = m_cold_mem_stubs[i];
        for (const usize p : {st.below_branch_pos, st.above_branch_pos,
                              st.overflow_branch_pos,
                              st.permission_below_branch_pos,
                              st.permission_above_branch_pos,
                              st.protection_generation_branch_pos,
                              st.mixed_page_branch_pos,
                              st.mixed_page_branch2_pos,
                              st.host_page_cross_branch_pos,
                              st.watch_branch_pos, st.smc_branch_pos}) {
            if (p == npos || p >= m_code_buf.size() || m_code_buf[p] != 0) continue;
            stub_refs.push_back({p, i, StubRef::Mem});
        }
    }
    for (u32 i = 0; i < m_cold_align_checks.size(); ++i) {
        const usize p = m_cold_align_checks[i].branch_pos;
        if (p < m_code_buf.size() && m_code_buf[p] == 0) {
            stub_refs.push_back({p, i, StubRef::Align});
        }
    }
    for (u32 i = 0; i < m_field.arms.size(); ++i) {
        stub_refs.push_back({m_field.arms[i].branch_pos, i, StubRef::Field});
    }
    std::sort(stub_refs.begin(), stub_refs.end(),
              [](const StubRef& a, const StubRef& b) { return a.pos < b.pos; });

    // Recorded instruction containing hot word @p pos, or -1.
    const auto insn_at = [&](usize pos) -> i64 {
        for (u32 i = 0; i < m_insn_pos_count && i < kMaxInsnArmPos; ++i) {
            if (pos >= m_insn_arm_pos[i] && pos < m_insn_arm_end[i]) return i;
        }
        return -1;
    };
    const auto is_ldst = [](u32 w) { return (w & 0x0A000000u) == 0x08000000u; };

    const auto check = [&](const XmmDseKill& k) -> int {
        const u8 d = k.xmm;
        const u16 bit = static_cast<u16>(1u << d);
        const u32 slot = xmm_u64_off(d, 0);
        // The instruction that made the earlier store: any of its own words
        // after the store must not be able to fault, since at a fault there
        // its cache-entry state is the instruction's START state.
        const i64 first = insn_at(k.old_pos);
        if (first < 0 || insn_at(k.new_pos) < 0) return kDseNoSite;
        for (usize p = k.old_pos + 1; p < k.new_pos; ++p) {
            const i64 ins = insn_at(p);
            const u32 w = m_code_buf[p];
            if (ins < 0) {
                // Between instruction intervals (none in a straight hot run).
                return kDseNoSite;
            }
            if (ins == first && is_ldst(w)) {
                const u8 rn = static_cast<u8>((w >> 5) & 31u);
                if (rn != REG_CPU_STATE) return kDseFirstInsn;
            }
            if (ins != first && (m_insn_xmm_in[static_cast<usize>(ins)] & bit) == 0) {
                return kDseStubMismatch;
            }
            if (w == 0) {
                const auto it = std::lower_bound(
                    stub_refs.begin(), stub_refs.end(), p,
                    [](const StubRef& r, usize v) { return r.pos < v; });
                if (it == stub_refs.end() || it->pos != p) return kDseUnknownWord;
                if (it->kind == StubRef::Field) {
                    if ((m_field.arms[it->index].xmm_live & bit) == 0) return kDseStubMismatch;
                } else if (it->kind == StubRef::Align) {
                    if ((m_cold_align_checks[it->index].xmm_cache_live & bit) == 0)
                        return kDseStubMismatch;
                } else {
                    const ColdMemStub& st = m_cold_mem_stubs[it->index];
                    if ((st.xmm_cache_live & bit) == 0) return kDseStubMismatch;
                    if (!st.is_store && (st.dst_arm == kXmmCacheBase + d ||
                                         ((st.is_vec128 || st.is_vec256) &&
                                          st.dst_arm2 == kXmmCacheBase + d))) {
                        return kDseStubMismatch;
                    }
                }
                continue;
            }
            if ((w & 0x1C000000u) == 0x14000000u) {
                // Branches, exception generation and system.
                i64 target = -1;
                if ((w & 0xFC000000u) == 0x14000000u) {          // B
                    target = static_cast<i64>(p) + sext(w & 0x3FFFFFFu, 26);
                } else if ((w & 0xFF000010u) == 0x54000000u) {   // B.cond
                    target = static_cast<i64>(p) + sext((w >> 5) & 0x7FFFFu, 19);
                } else if ((w & 0x7E000000u) == 0x34000000u) {   // CBZ/CBNZ
                    target = static_cast<i64>(p) + sext((w >> 5) & 0x7FFFFu, 19);
                } else if ((w & 0x7E000000u) == 0x36000000u) {   // TBZ/TBNZ
                    target = static_cast<i64>(p) + sext((w >> 5) & 0x3FFFu, 14);
                } else if ((w & 0xFFFFF0FFu) == 0xD50330BFu ||   // DMB
                           (w & 0xFFFFF0FFu) == 0xD503309Fu ||   // DSB
                           (w & 0xFFFFFFE0u) == 0xD53B4200u ||   // MRS NZCV
                           (w & 0xFFFFFFE0u) == 0xD51B4200u) {   // MSR NZCV
                    continue;
                } else {
                    return kDseBranch;  // BL, BR/BLR/RET, SVC/BRK, hints
                }
                if (target <= static_cast<i64>(p) ||
                    target > static_cast<i64>(k.new_pos)) {
                    return kDseBranch;
                }
                continue;
            }
            if (w < 0x10000u) return kDseUnknownWord;  // UDF / placeholder
            if (!is_ldst(w)) continue;  // data processing
            const u8 rn = static_cast<u8>((w >> 5) & 31u);
            if (rn == REG_CPU_STATE) {
                i64 off = 0, bytes = 0;
                if (!ldst_imm_range(w, off, bytes)) return kDseMemory;
                if (off < static_cast<i64>(slot) + 16 &&
                    off + bytes > static_cast<i64>(slot)) {
                    return kDseCpuStateXmm;
                }
                continue;
            }
            if (rn == REG_JIT_CTX || rn == 31 || rn == REG_LINEAR_BASE ||
                rn == REG_ESP_FRAME) {
                continue;
            }
            // At the guest address itself: a refused one leaves every register
            // as it was.
            if (m_cfg.linear64_jit_view && decode_direct_access(w)) continue;
            if (!m_block_is_64bit && m_cfg.linear32_jit_view && decode_direct32_access(w)) {
                continue;
            }
            if (rn == 16 || rn == 17) {
                // A guest address: ADD Xrn, X14, Xm (LSL #0), possibly
                // advanced by ADD Xrn, Xrn, #imm, with only loads/stores
                // that do not write Xrn in between (the LDAPR halves).
                bool guest = field_access_at(p);
                for (usize q = p; !guest && rn == StackWindowPlan::kAnchor && q > 0;) {
                    const u32 prev = m_code_buf[--q];
                    guest = (prev & 0xFFE0FC1Fu) == (0x8B000000u | StackWindowPlan::kAnchor) &&
                            ((prev >> 5) & 31u) == REG_LINEAR_BASE;
                    const bool advanced = (prev & 0xBFC003FFu) ==
                        (0x91000000u | (rn << 5) | rn);
                    if (guest || (!advanced && word_ends_anchor(prev))) break;
                }
                for (usize q = p; !guest && q > k.old_pos + 1 && q + 4 > p;) {
                    const u32 prev = m_code_buf[--q];
                    if ((prev & 0xFFE0FC00u) == 0x8B000000u &&
                        ((prev >> 5) & 31u) == REG_LINEAR_BASE &&
                        (prev & 31u) == rn) {
                        guest = true;
                        break;
                    }
                    const bool add_self =
                        (prev & 0xFFC00000u) == 0x91000000u &&
                        ((prev >> 5) & 31u) == rn && (prev & 31u) == rn;
                    const bool ldst_other = is_ldst(prev) && (prev & 31u) != rn &&
                        ((prev >> 5) & 31u) == rn;
                    if (!add_self && !ldst_other) break;
                }
                if (guest) continue;
            }
            return kDseMemory;
        }
        return -1;
    };

    for (const XmmDseKill& k : candidates) {
        const int why = check(k);
        if (why >= 0) {
            g_dse_refused[why].fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        m_xmm_dse_kills.push_back(k);
    }
    if (m_xmm_dse_kills.empty()) return;
    g_dse_applied.fetch_add(m_xmm_dse_kills.size(), std::memory_order_relaxed);
    for (const XmmDseKill& k : m_xmm_dse_kills) m_code_buf[k.old_pos] = kNop;

    // Stubs entered from inside a pair store its XMM first.
    for (StubRef& r : stub_refs) {
        const u16 dirty = xmm_dse_dirty_at(r.pos);
        if (dirty == 0) continue;
        // (The cold side of a field access looks itself up: its stub is yet to
        // be made.)
        if (r.kind == StubRef::Field) continue;
        if (r.kind == StubRef::Align) {
            ColdAlignCheck& c = m_cold_align_checks[r.index];
            c.xmm_flush = static_cast<u16>(c.xmm_flush | (dirty & c.xmm_cache_live));
        } else {
            ColdMemStub& st = m_cold_mem_stubs[r.index];
            st.xmm_flush = static_cast<u16>(st.xmm_flush | (dirty & st.xmm_cache_live));
        }
    }
    // Faults inside a pair restore its XMM from the cache register.
    for (u32 i = 0; i < m_insn_pos_count && i < kMaxInsnArmPos; ++i) {
        const u32 a = m_insn_arm_pos[i];
        const u32 e = m_insn_arm_end[i];
        if (e <= a) continue;
        u16 mask = 0;
        for (const XmmDseKill& k : m_xmm_dse_kills) {
            if (a < k.new_pos && e - 1 > k.old_pos) {
                mask = static_cast<u16>(mask | (1u << k.xmm));
            }
        }
        // The storing instruction's own tail never faults (checked above);
        // only instructions that began with the XMM cached may restore it.
        mask = static_cast<u16>(mask & m_insn_xmm_in[i]);
        m_insn_flag_recovery[i].xmm_in_v = mask;
    }
}

void JitCompiler::push_cold_mem_stub(ColdMemStub stub) {
    u16 live = m_xmm_cache;
    if ((stub.is_vec128 || stub.is_vec256) && !stub.is_store &&
        stub.dst_arm >= kXmmCacheBase &&
        stub.dst_arm < kXmmCacheBase + kXmmCacheCount) {
        // The stub's own destination is what it is loading: never reload
        // the stale CpuState copy over it.
        live = static_cast<u16>(live & ~(1u << (stub.dst_arm - kXmmCacheBase)));
    }
    stub.xmm_cache_live = live;
    m_cold_mem_stubs.push_back(stub);
}

void JitCompiler::emit_probe_poison_vregs() {
    if (!m_cfg.probe_poison_vregs) return;
    for (u8 v = kXmmCacheBase; v < kXmmCacheBase + kXmmCacheCount; ++v) {
        emit(arm64::movi_v16b(v, 0xA5));
    }
}

} // namespace vitreo::cpu::jit
