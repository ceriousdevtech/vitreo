// SPDX-License-Identifier: LGPL-2.1-only

/// @file stack_guard_growth.cpp
/// @brief PAGE_GUARD faults and user-stack growth (stack_guard_growth.hpp).

#include "runtime/execution/stack_guard_growth.hpp"

#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <mutex>

namespace vitreo::runtime {

namespace {
std::mutex g_mutex;
GuardPageHooks g_hooks;
constexpr u64 kPage = 0x1000;
constexpr u32 kStatusAccessViolation = 0xC0000005u;
constexpr u32 kStatusGuardPageViolation = 0x80000001u;
constexpr u32 kStatusStackOverflow = 0xC00000FDu;
// TEB offsets (winternl.h NT_TIB; DeallocationStack, GuaranteedStackBytes).
constexpr u32 kTeb64StackBase = 0x08, kTeb64StackLimit = 0x10;
constexpr u32 kTeb64Deallocation = 0x1478, kTeb64Guaranteed = 0x1748;
constexpr u32 kTeb32StackBase = 0x04, kTeb32StackLimit = 0x08;
constexpr u32 kTeb32Deallocation = 0xE0C, kTeb32Guaranteed = 0xF78;
}  // namespace

void set_guard_page_hooks(GuardPageHooks hooks) {
    std::lock_guard lock(g_mutex);
    g_hooks = std::move(hooks);
}

u64 stack_guard_pages(bool is64, u64 guarantee) noexcept {
    const u64 by_default = is64 ? 3 : 2;
    const u64 by_guarantee = guarantee == 0 ? 0 : (guarantee + kPage - 1) / kPage + 1;
    return std::max(by_default, by_guarantee);
}

GuardPageFault resolve_guard_page_fault(cpu::CpuState& cpu, GuestMemory& memory,
                                        u32& code, u64 fault) {
    if (code != kStatusAccessViolation) return GuardPageFault::None;
    GuardPageHooks hooks;
    {
        std::lock_guard lock(g_mutex);
        hooks = g_hooks;
    }
    if (!hooks.trip || !hooks.trip(fault)) return GuardPageFault::None;
    code = kStatusGuardPageViolation;

    const bool is64 = cpu.is_64bit();
    const GuestAddr teb = static_cast<GuestAddr>(is64 ? cpu.seg.gs_desc.base : cpu.seg.fs_desc.base);
    if (teb == 0 || !hooks.commit) return GuardPageFault::Raise;
    const auto read_ptr = [&](u32 off) -> u64 {
        return is64 ? memory.read_u64(teb + off).value_or(0) : memory.read_u32(teb + off).value_or(0);
    };
    const u64 stack_base = read_ptr(is64 ? kTeb64StackBase : kTeb32StackBase);
    const u64 limit = read_ptr(is64 ? kTeb64StackLimit : kTeb32StackLimit);
    const u64 reserve = read_ptr(is64 ? kTeb64Deallocation : kTeb32Deallocation);
    const u64 guarantee = memory.read_u32(teb + (is64 ? kTeb64Guaranteed : kTeb32Guaranteed)).value_or(0);
    if (reserve == 0 || fault < reserve || fault >= stack_base) {
        return GuardPageFault::Raise;  // not this thread's stack
    }

    const u64 page = fault & ~(kPage - 1);
    const auto write_limit = [&](u64 value) {
        if (is64) (void)memory.write_u64(teb + kTeb64StackLimit, value);
        else (void)memory.write_u32(teb + kTeb32StackLimit, static_cast<u32>(value));
    };
    const u64 guard_bytes = stack_guard_pages(is64, guarantee) * kPage;
    const u64 floor = reserve + kPage;
    if (page < floor + guard_bytes) {
        // The new guard region would reach the reservation's first page.
        if (page > floor) (void)hooks.commit(floor, page - floor, false);
        write_limit(floor);
        code = kStatusStackOverflow;
        VITREO_TRACE("[stack] overflow at 0x%llx: StackLimit 0x%llx\n",
                     static_cast<unsigned long long>(fault), static_cast<unsigned long long>(floor));
        return GuardPageFault::Raise;
    }
    if (!hooks.commit(page - guard_bytes, guard_bytes, true)) return GuardPageFault::Raise;
    if (page < limit) write_limit(page);
    VITREO_TRACE("[stack] guard hit 0x%llx: StackLimit 0x%llx, guard from 0x%llx\n",
                 static_cast<unsigned long long>(fault), static_cast<unsigned long long>(page),
                 static_cast<unsigned long long>(page - guard_bytes));
    return GuardPageFault::Resume;
}

bool absorb_guard_page_fault(cpu::CpuState& cpu, GuestMemory& memory) {
    auto& pr = cpu.pending_raise;
    if (!pr.active || !pr.from_helper || pr.num_args < 2) return false;
    u32 code = pr.code;
    switch (resolve_guard_page_fault(cpu, memory, code, pr.args[1])) {
    case GuardPageFault::None: return false;
    case GuardPageFault::Raise: pr.code = code; return false;
    case GuardPageFault::Resume: pr.clear(); return true;
    }
    return false;
}

}  // namespace vitreo::runtime
