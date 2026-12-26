// SPDX-License-Identifier: LGPL-2.1-only

/// @file ldr_loader_exports.cpp
/// @brief ntdll.dll loader (Ldr*) exports of NtdllExtManager.
///
/// DLL load-notification registration forwarded to ModuleManager,
/// LdrLockLoaderLock and LdrUnlockLoaderLock, LdrLoadDll and
/// LdrGetProcedureAddress.

#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/ldr_modules.hpp"
#include "winapi/system/ntdll/ntdll_internal.hpp"
#include "winapi/system/ntdll/ntdll.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/common/write_sha1_debug.hpp"
#include "capsule/vfs/filesystem.hpp"

#include <algorithm>
#include <cwctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include <unistd.h>
#include <sys/time.h>

namespace vitreo::winapi::inline ntdll {

// =============================================================================
// Loader exports
// =============================================================================


u32 NtdllExtManager::register_dll_notification(
    u32 flags, GuestAddr callback, GuestAddr context, GuestAddr* cookie) {
    return m_module_manager
        ? m_module_manager->register_dll_notification(
              flags, callback, context, cookie)
        : nt_status::STATUS_NOT_IMPLEMENTED;
}

u32 NtdllExtManager::unregister_dll_notification(GuestAddr cookie) {
    return m_module_manager
        ? m_module_manager->unregister_dll_notification(cookie)
        : nt_status::STATUS_NOT_IMPLEMENTED;
}

namespace {

// loader_lock_probe (Windows 10.0.26200, x86 and x64). Flags: 0x1 raises the
// failure status instead of returning it, 0x2 is TRY_ONLY; Unlock takes 0x1.
constexpr u32 kLdrLockRaise = 0x1u;
constexpr u32 kLdrLockTryOnly = 0x2u;
constexpr u32 kLdrDispositionAcquired = 1u;
constexpr u32 kLdrDispositionNotAcquired = 2u;

/// The cookie carries the caller's thread id (low 12 bits) at bit 16 on x86
/// and bit 48 on x64, with nothing above it; the bits below are a counter
/// that LdrUnlockLoaderLock does not check.
u32 cookie_tid_shift(const Marshaler& m) { return m.cpu_is_64bit() ? 48u : 16u; }

u64 current_tid_bits() {
    return ThreadManager::get_current_thread_id_static() & 0xFFFu;
}

/// RtlRaiseStatus: a noncontinuable exception with no parameters; the x64
/// record is also EXCEPTION_SOFTWARE_ORIGINATE (0x80). Otherwise returns
/// the status.
void ldr_fail(Marshaler& m, bool raise, u32 status) {
    cpu::CpuState* cpu = m.cpu();
    if (raise && cpu != nullptr) {
        cpu->pending_raise.active = true;
        cpu->pending_raise.from_helper = false;
        cpu->pending_raise.code = status;
        cpu->pending_raise.flags = cpu->is_64bit() ? 0x81u : 0x1u;
        cpu->pending_raise.num_args = 0;
    }
    m.set_return(status);
}

}  // namespace

void NtdllExtManager::impl_LdrLockLoaderLock(Marshaler& m) {
    // NTSTATUS LdrLockLoaderLock(ULONG Flags, ULONG* State, ULONG_PTR* Cookie)
    const u32 flags = static_cast<u32>(m.arg(0));
    const GuestAddr state_ptr = m.arg_ptr(1);
    const GuestAddr cookie_ptr = m.arg_ptr(2);
    const bool raise = (flags & kLdrLockRaise) != 0;

    // Both outputs are zeroed before any parameter is checked.
    if (state_ptr != 0) (void)m.write_u32(state_ptr, 0);
    if (cookie_ptr != 0) (void)m.write_ptr(cookie_ptr, 0);
    if ((flags & ~(kLdrLockRaise | kLdrLockTryOnly)) != 0) {
        ldr_fail(m, raise, nt_status::STATUS_INVALID_PARAMETER_1);
        return;
    }
    if (cookie_ptr == 0) {
        ldr_fail(m, raise, nt_status::STATUS_INVALID_PARAMETER_3);
        return;
    }
    if ((flags & kLdrLockTryOnly) != 0 && state_ptr == 0) {
        ldr_fail(m, raise, nt_status::STATUS_INVALID_PARAMETER_2);
        return;
    }
    if (m_module_manager == nullptr) {
        m.set_return(nt_status::STATUS_NOT_IMPLEMENTED);
        return;
    }
    LoaderLock& loader = m_module_manager->loader_mutex();

    if ((flags & kLdrLockTryOnly) != 0) {
        if (!loader.try_lock()) {
            (void)m.write_u32(state_ptr, kLdrDispositionNotAcquired);
            m.set_return(nt_status::STATUS_SUCCESS);
            return;
        }
    } else {
        loader.lock();
    }
    ++m_loader_lock_depth;

    if (state_ptr != 0) {
        (void)m.write_u32(state_ptr, kLdrDispositionAcquired);
    }
    u32 serial = m_loader_lock_serial++;
    if (serial == 0) serial = m_loader_lock_serial++;
    const u64 cookie = (current_tid_bits() << cookie_tid_shift(m)) |
                       static_cast<u64>(serial & 0xFFFFu);
    (void)m.write_ptr(cookie_ptr, cookie);
    m.set_return(nt_status::STATUS_SUCCESS);
}

void NtdllExtManager::impl_LdrUnlockLoaderLock(Marshaler& m) {
    // NTSTATUS LdrUnlockLoaderLock(ULONG Flags, ULONG_PTR Cookie)
    const u32 flags = static_cast<u32>(m.arg(0));
    const u64 cookie = m.cpu_is_64bit() ? m.arg(1) : (m.arg(1) & 0xFFFFFFFFu);
    const bool raise = (flags & kLdrLockRaise) != 0;
    if ((flags & ~kLdrLockRaise) != 0) {
        ldr_fail(m, raise, nt_status::STATUS_INVALID_PARAMETER_1);
        return;
    }
    // Cookie 0 succeeds without leaving the lock.
    if (cookie == 0) {
        m.set_return(nt_status::STATUS_SUCCESS);
        return;
    }
    if (m_module_manager == nullptr) {
        m.set_return(nt_status::STATUS_NOT_IMPLEMENTED);
        return;
    }
    if ((cookie >> cookie_tid_shift(m)) != current_tid_bits()) {
        ldr_fail(m, raise, nt_status::STATUS_INVALID_PARAMETER_2);
        return;
    }
    LoaderLock& loader = m_module_manager->loader_mutex();
    // Windows leaves PEB->LoaderLock for any cookie that names this thread,
    // held or not (loader_lock_probe not_held_stale_cookie: success, and
    // RecursionCount -1). Releasing what this thread does not hold through
    // LdrLockLoaderLock -- nothing, or only the loader's own hold under a
    // DllMain -- would corrupt the lock, so that fails instead.
    if (!loader.held_by_current_thread() || m_loader_lock_depth == 0) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED ntdll!LdrUnlockLoaderLock: "
                         "cookie for a hold this thread does not have; "
                         "Windows leaves the loader lock anyway\n");
        });
        ldr_fail(m, raise, nt_status::STATUS_INVALID_PARAMETER_2);
        return;
    }
    --m_loader_lock_depth;
    loader.unlock();
    m.set_return(nt_status::STATUS_SUCCESS);
}

void NtdllExtManager::impl_LdrLoadDll(Marshaler& m) {
    // The measured contract (DllPath list or (flags | 1), DllCharacteristics,
    // the loader's NTSTATUS per failure) lives with the other Ldr module
    // natives.
    ntdll::ldr_load_dll(m, *this);
}

void NtdllExtManager::impl_LdrGetProcedureAddress(Marshaler& m) {
    ntdll::ldr_get_procedure_address(m, *this);
}

} // namespace vitreo::winapi::ntdll
