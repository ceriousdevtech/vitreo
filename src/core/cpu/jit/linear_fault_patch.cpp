// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Site backpatching for the recoverable-fault handler (linear_fault.cpp):
// the range-variant, marker-free crossing-variant and two-word
// TSO site rewrites, and the naked preservation trampoline the handler
// redirects a faulting thread to. All of it runs in normal context, after
// the signal returns, never in the handler.
//
// vitreo_jit_patch_tso_site and the trampoline must stay in this one
// translation unit: the trampoline's `bl _vitreo_jit_patch_tso_site`
// names, by symbol, a function that no header declares and that is
// defined in this file's anonymous namespace.
//
// Split out of linear_fault.cpp as pure code motion: every line below the
// includes is verbatim from that file.

#include <type_traits>
#include <new>
#include "linear_fault.hpp"
#include "linear_fault_internal.hpp"
#include "jit_compiler.hpp"
#include "jit_helpers.hpp"
#include "translation_image.hpp"
#include "stencils.hpp"

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "core/memory/guard_page_traps.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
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

namespace {

std::atomic<u64> g_tso_backpatches{0};
std::atomic<u64> g_range_backpatches{0};
std::atomic<u64> g_field_backpatches{0};

u32 plain_access(u32 ordered, bool load) noexcept {
    const u8 t = static_cast<u8>(ordered & 31u);
    const u8 n = static_cast<u8>((ordered >> 5) & 31u);
    switch (ordered >> 30) {
        case 0: return load ? arm64::ldrb_uoff(t, n, 0)
                            : arm64::strb_uoff(t, n, 0);
        case 1: return load ? arm64::ldrh_uoff(t, n, 0)
                            : arm64::strh_uoff(t, n, 0);
        case 2: return load ? arm64::ldr_w_uoff(t, n, 0)
                            : arm64::str_w_uoff(t, n, 0);
        default: return load ? arm64::ldr_x_uoff(t, n, 0)
                             : arm64::str_x_uoff(t, n, 0);
    }
}

extern "C" void vitreo_jit_patch_tso_site(u32* site, uintptr_t /*unused*/,
                                          uintptr_t* resume) noexcept {
    constexpr u32 kDmbIsh = 0xD5033BBFu;
    // Code in a shared translation image is never written (a signed page
    // cannot change): this one execution continues at the variant instead
    // of the site being rewritten to branch there.
    const bool image = timage::code_in_any_image(site);
    const u32 head_word =
        std::atomic_ref<u32>{site[0]}.load(std::memory_order_acquire);
    // The STADDL of a vector store, on memory without atomics -> DMB ISH.
    if (head_word == arm64::staddl_zero_x(static_cast<u8>((head_word >> 5) & 31u))) {
        if (image) {
            __asm__ volatile("dmb ish" ::: "memory");
            *resume = reinterpret_cast<uintptr_t>(site + 1);
            return;
        }
        u32 expected = head_word;
        pthread_jit_write_protect_np(0);
        std::atomic_ref<u32>{site[0]}.compare_exchange_strong(expected, kDmbIsh,
                                                              std::memory_order_acq_rel);
        sys_icache_invalidate(site, 4);
        pthread_jit_write_protect_np(1);
        return;
    }
    // Field site: its head -> B to its cold side, whatever stopped the access.
    if (uintptr_t cold = 0; field_head(reinterpret_cast<uintptr_t>(site), cold)) {
        if (image) {
            *resume = cold;
            return;
        }
        std::atomic_ref<u32> word{site[0]};
        // (head_word: the word field_head has just accepted, or a rival's B.)
        u32 expected = head_word;
        pthread_jit_write_protect_np(0);
        const bool completed = word.compare_exchange_strong(
            expected,
            arm64::b_imm(static_cast<i32>(static_cast<i64>(cold) - reinterpret_cast<i64>(site))),
            std::memory_order_acq_rel);
        sys_icache_invalidate(site, 4);
        pthread_jit_write_protect_np(1);
        if (completed) g_field_backpatches.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Range-by-fault site: its unmasked LSR -> B to the range variant. One
    // aligned word, as for the crossing variant below.
    if (uintptr_t variant = 0;
        range_variant_site(reinterpret_cast<uintptr_t>(site), variant)) {
        if (image) {
            *resume = variant;
            return;
        }
        std::atomic_ref<u32> word{site[0]};
        u32 expected = word.load(std::memory_order_acquire);
        const i64 displacement =
            static_cast<i64>(variant) - reinterpret_cast<i64>(site);
        pthread_jit_write_protect_np(0);
        const bool completed = word.compare_exchange_strong(
            expected, arm64::b_imm(static_cast<i32>(displacement)),
            std::memory_order_acq_rel);
        sys_icache_invalidate(site, 4);
        pthread_jit_write_protect_np(1);
        if (completed) {
            g_range_backpatches.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    // Marker-free site: one word, ordered access -> B to its crossing variant.
    // A single aligned word store, so a concurrent executor sees either the
    // ordered access (and takes this same fault) or the branch.
    if (uintptr_t variant = 0; crossing_variant_site(
            reinterpret_cast<uintptr_t>(site), variant)) {
        if (image) {
            *resume = variant;
            return;
        }
        std::atomic_ref<u32> word{site[0]};
        u32 expected = word.load(std::memory_order_acquire);
        const i64 displacement =
            static_cast<i64>(variant) - reinterpret_cast<i64>(site);
        pthread_jit_write_protect_np(0);
        const bool completed = word.compare_exchange_strong(
            expected, arm64::b_imm(static_cast<i32>(displacement)),
            std::memory_order_acq_rel);
        sys_icache_invalidate(site, 4);
        pthread_jit_write_protect_np(1);
        if (completed) {
            g_tso_backpatches.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    std::atomic_ref<u32> first{site[0]};
    std::atomic_ref<u32> second{site[1]};
    const u32 a = first.load(std::memory_order_acquire);
    const u32 b = second.load(std::memory_order_acquire);
    const u32 family_a = a & 0x3FFFFC00u;
    const u32 family_b = b & 0x3FFFFC00u;
    // Accept the half-patched neighbour too (marker already -> DMB): the
    // faulting thread may be the SECOND one through the window, and finishing
    // the patch here beats re-faulting until the first thread completes. Both
    // CASes below are idempotent against a concurrent patcher.
    const bool load = (b == kTsoPatchMarker || b == kDmbIsh) &&
        (family_a == 0x38BFC000u || family_a == 0x08DFFC00u);
    const bool store = (a == kTsoPatchMarker || a == kDmbIsh) &&
        family_b == 0x089FFC00u;
    if (!load && !store) return;  // another thread already completed it
    if (image) {
        // Image builds refuse kTsoPatchMarker words (compile_for_image), so
        // a two-word site in image code is a builder bug: it could only
        // re-fault here forever.
        std::fprintf(stderr, "[timage] FATAL: two-word TSO site in image code at %p\n",
                     static_cast<void*>(site));
        std::abort();
    }

    pthread_jit_write_protect_np(0);
    bool completed = false;
    if (load) {
        u32 expected = kTsoPatchMarker;
        second.compare_exchange_strong(expected, kDmbIsh,
                                       std::memory_order_acq_rel);
        sys_icache_invalidate(&site[1], 4);
        expected = a;
        completed = first.compare_exchange_strong(
            expected, plain_access(a, true), std::memory_order_acq_rel);
        sys_icache_invalidate(&site[0], 4);
    } else {
        u32 expected = kTsoPatchMarker;
        first.compare_exchange_strong(expected, kDmbIsh,
                                      std::memory_order_acq_rel);
        sys_icache_invalidate(&site[0], 4);
        expected = b;
        completed = second.compare_exchange_strong(
            expected, plain_access(b, false), std::memory_order_acq_rel);
        sys_icache_invalidate(&site[1], 4);
    }
    pthread_jit_write_protect_np(1);
    if (completed) {
        g_tso_backpatches.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace

static_assert(JIT_CTX_OFF_WINDOW_BASE == 360);  // a literal in the trampoline
extern "C" __attribute__((naked)) void vitreo_jit_tso_patch_trampoline() {
    __asm__ volatile(
        "sub sp, sp, #672\n"
        "stp x0, x1, [sp, #0]\n"   "stp x2, x3, [sp, #16]\n"
        "stp x4, x5, [sp, #32]\n"  "stp x6, x7, [sp, #48]\n"
        "stp x8, x9, [sp, #64]\n"  "stp x10, x11, [sp, #80]\n"
        "stp x12, x13, [sp, #96]\n" "stp x14, x15, [sp, #112]\n"
        "stp x16, x17, [sp, #128]\n" "str x18, [sp, #144]\n"
        "mrs x9, nzcv\n" "str x9, [sp, #152]\n"
        "stp q0, q1, [sp, #160]\n" "stp q2, q3, [sp, #192]\n"
        "stp q4, q5, [sp, #224]\n" "stp q6, q7, [sp, #256]\n"
        "stp q8, q9, [sp, #288]\n" "stp q10, q11, [sp, #320]\n"
        "stp q12, q13, [sp, #352]\n" "stp q14, q15, [sp, #384]\n"
        "stp q16, q17, [sp, #416]\n" "stp q18, q19, [sp, #448]\n"
        "stp q20, q21, [sp, #480]\n" "stp q22, q23, [sp, #512]\n"
        "stp q24, q25, [sp, #544]\n" "stp q26, q27, [sp, #576]\n"
        "stp q28, q29, [sp, #608]\n" "stp q30, q31, [sp, #640]\n"
        "ldr x0, [sp, #672]\n"
        "ldr x1, [sp, #680]\n"
        "add x2, sp, #672\n"
        "bl _vitreo_jit_patch_tso_site\n"
        // A stack window revoked meanwhile (core/memory/stack_window.hpp): the
        // base about to be restored takes the poison its owner's copy has. A
        // revocation from this load on waits for this thread to leave.
        "ldr x9, [x20, #360]\n" "and x9, x9, #0x4000000000000\n"
        "ldr x10, [sp, #112]\n" "orr x10, x10, x9\n" "str x10, [sp, #112]\n"
        "ldp q0, q1, [sp, #160]\n" "ldp q2, q3, [sp, #192]\n"
        "ldp q4, q5, [sp, #224]\n" "ldp q6, q7, [sp, #256]\n"
        "ldp q8, q9, [sp, #288]\n" "ldp q10, q11, [sp, #320]\n"
        "ldp q12, q13, [sp, #352]\n" "ldp q14, q15, [sp, #384]\n"
        "ldp q16, q17, [sp, #416]\n" "ldp q18, q19, [sp, #448]\n"
        "ldp q20, q21, [sp, #480]\n" "ldp q22, q23, [sp, #512]\n"
        "ldp q24, q25, [sp, #544]\n" "ldp q26, q27, [sp, #576]\n"
        "ldp q28, q29, [sp, #608]\n" "ldp q30, q31, [sp, #640]\n"
        "ldp x0, x1, [sp, #0]\n" "ldp x2, x3, [sp, #16]\n"
        "ldp x4, x5, [sp, #32]\n" "ldp x6, x7, [sp, #48]\n"
        "ldp x10, x11, [sp, #80]\n" "ldp x12, x13, [sp, #96]\n"
        "ldp x14, x15, [sp, #112]\n" "ldp x16, x17, [sp, #128]\n"
        "ldr x18, [sp, #144]\n" "ldr x9, [sp, #152]\n"
        "msr nzcv, x9\n" "ldp x8, x9, [sp, #64]\n"
        "add sp, sp, #672\n"
        "ldr x30, [sp], #16\n"
        "ret\n"
        ".globl _vitreo_jit_tso_patch_trampoline_end\n"
        "_vitreo_jit_tso_patch_trampoline_end:\n");
}

u64 tso_backpatch_count() noexcept {
    return g_tso_backpatches.load(std::memory_order_relaxed);
}

u64 range_backpatch_count() noexcept {
    return g_range_backpatches.load(std::memory_order_relaxed);
}

u64 field_backpatch_count() noexcept {
    return g_field_backpatches.load(std::memory_order_relaxed);
}

} // namespace vitreo::cpu::jit
