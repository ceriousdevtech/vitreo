// SPDX-License-Identifier: LGPL-2.1-only

/// @file jit_helpers_lock_cmpxchg.cpp
/// @brief JIT helpers for LOCK CMPXCHG r/m32 and r/m64, CMPXCHG8B and
/// CMPXCHG16B.
///
/// The r/m8 and r/m16 compare-exchange forms are in
/// jit_helpers_lock_narrow.cpp.
///
/// Split out of jit_helpers_lock.cpp.

#include "jit_helpers.hpp"
#include "jit_helpers_lock_internal.hpp"
#include "jit_helpers_internal.hpp"
#include "../lock_prefix.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace vitreo::cpu::jit {

// Optional bounded diagnostics preserve the native JIT path, unlike PC
// single-stepping. Configure a guest-PC half-open range as "start:end".
static void trace_cmpxchg32(const CpuState& cpu, u64 address, u32 expected,
                            u32 desired, u32 observed, bool exchanged) {
    static const auto range = [] {
        std::pair<u64, u64> result{};
        if (const char* text =
                switches::core_jit::cmpxchg32_trace_range.c_str()) {
            char* end = nullptr;
            result.first = std::strtoull(text, &end, 0);
            if (end && *end == ':') result.second = std::strtoull(end + 1, nullptr, 0);
        }
        return result;
    }();
    if (cpu.rip < range.first || cpu.rip >= range.second) return;
    static std::atomic<unsigned> count{0};
    if (count.fetch_add(1, std::memory_order_relaxed) >= 20000) return;
    std::fprintf(stderr,
        "[cmpxchg32] cpu=%p pc=0x%llx addr=0x%llx expected=%08x desired=%08x observed=%08x exchanged=%d\n",
        static_cast<const void*>(&cpu), static_cast<unsigned long long>(cpu.rip),
        static_cast<unsigned long long>(address), expected, desired, observed,
        exchanged ? 1 : 0);
}

extern "C" void jit_lock_cmpxchg32(CpuState* cpu, GuestMemory* mem,
                                     u64 addr, u32 reg_val) {
    // A locked RMW is a store. The host-pointer fast path below writes
    // straight through the mapping and never reaches GuestMemory, so
    // nothing else marks the page. Record it up front and
    // unconditionally: a consumer that misses an interlocked store
    // (a managed GC reading GetWriteWatch) treats the page as clean and
    // can free an object that is still live, whereas an extra dirty
    // page only costs it a rescan. Over-report, never under-report.
    write_watch::record_store(static_cast<GuestAddr>(addr), 4);
    Byte* host = mem->host_ptr_store(addr, sizeof(u32));
    LockPrefixGuard guard(host, sizeof(u32));
    if (host == nullptr ||
        reinterpret_cast<uintptr_t>(host) % alignof(u32) != 0) {
        // No writable host pointer, or a split lock: the destination check
        // first, so a fault is the WRITE access violation Windows reports
        // with EAX, the flags and memory untouched.
        if (host == nullptr && jit_cmpxchg_dest_faults(cpu, mem, addr, 4)) {
            return;
        }
        auto result = mem->read_u32(addr);
        if (!result.is_ok()) {
            jit_lock_raise_av(cpu, mem, addr, 4, true);
            return;
        }
        const u32 rm_val = result.value();
        const u32 eax =
            static_cast<u32>(cpu->gpr.get64(static_cast<u8>(RegIndex::RAX)));
        if (eax == rm_val) {
            if (mem->write_u32(addr, reg_val).is_err()) {
                jit_lock_raise_av(cpu, mem, addr, 4, true);
                return;
            }
        } else {
            cpu->gpr.set32(static_cast<u8>(RegIndex::RAX), rm_val);
        }
        cpu->materialize_lazy_flags();
        cpu->flags.update_flags_sub(eax, rm_val, eax - rm_val);
        cpu->set_flag_op(CpuState::FlagOp::None);
        return;
    }
    const u32 eax =
        static_cast<u32>(cpu->gpr.get64(static_cast<u8>(RegIndex::RAX)));
    u32 rm_val = eax;
    std::atomic_ref<u32> value(*reinterpret_cast<u32*>(host));
    const bool exchanged = value.compare_exchange_strong(
        rm_val, reg_val, std::memory_order_seq_cst,
        std::memory_order_seq_cst);
    trace_cmpxchg32(*cpu, addr, eax, reg_val, rm_val, exchanged);
    // Same as the unaligned path above: every status flag is rewritten below,
    // and the lazy op is materialized first so no exit path can leave it
    // pending. Flags are `accumulator - DEST`, measured on real hardware:
    // tools/oracle_probe/cmpxchg_flag_probe.c and its recorded output. The
    // earlier `DEST - accumulator` here cited an oracle that was never run.
    cpu->materialize_lazy_flags();
    u32 cmp_result = eax - rm_val;
    cpu->flags.update_flags_sub(eax, rm_val, cmp_result);
    if (!exchanged) {
        cpu->gpr.set32(static_cast<u8>(RegIndex::RAX), rm_val);
    }
    cpu->set_flag_op(CpuState::FlagOp::None);
}

