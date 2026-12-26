// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file stack_guard_growth.hpp
/// @brief PAGE_GUARD faults: STATUS_GUARD_PAGE_VIOLATION and user-stack growth.
///
/// An armed guard page is inaccessible (its region protection is none), so
/// every executor -- JIT fast path, cold stubs, interpreter, host CRT bodies
/// -- reports a touch of it as an ordinary access violation with the address.
/// absorb_guard_page_fault() is the one place that turns that into the
/// Windows behaviour. Measured (tools/oracle_probe/stack_guard_growth_probe.c
/// and its .expected files, x86 and x64):
///  - the first touch clears the guard (the page keeps its base protection);
///  - outside the current thread's stack (TEB DeallocationStack..StackBase)
///    the thread gets STATUS_GUARD_PAGE_VIOLATION (0x80000001) once;
///  - inside it nothing is raised: TEB StackLimit drops to the page, and the
///    N pages below it become the guard region, where N is 2 on x86 and 3 on
///    x64 by default, and GuaranteedStackBytes / page + 1 when that is larger
///    (SetThreadStackGuarantee);
///  - when that region would reach the reservation's first page, the thread
///    overflows instead: every page down to DeallocationStack + one page is
///    committed read/write, StackLimit is that page, and
///    STATUS_STACK_OVERFLOW is raised.

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"

#include <functional>

namespace vitreo::runtime {

struct GuardPageHooks {
    /// Clear the armed guard page holding the address; false when it is not
    /// one (VirtualMemoryManager::trip_guard_page).
    std::function<bool(u64 address)> trip;
    /// Commit [address, address + size): reserved pages become read/write,
    /// guard pages when @p guard. Without @p guard an armed guard page loses
    /// its guard; a committed page without a guard is left alone.
    std::function<bool(u64 address, u64 size, bool guard)> commit;
};
void set_guard_page_hooks(GuardPageHooks hooks);

/// Guard-region size, in pages, of a stack whose TEB GuaranteedStackBytes is
/// @p guarantee (measured; see the file comment).
[[nodiscard]] u64 stack_guard_pages(bool is64, u64 guarantee) noexcept;

enum class GuardPageFault {
    None,    ///< not a touch of an armed guard page: dispatch as it was
    Resume,  ///< the stack grew: resume at the faulting instruction
    Raise,   ///< dispatch the updated code (guard violation or stack overflow)
};

/// An access violation at @p address: when it touched an armed guard page,
/// clear the guard and apply the rules above. On Raise, @p code is
/// STATUS_GUARD_PAGE_VIOLATION or STATUS_STACK_OVERFLOW (the exception
/// parameters stay: access type and address).
[[nodiscard]] GuardPageFault resolve_guard_page_fault(cpu::CpuState& cpu, GuestMemory& memory,
                                                      u32& code, u64 address);

/// For a pending access violation raised by an access (from_helper): when it
/// touched an armed guard page, clear the guard and either grow the current
/// thread's stack and clear the raise (returns true: resume at the faulting
/// instruction), or leave STATUS_GUARD_PAGE_VIOLATION / STATUS_STACK_OVERFLOW
/// pending (returns false: dispatch it). Anything else is left alone.
[[nodiscard]] bool absorb_guard_page_fault(cpu::CpuState& cpu, GuestMemory& memory);

}  // namespace vitreo::runtime
