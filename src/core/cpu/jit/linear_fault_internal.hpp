#pragma once

// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Private to the linear_fault*.cpp translation units (not installed, not
// a SOURCES entry). linear_fault.cpp was one file whose tables and
// instruction-word site recognizers were file-local. When it was split by
// cohesion -- the signal handler and its installation (linear_fault.cpp),
// site backpatching and its trampoline (linear_fault_patch.cpp), the
// registries (linear_fault_registry.cpp) and the precise-RIP map
// (linear_fault_rip_map.cpp) -- the names below gained callers in more
// than one part.
//
// The tables are only declared here. The handler reads what the registry
// and the installer write, so each must stay one object process-wide: it
// is defined once, in the file named beside it, instead of being copied
// into an anonymous namespace per file. Their types are in the named
// namespace for the same reason; a type from an anonymous namespace would
// give every translation unit its own object.
//
// The site recognizers are stateless and shared by the handler and the
// patcher. They stay in an anonymous namespace, as in the original file,
// so each of those translation units keeps its own inlinable copy;
// `inline` keeps a unit that does not call one of them free of
// -Wunused-function.

#include <type_traits>
#include <new>
#include "linear_fault.hpp"
#include "jit_compiler.hpp"
#include "jit_helpers.hpp"
#include "stencils.hpp"

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "core/memory/guard_page_traps.hpp"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <pthread.h>
#include <sys/mman.h>
#include <libkern/OSCacheControl.h>
#include <unistd.h>
#include <mach/mach_vm.h>
#include <mach/mach.h>
#include <mach/vm_param.h>