extern "C" void jit_lock_cmpxchg16b(CpuState* cpu, GuestMemory* mem, u64 addr) {
    // A locked RMW is a store. The host-pointer fast path below writes
    // straight through the mapping and never reaches GuestMemory, so
    // nothing else marks the page. Record it up front and
    // unconditionally: a consumer that misses an interlocked store
    // (a managed GC reading GetWriteWatch) treats the page as clean and
    // can free an object that is still live, whereas an extra dirty
    // page only costs it a rescan. Over-report, never under-report.
    write_watch::record_store(static_cast<GuestAddr>(addr), 16);
    // Intel SDM Vol. 2 CMPXCHG16B + LOCK: 16-byte-aligned m128; compare
    // RDX:RAX; equal → ZF=1 store RCX:RBX atomically; else ZF=0 load m128
    // into RDX:RAX. Unaligned is #GP (STATUS_ACCESS_VIOLATION), same as
    // unlocked jit_cmpxchg16b. No host pointer → pending_raise, never a
    // non-atomic store.
    if ((addr & 0xFu) != 0) {
        // #GP(0): [0] = 0, [1] = all-ones (cmpxchg16b_align_probe.expected).
        jit_raise_cmpxchg16b_misaligned(cpu);
        return;
    }

    Byte* host = mem->host_ptr_store(addr, 16);
    LockPrefixGuard guard(host, 16);
    if (host == nullptr ||
        (reinterpret_cast<uintptr_t>(host) & 0xFu) != 0) {
        if (!jit_cmpxchg_dest_faults(cpu, mem, addr, 16)) {
            jit_lock_raise_av(cpu, mem, addr, 16, true);
        }
        return;
    }

    const u64 rax = cpu->gpr.get64(static_cast<u8>(RegIndex::RAX));
    const u64 rdx = cpu->gpr.get64(static_cast<u8>(RegIndex::RDX));
    const u64 rbx = cpu->gpr.get64(static_cast<u8>(RegIndex::RBX));
    const u64 rcx = cpu->gpr.get64(static_cast<u8>(RegIndex::RCX));
    __uint128_t observed = (static_cast<__uint128_t>(rdx) << 64) | rax;
    const __uint128_t replacement =
        (static_cast<__uint128_t>(rcx) << 64) | rbx;
    const bool exchanged = __atomic_compare_exchange_n(
        reinterpret_cast<__uint128_t*>(host),
        &observed,
        replacement,
        false,
        __ATOMIC_SEQ_CST,
        __ATOMIC_SEQ_CST);
    cpu->materialize_lazy_flags();
    cpu->flags.set_zf(exchanged);
    if (!exchanged) {
        cpu->gpr.set64(static_cast<u8>(RegIndex::RAX),
                       static_cast<u64>(observed));
        cpu->gpr.set64(static_cast<u8>(RegIndex::RDX),
                       static_cast<u64>(observed >> 64));
    }
}

