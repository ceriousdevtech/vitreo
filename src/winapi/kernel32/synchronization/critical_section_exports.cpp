// SPDX-License-Identifier: LGPL-2.1-only

/// @file critical_section_exports.cpp
/// @brief kernel32 CRITICAL_SECTION exports (WIN32-065)

#include "winapi/kernel32/synchronization/sync_exports.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nt_status.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Thunk Registration
// =============================================================================

// Helper to read a guest pointer (u32 on x86 guest stack) as GuestAddr
static GuestAddr read_guest_ptr(Marshaler& m, usize arg_index) {
    return m.arg_ptr(arg_index);
}

// An unwritable (or, for Set, unreadable) section: Windows' own store or
// load faults, so the guest sees STATUS_ACCESS_VIOLATION with the access and
// the address (cs_init_flags_probe "-- unwritable_section"). With no CPU to
// raise on, the call fails as a BOOL/DWORD API would: 0, ERROR_NOACCESS.
static void raise_cs_fault(Marshaler& m, const CsGuestFault& fault) {
    if (!m.raise_access_violation(fault.write, fault.address)) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
    }
}

static void kernel32_InitializeCriticalSection(Marshaler& m, CriticalSectionManager& mgr) {
    mgr.note_bitness(m.cpu_is_64bit());
    if (auto fault = mgr.initialize(read_guest_ptr(m, 0))) {
        raise_cs_fault(m, *fault);
        return;
    }
    // The Win32 void export forwards to RtlInitializeCriticalSection.
    // Native callers of the RTL export observe STATUS_SUCCESS on both ABIs.
    m.set_return(nt_status::STATUS_SUCCESS);
}

static void kernel32_InitializeCriticalSectionAndSpinCount(Marshaler& m, CriticalSectionManager& mgr) {
    mgr.note_bitness(m.cpu_is_64bit());
    const GuestAddr cs_addr = read_guest_ptr(m, 0);
    const u32 spin_count = static_cast<u32>(m.arg(1));
    if (auto fault = mgr.initialize_and_spin_count(cs_addr, spin_count)) {
        raise_cs_fault(m, *fault);
        return;
    }
    m.set_return(1);
}

static void kernel32_SetCriticalSectionSpinCount(Marshaler& m, CriticalSectionManager& mgr) {
    mgr.note_bitness(m.cpu_is_64bit());
    const GuestAddr cs_addr = read_guest_ptr(m, 0);
    const u32 spin_count = static_cast<u32>(m.arg(1));
    const CsSetSpinResult r = mgr.set_spin_count(cs_addr, spin_count);
    if (r.fault) {
        raise_cs_fault(m, *r.fault);
        return;
    }
    m.set_return(r.previous);
}