namespace vitreo::cpu::jit {

// Registered reservation windows. Written under a mutex; read lock-free in the
// signal handler (async-signal-safe: plain loads of trivially-copyable slots).
struct Window { std::atomic<u8*> base{nullptr}; std::atomic<usize> size{0}; };
constexpr int kMaxWindows = 8;
// Defined in linear_fault_registry.cpp.
extern Window g_windows[kMaxWindows];
// The registered JIT view, [low, high) in guest = host addresses; 0, 0: none.
// Two views would lie at the same addresses, so there is one at most.
extern std::atomic<u64> g_view_low;
extern std::atomic<u64> g_view_high;
/// Its second part, for an executable that cannot be moved.
extern std::atomic<u64> g_view_image_low;
extern std::atomic<u64> g_view_image_high;
/// Host address of guest address 0 in the view of a 32-bit guest, 0: none.
extern std::atomic<u64> g_view32_base;

// Defined in linear_fault.cpp.
extern std::atomic<void*> g_trampoline;
extern std::atomic<bool> g_installed;

// Defined in linear_fault_registry.cpp.
extern std::atomic<uintptr_t> g_shared_helper_lo;
extern std::atomic<uintptr_t> g_shared_helper_hi;

// Exact executable JIT arena ownership. Registration publishes a fresh,
// immutable snapshot; the signal handler performs only a lock-free pointer
// load and plain reads. Old snapshots are never rewritten because a handler
// may still hold one. Arena reclamation publishes a snapshot without the old
// range before unmapping it; old snapshots remain valid static storage.
struct JitCodeRange { uintptr_t lo; uintptr_t hi; };
constexpr usize kMaxJitCodeRanges = 64;
struct JitCodeRangeSnapshot {
    usize count{0};
    JitCodeRange ranges[kMaxJitCodeRanges]{};
};
// Defined in linear_fault_registry.cpp.
extern std::atomic<const JitCodeRangeSnapshot*> g_jit_ranges;

// The preservation trampoline the handler redirects a faulting site to.
// Defined in linear_fault_patch.cpp.
extern "C" void vitreo_jit_tso_patch_trampoline();
// Where a refused direct access goes, X30 = its site.
// Defined in linear_fault_direct.cpp.
extern "C" void vitreo_jit_direct_fault();

/// Leave the block of @p pc at its guest instruction, whose access has done
/// nothing: recover CpuState from the registers in @p uc and point @p uc at
/// the block's exit. Whatever CpuState::pending_raise holds is raised there.
/// False: the stack pointer is none that translated code has.
[[nodiscard]] bool leave_block_at(ucontext_t* uc, uintptr_t pc) noexcept;

namespace {

[[nodiscard]] inline i64 sign_extend(u32 value, unsigned bits) noexcept {
    const u32 shift = 32u - bits;
    return static_cast<i64>(static_cast<i32>(value << shift) >> shift);
}

// A lazy cold slot (linear_fault.hpp, ColdLazyRecord) at @p t. Pending: its
// `BL lazy_entry`, whose stub (and variants) do not exist yet. Materialized:
// its `B stub`, @p stub then the entry an eager check-byte branch would
// target. No eager entry begins with a B or a BL, so neither shape is
// mistaken for one.
enum class LazySlot { None, Pending, Materialized };
inline LazySlot lazy_slot(uintptr_t t, uintptr_t& stub) noexcept {
    if (!jit_code_range_contains(t) ||
        !jit_code_range_contains(t + 4u * ColdLazyRecord::kWords)) {
        return LazySlot::None;
    }
    u32 w = 0;
    __builtin_memcpy(&w, reinterpret_cast<const void*>(t), 4);
    if ((w & 0xFC000000u) == 0x14000000u) {
        stub = t + static_cast<uintptr_t>(sign_extend(w & 0x3FFFFFFu, 26) * 4);
        return jit_code_range_contains(stub) ? LazySlot::Materialized
                                             : LazySlot::None;
    }
    if ((w & 0xFC000000u) != 0x94000000u) return LazySlot::None;
    const uintptr_t entry =
        t + static_cast<uintptr_t>(sign_extend(w & 0x3FFFFFFu, 26) * 4);
    if (!jit_code_range_contains(entry) || !jit_code_range_contains(entry + 4)) {
        return LazySlot::None;
    }
    u32 ldr = 0, br = 0;
    __builtin_memcpy(&ldr, reinterpret_cast<const void*>(entry), 4);
    __builtin_memcpy(&br, reinterpret_cast<const void*>(entry + 4), 4);
    return ldr == arm64::ldr_x_uoff(16, 20, JIT_CTX_OFF_COLD_LAZY_ENTRY >> 3) &&
                   br == 0xD61F0200u
               ? LazySlot::Pending
               : LazySlot::None;
}

// Is the lazy slot at @p t (pending or materialized) the one of the
// crossing-by-fault access at @p site? Its record returns to site + 4.
inline bool lazy_slot_crossing_of(uintptr_t t, uintptr_t site) noexcept {
    uintptr_t stub = 0;
    if (lazy_slot(t, stub) == LazySlot::None) return false;
    u32 w0 = 0, w2 = 0;
    __builtin_memcpy(&w0, reinterpret_cast<const void*>(t + 4), 4);
    __builtin_memcpy(&w2, reinterpret_cast<const void*>(t + 12), 4);
    return (w2 & ColdLazyRecord::kCrossingVariant) != 0 &&
           t + static_cast<uintptr_t>(ColdLazyRecord::lo(w0) * 4) == site + 4;
}

// Is the lazy slot at @p t the one of the range-by-fault site at @p site?
// Its record's check-byte branch is site + 8.
inline bool lazy_slot_range_of(uintptr_t t, uintptr_t site) noexcept {
    uintptr_t stub = 0;
    if (lazy_slot(t, stub) == LazySlot::None) return false;
    u32 w0 = 0, w1 = 0, w2 = 0;
    __builtin_memcpy(&w0, reinterpret_cast<const void*>(t + 4), 4);
    __builtin_memcpy(&w1, reinterpret_cast<const void*>(t + 8), 4);
    __builtin_memcpy(&w2, reinterpret_cast<const void*>(t + 12), 4);
    if ((w2 & ColdLazyRecord::kRangeVariant) == 0 ||
        !ColdLazyRecord::has_mixed(w1)) {
        return false;
    }
    const uintptr_t ret = t + static_cast<uintptr_t>(ColdLazyRecord::lo(w0) * 4);
    return ret + static_cast<uintptr_t>(ColdLazyRecord::lo(w1) * 4) == site + 8;
}

// Is @p variant the start of a crossing variant whose final B returns to
// @p site + 4 (linear_fault.hpp, kTsoCrossingVariantWords)?
inline bool crossing_variant_returns_to(uintptr_t variant, uintptr_t site) noexcept {
    const uintptr_t last = variant + 4u * (tso_crossing_variant_words() - 1u);
    if (!jit_code_range_contains(variant) || !jit_code_range_contains(last)) {
        return false;
    }
    u32 b = 0;
    __builtin_memcpy(&b, reinterpret_cast<const void*>(last), sizeof(b));
    if ((b & 0xFC000000u) != 0x14000000u) return false;
    return last + static_cast<uintptr_t>(sign_extend(b & 0x3FFFFFFu, 26) * 4) ==
           site + 4;
}

// The marker-free ordered site of linear_fault.hpp: @p pc holds an
// LDAPR/LDAR/STLR whose address register was formed by the ADD before it from
// the linear base, behind a check-byte branch on X3 whose target is preceded
// by this site's crossing variant. Returns the variant.
inline bool crossing_variant_site(uintptr_t pc, uintptr_t& variant) noexcept {
    if (pc < 8 || !jit_code_range_contains(pc - 8)) return false;
    u32 insn = 0, add = 0, branch = 0;
    __builtin_memcpy(&insn, reinterpret_cast<const void*>(pc), 4);
    __builtin_memcpy(&add, reinterpret_cast<const void*>(pc - 4), 4);
    __builtin_memcpy(&branch, reinterpret_cast<const void*>(pc - 8), 4);
    const u32 family = insn & 0x3FFFFC00u;
    if (family != 0x38BFC000u && family != 0x08DFFC00u &&
        family != 0x089FFC00u) {
        return false;
    }
    // ADD Xa, X14, Xm (shifted register, LSL #0), Xa the access's base.
    const u32 base = (insn >> 5) & 31u;
    if ((add & 0xFFE0FFFFu) != (0x8B000000u | (14u << 5) | base)) return false;
    i64 displacement = 0;
    if ((branch & 31u) != 3u) return false;
    if ((branch & 0x7F000000u) == 0x37000000u) {         // TBNZ
        displacement = sign_extend((branch >> 5) & 0x3FFFu, 14) * 4;
    } else if ((branch & 0x7F000000u) == 0x35000000u) {  // CBNZ
        displacement = sign_extend((branch >> 5) & 0x7FFFFu, 19) * 4;
    } else {
        return false;
    }
    uintptr_t target = pc - 8 + static_cast<uintptr_t>(displacement);
    // A lazy site: before its stub exists the slot itself is the variant
    // (taking it materializes the stub and re-points the site); after, the
    // slot's B names the entry the variant precedes.
    uintptr_t stub = 0;
    switch (lazy_slot(target, stub)) {
        case LazySlot::Pending:
            if (!lazy_slot_crossing_of(target, pc)) return false;
            variant = target;
            return true;
        case LazySlot::Materialized:
            // A stub in another chunk is entered through the slot only: the
            // slot is what that chunk's retirement restores.
            if (!JitCodeArena::same_chunk(reinterpret_cast<const void*>(stub),
                                          reinterpret_cast<const void*>(target))) {
                if (!lazy_slot_crossing_of(target, pc)) return false;
                variant = target;
                return true;
            }
            target = stub;
            break;
        case LazySlot::None: break;
    }
    const uintptr_t candidate = target - 4u * tso_crossing_variant_words();
    if (!crossing_variant_returns_to(candidate, pc)) return false;
    variant = candidate;
    return true;
}

// The site after its patch: `B variant`, with that variant returning here,
// or `B slot` to its lazy slot.
inline bool patched_crossing_variant_site(uintptr_t pc) noexcept {
    u32 b = 0;
    __builtin_memcpy(&b, reinterpret_cast<const void*>(pc), sizeof(b));
    if ((b & 0xFC000000u) != 0x14000000u) return false;
    const uintptr_t variant =
        pc + static_cast<uintptr_t>(sign_extend(b & 0x3FFFFFFu, 26) * 4);
    return crossing_variant_returns_to(variant, pc) ||
           lazy_slot_crossing_of(variant, pc);
}

// The range-by-fault site of linear_fault.hpp at @p site:
// [LSR X3, Xn, #14][LDRB W3, [X15, X3]][TBNZ W3 | CBNZ X3 -> T]. Its range
// variant sits immediately before the site's crossing variant -- present when
// the word before T is that variant's final `B site + 20`, the ordered access
// being at site + 16 -- or else immediately before T, and ends in
// `B site + 8`, the check-byte branch. Returns the variant.
inline bool range_variant_site(uintptr_t site, uintptr_t& variant) noexcept {
    if (!jit_code_range_contains(site) || !jit_code_range_contains(site + 8)) {
        return false;
    }
    u32 lsr = 0, ldrb = 0, branch = 0;
    __builtin_memcpy(&lsr, reinterpret_cast<const void*>(site), 4);
    __builtin_memcpy(&ldrb, reinterpret_cast<const void*>(site + 4), 4);
    __builtin_memcpy(&branch, reinterpret_cast<const void*>(site + 8), 4);
    constexpr u32 kRnMask = ~(u32{0x1F} << 5);
    if ((lsr & kRnMask) != (arm64::lsr_x_imm(3, 0, 14) & kRnMask)) return false;
    if (ldrb != arm64::ldrb_reg(3, 15, 3)) return false;
    if ((branch & 31u) != 3u) return false;
    i64 displacement = 0;
    if ((branch & 0x7F000000u) == 0x37000000u) {         // TBNZ
        displacement = sign_extend((branch >> 5) & 0x3FFFu, 14) * 4;
    } else if ((branch & 0x7F000000u) == 0x35000000u) {  // CBNZ
        displacement = sign_extend((branch >> 5) & 0x7FFFFu, 19) * 4;
    } else {
        return false;
    }
    uintptr_t target = site + 8 + static_cast<uintptr_t>(displacement);
    uintptr_t stub = 0;
    switch (lazy_slot(target, stub)) {
        case LazySlot::Pending:
            if (!lazy_slot_range_of(target, site)) return false;
            variant = target;
            return true;
        case LazySlot::Materialized:
            // A stub in another chunk is entered through the slot only: the
            // slot is what that chunk's retirement restores.
            if (!JitCodeArena::same_chunk(reinterpret_cast<const void*>(stub),
                                          reinterpret_cast<const void*>(target))) {
                if (!lazy_slot_range_of(target, site)) return false;
                variant = target;
                return true;
            }
            target = stub;
            break;
        case LazySlot::None: break;
    }
    uintptr_t candidate = target - 4u * kRangeVariantWords;
    if (crossing_variant_returns_to(target - 4u * tso_crossing_variant_words(),
                                    site + 16)) {
        candidate -= 4u * tso_crossing_variant_words();
    }
    const uintptr_t last = candidate + 4u * (kRangeVariantWords - 1u);
    if (!jit_code_range_contains(candidate) || !jit_code_range_contains(last)) {
        return false;
    }
    u32 b = 0;
    __builtin_memcpy(&b, reinterpret_cast<const void*>(last), sizeof(b));
    if ((b & 0xFC000000u) != 0x14000000u ||
        last + static_cast<uintptr_t>(sign_extend(b & 0x3FFFFFFu, 26) * 4) !=
            site + 8) {
        return false;
    }
    variant = candidate;
    return true;
}

// The range-by-fault site after its patch: `B variant` in place of the LSR.
inline bool patched_range_variant_site(uintptr_t site) noexcept {
    if (!jit_code_range_contains(site)) return false;
    u32 b = 0, ldrb = 0;
    __builtin_memcpy(&b, reinterpret_cast<const void*>(site), 4);
    __builtin_memcpy(&ldrb, reinterpret_cast<const void*>(site + 4), 4);
    if ((b & 0xFC000000u) != 0x14000000u || ldrb != arm64::ldrb_reg(3, 15, 3)) {
        return false;
    }
    const uintptr_t variant =
        site + static_cast<uintptr_t>(sign_extend(b & 0x3FFFFFFu, 26) * 4);
    if (lazy_slot_range_of(variant, site)) return true;
    const uintptr_t last = variant + 4u * (kRangeVariantWords - 1u);
    if (!jit_code_range_contains(variant) || !jit_code_range_contains(last)) {
        return false;
    }
    u32 back = 0;
    __builtin_memcpy(&back, reinterpret_cast<const void*>(last), 4);
    return (back & 0xFC000000u) == 0x14000000u &&
           last + static_cast<uintptr_t>(sign_extend(back & 0x3FFFFFFu, 26) * 4) ==
               site + 8;
}

// True when a JIT view is registered: direct accesses may be running.
inline bool jit_view_registered() noexcept {
    return g_view_high.load(std::memory_order_acquire) != 0;
}

// Host address of guest address 0 in a registered 32-bit guest's view, or 0.
inline u64 jit_view32_base() noexcept {
    return g_view32_base.load(std::memory_order_acquire);
}

// True when a direct access of a 32-bit guest can have formed @p addr: it lies
// in the view of base @p base or in a guard beside it.
inline bool jit_view32_reaches(u64 base, u64 addr) noexcept {
    return base != 0 && addr >= base - kLinear32JitViewGuard &&
           addr < base + (u64{1} << 32) + kLinear32JitViewGuard;
}

// True when @p addr lies in the registered JIT view.
inline bool jit_view_contains(u64 addr) noexcept {
    return (addr >= g_view_low.load(std::memory_order_acquire) &&
            addr < g_view_high.load(std::memory_order_acquire)) ||
           (addr >= g_view_image_low.load(std::memory_order_acquire) &&
            addr < g_view_image_high.load(std::memory_order_acquire));
}

// A field site (jit_memory_emit_field.cpp):
//
//     LDRB | LDRH W8, [X15, X3]        ; the head
//     (AND W8, W8, #kFieldReadMask)
//     CBNZ X8 | TBNZ W8, #MixedRead -> C
//     LDAPUR | STLUR Rt, [X17, #disp]
//
// with C the whole access again in the ordinary form. X8 is loaded from the
// check map this way by field sites only. The fault handler sends an access the
// site cannot do to C by rewriting the HEAD to `B C`: one word, and a thread
// past it still faults where it did, or does its access.

inline constexpr u32 kFieldMaskWord = arm64::and_w_imm(8, 8, kFieldReadMask);

// The branch at @p at, and C.
inline bool field_branch(uintptr_t at, uintptr_t& cold) noexcept {
    if (!jit_code_range_contains(at)) return false;
    u32 w = 0;
    __builtin_memcpy(&w, reinterpret_cast<const void*>(at), 4);
    if ((w & 0xFF00001Fu) == 0xB5000008u) {          // CBNZ X8
        cold = at + static_cast<uintptr_t>(sign_extend((w >> 5) & 0x7FFFFu, 19) * 4);
    } else if ((w & 0xFFF8001Fu) == 0x37180008u) {   // TBNZ W8, #3
        cold = at + static_cast<uintptr_t>(sign_extend((w >> 5) & 0x3FFFu, 14) * 4);
    } else {
        return false;
    }
    return jit_code_range_contains(cold);
}

// @p head is a field site's head, not rewritten yet.
inline bool field_head(uintptr_t head, uintptr_t& cold) noexcept {
    if (!jit_code_range_contains(head)) return false;
    u32 w = 0;
    __builtin_memcpy(&w, reinterpret_cast<const void*>(head), 4);
    if (w != arm64::ldrb_reg(8, 15, 3) && w != arm64::ldrh_reg(8, 15, 3)) return false;
    __builtin_memcpy(&w, reinterpret_cast<const void*>(head + 4), 4);
    return field_branch(w == kFieldMaskWord ? head + 8 : head + 4, cold);
}

// @p pc holds a field site's access: its head, rewritten or not, and C.
inline bool field_site(uintptr_t pc, uintptr_t& head, uintptr_t& cold) noexcept {
    const auto word_at = [](uintptr_t at) {
        u32 w = 0;
        if (jit_code_range_contains(at)) __builtin_memcpy(&w, reinterpret_cast<const void*>(at), 4);
        return w;
    };
    const u32 access = word_at(pc);
    if ((access & 0x3F200C00u) != 0x19000000u || ((access >> 5) & 31u) != 17u) return false;
    const uintptr_t at = pc - 4;
    if (!field_branch(at, cold)) return false;
    head = word_at(at - 4) == kFieldMaskWord ? at - 8 : at - 4;
    if (uintptr_t same = 0; field_head(head, same)) return true;
    const u32 w = word_at(head);
    return (w & 0xFC000000u) == 0x14000000u &&
           head + static_cast<uintptr_t>(sign_extend(w & 0x3FFFFFFu, 26) * 4) == cold;
}

inline bool ordered_tso_site(uintptr_t pc, uintptr_t& site) noexcept {
    u32 insn = 0;
    __builtin_memcpy(&insn, reinterpret_cast<const void*>(pc), sizeof(insn));
    const u32 family = insn & 0x3FFFFC00u;
    const bool load = family == 0x38BFC000u || family == 0x08DFFC00u;
    const bool store = family == 0x089FFC00u;
    // The marker-free form first: what follows its load is the next guest
    // instruction's code, which may itself begin with a DMB, and must not be
    // mistaken for a two-word site's fence.
    if (uintptr_t variant = 0; crossing_variant_site(pc, variant)) {
        site = pc;
        return true;
    }
    // The neighbour word identifies the two-word site in both of its fault-
    // reachable states. vitreo_jit_patch_tso_site rewrites the pair in two
    // separate CASes (marker -> DMB first, then the ordered access -> plain),
    // and only the fully patched pair stops faulting -- so a SECOND thread
    // executing the same hot site inside that window takes its alignment
    // SIGBUS against [DMB, STLR]. Accepting only the marker sent exactly those
    // faults down the guest-ACCESS_VIOLATION path: measured on the GPU and
    // network-service processes crash-looping with 0xc0000005 at stable hot
    // sites (every faulting address straddled a 16-byte granule), which is
    // what the recorded 73s-vs-41s launcher startup regression actually was. A
    // mid-patch redirect is harmless: the trampoline's patch call finds
    // nothing left to CAS and the retry either re-faults (patcher still in
    // its window) or executes the completed pair.
    constexpr u32 kDmbIsh = 0xD5033BBFu;
    const auto is_site_word = [](u32 w) {
        return w == kTsoPatchMarker || w == kDmbIsh;
    };
    if (load && jit_code_range_contains(pc + 4)) {
        u32 marker = 0;
        __builtin_memcpy(&marker, reinterpret_cast<const void*>(pc + 4), 4);
        if (is_site_word(marker)) { site = pc; return true; }
    }
    if (store && pc >= 4 && jit_code_range_contains(pc - 4)) {
        u32 marker = 0;
        __builtin_memcpy(&marker, reinterpret_cast<const void*>(pc - 4), 4);
        if (is_site_word(marker)) { site = pc - 4; return true; }
    }
    return false;
}

} // namespace

} // namespace vitreo::cpu::jit