extern "C" void jit_lock_cmpxchg8b(CpuState* cpu, GuestMemory* mem, u64 addr) {
    // A locked RMW is a store. The host-pointer fast path below writes
    // straight through the mapping and never reaches GuestMemory, so
    // nothing else marks the page. Record it up front and
    // unconditionally: a consumer that misses an interlocked store
    // (a managed GC reading GetWriteWatch) treats the page as clean and
    // can free an object that is still live, whereas an extra dirty
    // page only costs it a rescan. Over-report, never under-report.
    write_watch::record_store(static_cast<GuestAddr>(addr), 8);
    Byte* host = mem->host_ptr_store(addr, sizeof(u64));
    LockPrefixGuard guard(host, sizeof(u64));
    if (host == nullptr ||
        reinterpret_cast<uintptr_t>(host) % alignof(u64) != 0) {
        if (host == nullptr && jit_cmpxchg_dest_faults(cpu, mem, addr, 8)) {
            return;
        }
        constexpr u8 rax = static_cast<u8>(RegIndex::RAX);
        constexpr u8 rdx = static_cast<u8>(RegIndex::RDX);
        constexpr u8 rbx = static_cast<u8>(RegIndex::RBX);
        constexpr u8 rcx = static_cast<u8>(RegIndex::RCX);
        const auto observed = mem->read_u64(addr);
        if (!observed) {
            jit_raise_guest_av(cpu, mem, addr, 8, /*is_write=*/true);
            return;
        }
        const u64 expected = (u64{cpu->gpr.get32(rdx)} << 32) | cpu->gpr.get32(rax);
        const bool equal = observed.value() == expected;
        if (equal) {
            const u64 replacement = (u64{cpu->gpr.get32(rcx)} << 32) | cpu->gpr.get32(rbx);
            if (!mem->write_u64(addr, replacement)) {
                jit_raise_guest_av(cpu, mem, addr, 8, /*is_write=*/true);
                return;
            }
        } else {
            cpu->gpr.set32(rax, static_cast<u32>(observed.value()));
            cpu->gpr.set32(rdx, static_cast<u32>(observed.value() >> 32));
        }
        cpu->materialize_lazy_flags();
        cpu->flags.set_zf(equal);
        return;
    }
    const u32 eax =
        static_cast<u32>(cpu->gpr.get64(static_cast<u8>(RegIndex::RAX)));
    const u32 edx =
        static_cast<u32>(cpu->gpr.get64(static_cast<u8>(RegIndex::RDX)));
    const u32 ebx =
        static_cast<u32>(cpu->gpr.get64(static_cast<u8>(RegIndex::RBX)));
    const u32 ecx =
        static_cast<u32>(cpu->gpr.get64(static_cast<u8>(RegIndex::RCX)));
    u64 observed = (static_cast<u64>(edx) << 32) | eax;
    const u64 replacement = (static_cast<u64>(ecx) << 32) | ebx;
    std::atomic_ref<u64> value(*reinterpret_cast<u64*>(host));
    const bool exchanged = value.compare_exchange_strong(
        observed, replacement, std::memory_order_seq_cst,
        std::memory_order_seq_cst);
    cpu->materialize_lazy_flags();
    cpu->flags.set_zf(exchanged);
    if (!exchanged) {
        cpu->gpr.set32(
            static_cast<u8>(RegIndex::RAX),
            static_cast<u32>(observed));
        cpu->gpr.set32(
            static_cast<u8>(RegIndex::RDX),
            static_cast<u32>(observed >> 32));
    }
}

extern "C" void jit_lock_cmpxchg64(CpuState* cpu, GuestMemory* mem,
                                     u64 addr, u64 reg_val) {
    // A locked RMW is a store. The host-pointer fast path below writes
    // straight through the mapping and never reaches GuestMemory, so
    // nothing else marks the page. Record it up front and
    // unconditionally: a consumer that misses an interlocked store
    // (a managed GC reading GetWriteWatch) treats the page as clean and
    // can free an object that is still live, whereas an extra dirty
    // page only costs it a rescan. Over-report, never under-report.
    write_watch::record_store(static_cast<GuestAddr>(addr), 8);
    Byte* host = mem->host_ptr_store(addr, sizeof(u64));
    LockPrefixGuard guard(host, sizeof(u64));
    if (host == nullptr ||
        reinterpret_cast<uintptr_t>(host) % alignof(u64) != 0) {
        if (host == nullptr && jit_cmpxchg_dest_faults(cpu, mem, addr, 8)) {
            return;
        }
        auto result = mem->read_u64(addr);
        if (!result.is_ok()) {
            jit_lock_raise_av(cpu, mem, addr, 8, true);
            return;
        }
        const u64 rm_val = result.value();
        const u64 rax = cpu->gpr.get64(static_cast<u8>(RegIndex::RAX));
        if (rax == rm_val) {
            if (mem->write_u64(addr, reg_val).is_err()) {
                jit_lock_raise_av(cpu, mem, addr, 8, true);
                return;
            }
        } else {
            cpu->gpr.set64(static_cast<u8>(RegIndex::RAX), rm_val);
        }
        cpu->materialize_lazy_flags();
        cpu->flags.update_flags_sub(rax, rm_val, rax - rm_val);
        cpu->set_flag_op(CpuState::FlagOp::None);
        return;
    }
    const u64 rax = cpu->gpr.get64(static_cast<u8>(RegIndex::RAX));
    u64 rm_val = rax;
    std::atomic_ref<u64> value(*reinterpret_cast<u64*>(host));
    const bool exchanged = value.compare_exchange_strong(
        rm_val, reg_val, std::memory_order_seq_cst,
        std::memory_order_seq_cst);
    cpu->materialize_lazy_flags();
    cpu->flags.update_flags_sub(rax, rm_val, rax - rm_val);
    if (!exchanged) {
        cpu->gpr.set64(static_cast<u8>(RegIndex::RAX), rm_val);
    }
    cpu->set_flag_op(CpuState::FlagOp::None);
}

} // namespace vitreo::cpu::jit