static void kernel32_InitializeCriticalSectionEx(Marshaler& m, CriticalSectionManager& mgr) {
    mgr.note_bitness(m.cpu_is_64bit());
    const GuestAddr cs_addr = read_guest_ptr(m, 0);
    const u32 spin_count = static_cast<u32>(m.arg(1));
    const u32 flags      = static_cast<u32>(m.arg(2));
    const CsInitExResult r = mgr.initialize_ex(cs_addr, spin_count, flags);
    if (r.fault) {
        raise_cs_fault(m, *r.fault);
        return;
    }
    if (!r.ok) {
        set_last_error(r.error);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

static void kernel32_EnterCriticalSection(Marshaler& m, CriticalSectionManager& mgr) {
    mgr.note_bitness(m.cpu_is_64bit());
    GuestAddr cs_addr = read_guest_ptr(m, 0);
    if (cs_addr) mgr.enter(cs_addr);
}

static void kernel32_TryEnterCriticalSection(Marshaler& m, CriticalSectionManager& mgr) {
    mgr.note_bitness(m.cpu_is_64bit());
    GuestAddr cs_addr = read_guest_ptr(m, 0);
    bool ok = cs_addr ? mgr.try_enter(cs_addr) : false;
    m.set_return(ok ? 1u : 0u);
}

static void kernel32_LeaveCriticalSection(Marshaler& m, CriticalSectionManager& mgr) {
    mgr.note_bitness(m.cpu_is_64bit());
    GuestAddr cs_addr = read_guest_ptr(m, 0);
    if (cs_addr) mgr.leave(cs_addr);
}

static void kernel32_vitreo_cs_enter_slow(Marshaler& m, CriticalSectionManager& mgr) {
    mgr.note_bitness(m.cpu_is_64bit());
    GuestAddr cs_addr = read_guest_ptr(m, 0);
    if (cs_addr) mgr.enter_slow(cs_addr);
}

static void kernel32_vitreo_cs_leave_wake(Marshaler& m, CriticalSectionManager& mgr) {
    mgr.note_bitness(m.cpu_is_64bit());
    GuestAddr cs_addr = read_guest_ptr(m, 0);
    if (cs_addr) mgr.leave_wake(cs_addr);
}

static void kernel32_DeleteCriticalSection(Marshaler& m, CriticalSectionManager& mgr) {
    mgr.note_bitness(m.cpu_is_64bit());
    GuestAddr cs_addr = read_guest_ptr(m, 0);
    if (cs_addr) mgr.delete_cs(cs_addr);
}

namespace {
constexpr ExportRow<CriticalSectionManager> kCriticalSectionExports[] = {
    // VOID InitializeCriticalSection(LPCRITICAL_SECTION)
    row<CriticalSectionManager, kernel32_InitializeCriticalSection>("InitializeCriticalSection", 0, 4),
    // BOOL InitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION, DWORD):
    // "always succeeds and returns a nonzero value" (Vista+); the last error
    // is left alone.
    row<CriticalSectionManager, kernel32_InitializeCriticalSectionAndSpinCount>("InitializeCriticalSectionAndSpinCount", 0, 8),
    // DWORD SetCriticalSectionSpinCount(LPCRITICAL_SECTION, DWORD)
    // Returns the PREVIOUS spin count, not a BOOL.
    row<CriticalSectionManager, kernel32_SetCriticalSectionSpinCount>("SetCriticalSectionSpinCount", 0, 8),
    // BOOL InitializeCriticalSectionEx(LPCRITICAL_SECTION, DWORD, DWORD):
    // FALSE + GetLastError on failure; success leaves the last error alone.
    row<CriticalSectionManager, kernel32_InitializeCriticalSectionEx>("InitializeCriticalSectionEx", 0, 12),
    row<CriticalSectionManager, kernel32_EnterCriticalSection>("EnterCriticalSection", 0, 4),
    row<CriticalSectionManager, kernel32_TryEnterCriticalSection>("TryEnterCriticalSection", 0, 4),
    row<CriticalSectionManager, kernel32_LeaveCriticalSection>("LeaveCriticalSection", 0, 4),
    // Slow-path entry points for the emitted guest fast path (guest_accel.cpp).
    // Not Windows exports: they exist so guest-side code can tail-jump into the
    // blocking half without a name collision with anything the guest imports.
    // __vitreo_cs_leave is the whole host Leave: LeaveCriticalSection's own
    // entry is a jump to the x86 fast path, which needs it for a misaligned
    // section.
    row<CriticalSectionManager, kernel32_vitreo_cs_enter_slow>("__vitreo_cs_enter_slow", 0, 4),
    row<CriticalSectionManager, kernel32_vitreo_cs_leave_wake>("__vitreo_cs_leave_wake", 0, 4),
    row<CriticalSectionManager, kernel32_LeaveCriticalSection>("__vitreo_cs_leave", 0, 4),
    row<CriticalSectionManager, kernel32_DeleteCriticalSection>("DeleteCriticalSection", 0, 4),
};
}  // namespace

DllExports create_critical_section_thunks(CriticalSectionManager& mgr) {
    DllExports exports;

    append_rows(exports, kCriticalSectionExports, mgr);

    return exports;
}

} // namespace vitreo::winapi::kernel32
