// SPDX-License-Identifier: LGPL-2.1-only

/// @file rtl_staples.cpp
/// @brief See rtl_staples.hpp. This file: the last-error and QPC accessors,
///        RtlCompareMemory, RtlSleepConditionVariableSRW, the ALPC message
///        attribute helpers, DbgPrompt, RtlGetDeviceFamilyInfoEnum,
///        RtlIsMultiSessionSku, the fast activation-context frames,
///        RtlQueryInformationActiveActivationContext /
///        RtlReleaseActivationContext and the WNF subscription entries.
///        Every "measured" below is a line of
///        tests/oracle_data/ntdll_staples_probe{32,64}.expected.

#include "winapi/system/ntdll/rtl_staples_internal.hpp"

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/pe/os_version.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nt_timeout.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/sync/srw_word.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace rtl_staples {

void unimplemented_once(const char* api, const char* what) {
    static std::mutex lock;
    static std::set<std::pair<std::string, std::string>> seen;
    std::lock_guard guard(lock);
    if (!seen.emplace(api, what).second) return;
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!%s: %s\n", api, what);
}

}  // namespace rtl_staples

namespace {

using namespace rtl_staples;

// ---------------------------------------------------------------------------
// Last error
// ---------------------------------------------------------------------------

// ULONG RtlGetLastWin32Error(void) / VOID RtlSetLastWin32Error(ULONG): the
// thread's TEB.LastErrorValue, the cell GetLastError / SetLastError use
// (measured: lasterr get_after_SetLastError, GetLastError_after_set).
void rtl_get_last_win32_error(Marshaler& m) { m.set_return(get_last_error()); }

void rtl_set_last_win32_error(Marshaler& m) { set_last_error(static_cast<u32>(m.arg(0))); }

// ---------------------------------------------------------------------------
// RtlCompareMemory (Learn, wdm.h)
// ---------------------------------------------------------------------------

// SIZE_T RtlCompareMemory(const VOID* Source1, const VOID* Source2,
// SIZE_T Length): the number of leading bytes that match. Neither block is
// probed, so an unreadable byte faults where it is read.
void rtl_compare_memory(Marshaler& m) {
    const GuestAddr a = m.arg_ptr(0);
    const GuestAddr b = m.arg_ptr(1);
    const u64 length = m.cpu_is_64bit() ? m.arg(2) : static_cast<u32>(m.arg(2));
    constexpr u64 kChunk = 4096;
    std::array<u8, kChunk> x{};
    std::array<u8, kChunk> y{};
    u64 done = 0;
    while (done < length) {
        const u64 n = std::min(kChunk, length - done);
        // Byte by byte at a page boundary so the fault lands on the exact
        // first unreadable byte, as the native loop's would.
        if (m.memory().read_bytes(a + done, x.data(), n).is_err() ||
            m.memory().read_bytes(b + done, y.data(), n).is_err()) {
            for (u64 i = 0; i < n; ++i) {
                const auto xa = m.read_u8(a + done + i);
                if (xa.is_err()) { fault(m, false, a + done + i); return; }
                const auto yb = m.read_u8(b + done + i);
                if (yb.is_err()) { fault(m, false, b + done + i); return; }
                if (xa.value() != yb.value()) { m.set_return(done + i); return; }
            }
            done += n;
            continue;
        }
        for (u64 i = 0; i < n; ++i) {
            if (x[i] != y[i]) { m.set_return(done + i); return; }
        }
        done += n;
    }
    m.set_return(length);
}

// ---------------------------------------------------------------------------
// RtlQueryPerformanceCounter
// ---------------------------------------------------------------------------

// BOOLEAN RtlQueryPerformanceCounter(PLARGE_INTEGER): QueryPerformanceCounter's
// count; TRUE, last error untouched (measured: qpc ret=1 err=dead,
// le_kernel32=1).
void rtl_query_performance_counter(Marshaler& m, RtlStaplesCtx& c) {
    const GuestAddr out = m.arg_ptr(0);
    if (!c.services.performance_counter) {
        unimplemented_once("RtlQueryPerformanceCounter", "no performance counter wired");
        m.set_return(0);
        return;
    }
    const u64 count = c.services.performance_counter();
    if (m.write_u64(out, count).is_err()) { fault(m, true, out); return; }
    m.set_return(1);
}

// ---------------------------------------------------------------------------
// RtlSleepConditionVariableSRW
// ---------------------------------------------------------------------------

constexpr u32 kConditionVariableLockModeShared = 1;  // winnt.h

// NTSTATUS RtlSleepConditionVariableSRW(PRTL_CONDITION_VARIABLE,
// PRTL_SRWLOCK, PLARGE_INTEGER Timeout, ULONG Flags). Timeout is the NT
// convention (nt_timeout.hpp: NULL infinite, negative relative, zero and
// past absolute times expire at once). Measured: a timeout is STATUS_TIMEOUT
// with the lock re-acquired in the same mode; any flag but
// CONDITION_VARIABLE_LOCKMODE_SHARED is STATUS_INVALID_PARAMETER_2 with the
// lock left held; the last error is never touched. Sleeping on a lock the
// caller does not hold corrupts it on Windows (measured: an exclusive
// not-owner sleep never returns, a shared one faults); Vitreo refuses that
// call with STATUS_INVALID_PARAMETER, as its SleepConditionVariableSRW
// refuses it with ERROR_INVALID_PARAMETER.
void rtl_sleep_condition_variable_srw(Marshaler& m, RtlStaplesCtx& c) {
    const GuestAddr cv = m.arg_ptr(0);
    const GuestAddr lock = m.arg_ptr(1);
    const GuestAddr timeout_ptr = m.arg_ptr(2);
    const u32 flags = static_cast<u32>(m.arg(3));
    if ((flags & ~kConditionVariableLockModeShared) != 0) {
        m.set_return(kStatusInvalidParameter2);
        return;
    }
    const auto deadline = nt_timeout::read_timeout(m.memory(), timeout_ptr);
    if (!deadline) { fault(m, false, timeout_ptr); return; }
    const bool shared = (flags & kConditionVariableLockModeShared) != 0;
    const bool wide = m.cpu_is_64bit();
    const u32 tid = ThreadManager::get_current_thread_id_static();
    srw_word::Word cvw;
    srw_word::Word lw;
    if (srw_word::resolve(m.memory(), cv, wide, cvw) &&
        srw_word::resolve(m.memory(), lock, wide, lw)) {
        if (!shared && !srw_word::owned_exclusively_by(lw, tid)) {
            m.set_return(kStatusInvalidParameter);
            return;
        }
        for (;;) {
            const u32 slice = deadline->next_slice_ms();
            if (srw_word::cv_sleep_srw(cvw, lw, shared, slice, tid, nullptr)) {
                m.set_return(kStatusSuccess);
                return;
            }
            if (deadline->expired()) {
                m.set_return(kStatusTimeout);
                return;
            }
        }
    }
    // A word the in-place path cannot use (unaligned): the SyncManager's
    // host-side condition variable, as SleepConditionVariableSRW does.
    SyncManager* sync = c.mgr != nullptr ? c.mgr->sync_manager() : nullptr;
    if (sync == nullptr) {
        unimplemented_once("RtlSleepConditionVariableSRW", "unaligned lock without a sync manager");
        m.set_return(kStatusNotImplemented);
        return;
    }
    for (;;) {
        const u32 slice = deadline->next_slice_ms();
        if (sync->sleep_condition_variable_srw(cv, lock, slice, flags)) {
            m.set_return(kStatusSuccess);
            return;
        }
        if (deadline->expired()) {
            m.set_return(kStatusTimeout);
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// ALPC message attributes
// ---------------------------------------------------------------------------

/// ALPC_MESSAGE_ATTRIBUTES is { ULONG AllocatedAttributes; ULONG
/// ValidAttributes; } followed by one block per allocated attribute, highest
/// flag first. Block sizes measured (alpc size / alpc get); flags below
/// 0x02000000 have no block.
struct AlpcAttribute {
    u32 flag;
    u32 size32;
    u32 size64;
};
constexpr AlpcAttribute kAlpcAttributes[] = {
    {0x80000000u, 12, 0x18},  // security
    {0x40000000u, 16, 0x20},  // view
    {0x20000000u, 20, 0x20},  // context
    {0x10000000u, 16, 0x18},  // handle
    {0x08000000u, 24, 0x18},  // token
    {0x04000000u, 4, 8},      // direct
    {0x02000000u, 8, 8},      // work on behalf
};
constexpr u32 kAlpcHeader = 8;

[[nodiscard]] u64 alpc_blocks_above(u32 allocated, u32 flag_or_zero, bool x64) {
    u64 size = 0;
    for (const auto& a : kAlpcAttributes) {
        if ((allocated & a.flag) == 0) continue;
        if (flag_or_zero != 0 && a.flag <= flag_or_zero) continue;
        size += x64 ? a.size64 : a.size32;
    }
    return size;
}

// NTSTATUS AlpcInitializeMessageAttribute(ULONG AttributeFlags,
// PALPC_MESSAGE_ATTRIBUTES Buffer, SIZE_T BufferSize, PSIZE_T RequiredBufferSize).
// Measured: *RequiredBufferSize (written always, unprobed: NULL faults) is the
// header plus every allocated block; a smaller BufferSize is
// STATUS_BUFFER_TOO_SMALL with the buffer untouched; otherwise the header is
// {AttributeFlags as given, 0} and the blocks are left as they were.
void alpc_initialize_message_attribute(Marshaler& m) {
    const u32 flags = static_cast<u32>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u64 size = m.cpu_is_64bit() ? m.arg(2) : static_cast<u32>(m.arg(2));
    const GuestAddr required_ptr = m.arg_ptr(3);
    const bool x64 = m.cpu_is_64bit();
    const u64 required = kAlpcHeader + alpc_blocks_above(flags, 0, x64);
    if (m.write_ptr(required_ptr, required).is_err()) { fault(m, true, required_ptr); return; }
    if (size < required) {
        m.set_return(kStatusBufferTooSmall);
        return;
    }
    if (m.write_u32(buffer, flags).is_err()) { fault(m, true, buffer); return; }
    if (m.write_u32(buffer + 4, 0).is_err()) { fault(m, true, buffer + 4); return; }
    m.set_return(kStatusSuccess);
}

// PVOID AlpcGetMessageAttribute(PALPC_MESSAGE_ATTRIBUTES Buffer, ULONG
// AttributeFlag). Measured: NULL unless AttributeFlag is one bit that
// AllocatedAttributes holds (ValidAttributes is not consulted); the block
// follows the header and every allocated block of a higher flag.
void alpc_get_message_attribute(Marshaler& m) {
    const GuestAddr buffer = m.arg_ptr(0);
    const u32 flag = static_cast<u32>(m.arg(1));
    const auto allocated = m.read_u32(buffer);
    if (allocated.is_err()) { fault(m, false, buffer); return; }
    if (flag == 0 || (flag & (flag - 1)) != 0 || (allocated.value() & flag) == 0) {
        m.set_return(0);
        return;
    }
    m.set_return(buffer + kAlpcHeader + alpc_blocks_above(allocated.value(), flag, m.cpu_is_64bit()));
}

// ---------------------------------------------------------------------------
// DbgPrompt
// ---------------------------------------------------------------------------

// ULONG DbgPrompt(PCCH Prompt, PCH Response, ULONG Length): a debug service
// for the kernel debugger. With none attached (Vitreo never has one) the
// service raises STATUS_BREAKPOINT and Response is left as it was (measured:
// prompt call exc=80000003, resp unchanged); a handler that continues gets
// 0 characters back.
void dbg_prompt(Marshaler& m) {
    (void)m.arg_ptr(0);
    (void)m.arg_ptr(1);
    (void)m.arg(2);
    if (auto* cpu = m.cpu(); cpu != nullptr) {
        cpu->pending_raise.active = true;
        cpu->pending_raise.from_helper = false;
        cpu->pending_raise.code = kStatusBreakpoint;
        cpu->pending_raise.flags = 0;
        cpu->pending_raise.num_args = 0;
    }
    m.set_return(0);
}

// ---------------------------------------------------------------------------
// Device family and SKU
// ---------------------------------------------------------------------------

constexpr u32 kDeviceFamilyDesktop = 0x00000003;      // DEVICEFAMILYINFOENUM_DESKTOP
constexpr u32 kDeviceFormUnknown = 0x00000000;        // DEVICEFAMILYDEVICEFORM_UNKNOWN

// VOID RtlGetDeviceFamilyInfoEnum(ULONGLONG* pullUAPInfo, DWORD*
// pulDeviceFamily, DWORD* pulDeviceForm) (winnt.h; each optional). The UAP
// info packs the OS version as major:minor:build:revision, 16 bits each
// (measured 000a0000665826f6 = 10.0.26200.9974 on the oracle); Vitreo's
// version is pe::kOs*. The family is Windows.Desktop; the form is the value a
// machine without a DeviceForm OEM setting reports (measured 0).
void rtl_get_device_family_info_enum(Marshaler& m) {
    const GuestAddr uap = m.arg_ptr(0);
    const GuestAddr family = m.arg_ptr(1);
    const GuestAddr form = m.arg_ptr(2);
    const u64 value = (u64{pe::kOsMajorVersion} << 48) | (u64{pe::kOsMinorVersion} << 32) |
                      (u64{pe::kOsBuildNumber & 0xFFFFu} << 16) | (pe::kOsBuildRevision & 0xFFFFu);
    if (uap != 0 && m.write_u64(uap, value).is_err()) { fault(m, true, uap); return; }
    if (family != 0 && m.write_u32(family, kDeviceFamilyDesktop).is_err()) { fault(m, true, family); return; }
    if (form != 0 && m.write_u32(form, kDeviceFormUnknown).is_err()) { fault(m, true, form); return; }
}

constexpr u32 kKusdSharedDataFlags = 0x2F0;
constexpr u32 kDbgMultiSessionSku = 1u << 8;

// BOOLEAN RtlIsMultiSessionSku(void): KUSER_SHARED_DATA.SharedDataFlags bit
// 8 (DbgMultiSessionSku). Measured: the routine reads that word
// (multisession code, x86) and the oracle's flags 0x90f answer TRUE; the
// guest's KUSER_SHARED_DATA is the one source, so the answer follows what
// Vitreo publishes there.
void rtl_is_multi_session_sku(Marshaler& m) {
    const u32 flags = m.read_u32(pe::SHARED_USER_DATA_ADDRESS + kKusdSharedDataFlags).value_or(0);
    m.set_return((flags & kDbgMultiSessionSku) != 0 ? 1u : 0u);
}

// ---------------------------------------------------------------------------
// Fast activation-context frames
// ---------------------------------------------------------------------------

/// RTL_CALLER_ALLOCATED_ACTIVATION_CONTEXT_STACK_FRAME_EXTENDED: SIZE_T Size;
/// ULONG Format; RTL_ACTIVATION_CONTEXT_STACK_FRAME Frame { Previous;
/// ActivationContext; ULONG Flags; }; PVOID Extra1..4. Frame is at 0x10 / 8.
struct FrameLayout {
    u32 frame, previous, context, flags;
};
constexpr FrameLayout kFrame64{0x10, 0x10, 0x18, 0x20};
constexpr FrameLayout kFrame32{0x08, 0x08, 0x0C, 0x10};
constexpr u32 kFrameActive = 0x20;       // measured after_act flags
constexpr u32 kFrameDeactivated = 0x40;  // measured after_deact (0x60)

struct ActiveFrame {
    GuestAddr frame;  ///< the caller's extended frame
    u32 cookie;       ///< the kernel32 stack cookie it pushed
};
thread_local std::vector<ActiveFrame> t_frames;

/// The __fastcall arguments of the x86 entry (ECX, EDX); x64 is the usual
/// RCX, RDX.
[[nodiscard]] GuestAddr fastcall_arg(Marshaler& m, usize index) {
    if (m.cpu_is_64bit() || m.cpu() == nullptr) return m.arg_ptr(index);
    const u64 v = index == 0 ? m.cpu()->gpr.rcx : m.cpu()->gpr.rdx;
    return static_cast<GuestAddr>(v & 0xFFFFFFFFu);
}

// PRTL_ACTIVATION_CONTEXT_STACK_FRAME FASTCALL
// RtlActivateActivationContextUnsafeFast(PRTL_CALLER_ALLOCATED_ACTIVATION_
// CONTEXT_STACK_FRAME_EXTENDED Frame, PVOID Context) (ntdll.lib x86:
// @RtlActivateActivationContextUnsafeFast@8). Measured: no validation of
// Size, Format or the context ("unsafe"); the embedded frame gets
// Previous = the thread's previously active frame (or NULL), the context
// and Flags 0x20; the return value is &Frame->Frame; a NULL context
// activates "no context" (GetCurrentActCtx then reports NULL). The
// activation is pushed on the same stack the kernel32 ActCtx APIs use. The
// reserved Extra1..4 fields, which Windows fills with its own bookkeeping,
// are left alone.
void rtl_activate_activation_context_unsafe_fast(Marshaler& m, RtlStaplesCtx& c) {
    const GuestAddr frame = fastcall_arg(m, 0);
    const GuestAddr context = fastcall_arg(m, 1);
    const FrameLayout& f = m.cpu_is_64bit() ? kFrame64 : kFrame32;
    if (!c.services.push_activation_context) {
        unimplemented_once("RtlActivateActivationContextUnsafeFast", "no activation-context stack wired");
        m.set_return(0);
        return;
    }
    const GuestAddr previous = t_frames.empty() ? 0 : t_frames.back().frame + f.frame;
    if (m.write_ptr(frame + f.previous, previous).is_err()) { fault(m, true, frame + f.previous); return; }
    if (m.write_ptr(frame + f.context, context).is_err()) { fault(m, true, frame + f.context); return; }
    if (m.write_u32(frame + f.flags, kFrameActive).is_err()) { fault(m, true, frame + f.flags); return; }
    const u32 cookie = c.services.push_activation_context(static_cast<u32>(context));
    t_frames.push_back(ActiveFrame{frame, cookie});
    m.set_return(frame + f.frame);
}

// VOID FASTCALL RtlDeactivateActivationContextUnsafeFast(PRTL_CALLER_
// ALLOCATED_ACTIVATION_CONTEXT_STACK_FRAME_EXTENDED Frame) (x86:
// @RtlDeactivateActivationContextUnsafeFast@4). Measured: Flags gains 0x40;
// deactivating a frame below the top deactivates the frames above it too
// and raises nothing; a frame that is not active raises
// STATUS_SXS_MULTIPLE_DEACTIVATION.
void rtl_deactivate_activation_context_unsafe_fast(Marshaler& m, RtlStaplesCtx& c) {
    const GuestAddr frame = fastcall_arg(m, 0);
    const FrameLayout& f = m.cpu_is_64bit() ? kFrame64 : kFrame32;
    const auto it = std::find_if(t_frames.begin(), t_frames.end(),
                                 [frame](const ActiveFrame& a) { return a.frame == frame; });
    if (it == t_frames.end()) {
        if (auto* cpu = m.cpu(); cpu != nullptr) {
            cpu->pending_raise.active = true;
            cpu->pending_raise.from_helper = false;
            cpu->pending_raise.code = kStatusSxsMultipleDeactivation;
            cpu->pending_raise.flags = 0;
            cpu->pending_raise.num_args = 0;
        }
        return;
    }
    const u32 cookie = it->cookie;
    t_frames.erase(it, t_frames.end());
    if (c.services.pop_activation_context) c.services.pop_activation_context(cookie);
    const u32 flags = m.read_u32(frame + f.flags).value_or(kFrameActive);
    if (m.write_u32(frame + f.flags, flags | kFrameDeactivated).is_err()) {
        fault(m, true, frame + f.flags);
    }
}

constexpr u32 kActivationContextBasicInformation = 1;   // winnt.h
constexpr u32 kMaxActivationContextInfoClass = 8;       // winnt.h: one past ...ManifestResourceName (7)

// NTSTATUS RtlQueryInformationActiveActivationContext(ACTIVATION_CONTEXT_INFO_
// CLASS, PVOID Buffer, SIZE_T BufferSize, PSIZE_T ReturnLength): the query of
// QueryActCtxW(QUERY_ACTCTX_FLAG_USE_ACTIVE_ACTCTX) as an NTSTATUS. Measured:
// class 0 or past the last is STATUS_INVALID_PARAMETER_3 with ReturnLength 0;
// basic information is { HANDLE hActCtx; DWORD dwFlags = 0; } (16 / 8 bytes),
// ReturnLength always written, a NULL or short buffer
// STATUS_BUFFER_TOO_SMALL; the last error is never touched. The handle comes
// with a reference, as QueryActCtxW's does. The other classes describe the
// assemblies of a context, which the kernel32 activation contexts do not
// model yet (QueryActCtxW refuses them too).
void rtl_query_information_active_activation_context(Marshaler& m, RtlStaplesCtx& c) {
    const u32 info_class = static_cast<u32>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u64 size = m.cpu_is_64bit() ? m.arg(2) : static_cast<u32>(m.arg(2));
    const GuestAddr returned = m.arg_ptr(3);
    const bool x64 = m.cpu_is_64bit();
    if (info_class == 0 || info_class >= kMaxActivationContextInfoClass) {
        if (returned != 0 && m.write_ptr(returned, 0).is_err()) { fault(m, true, returned); return; }
        m.set_return(kStatusInvalidParameter3);
        return;
    }
    if (info_class != kActivationContextBasicInformation) {
        unimplemented_once("RtlQueryInformationActiveActivationContext",
                           "information classes other than ActivationContextBasicInformation");
        m.set_return(kStatusNotImplemented);
        return;
    }
    const u64 needed = x64 ? 16 : 8;
    if (returned != 0 && m.write_ptr(returned, needed).is_err()) { fault(m, true, returned); return; }
    if (buffer == 0 || size < needed) {
        m.set_return(kStatusBufferTooSmall);
        return;
    }
    const u32 handle = c.services.capture_active_activation_context
                           ? c.services.capture_active_activation_context()
                           : 0;
    if (m.write_ptr(buffer, handle).is_err() || m.write_u32(buffer + (x64 ? 8 : 4), 0).is_err()) {
        if (handle != 0 && c.services.release_activation_context) c.services.release_activation_context(handle);
        fault(m, true, buffer);
        return;
    }
    m.set_return(kStatusSuccess);
}

// VOID RtlReleaseActivationContext(HANDLE): ReleaseActCtx (NULL and
// INVALID_HANDLE_VALUE are no-ops, measured release_done).
void rtl_release_activation_context(Marshaler& m, RtlStaplesCtx& c) {
    const u32 handle = static_cast<u32>(m.arg(0));
    if (handle == 0 || handle == 0xFFFFFFFFu) return;
    if (c.services.release_activation_context) c.services.release_activation_context(handle);
}

// ---------------------------------------------------------------------------
// WNF
// ---------------------------------------------------------------------------

// NTSTATUS RtlSubscribeWnfStateChangeNotification(PWNF_USER_SUBSCRIPTION*,
// WNF_STATE_NAME, WNF_CHANGE_STAMP, PWNF_USER_CALLBACK, PVOID, PCWNF_TYPE_ID,
// ULONG, ULONG) (ntdll.lib x86: @36) and
// RtlUnsubscribeWnfStateChangeNotification(PWNF_USER_SUBSCRIPTION) (@4).
// Windows Notification Facility state names are published by system
// components Vitreo does not have, so there is nothing to deliver; both fail
// as NtSubscribeWnfStateChange does here.
void rtl_subscribe_wnf_state_change_notification(Marshaler& m) {
    unimplemented_once("RtlSubscribeWnfStateChangeNotification",
                       "Windows Notification Facility state names");
    m.set_return(kStatusNotImplemented);
}

void rtl_unsubscribe_wnf_state_change_notification(Marshaler& m) {
    unimplemented_once("RtlUnsubscribeWnfStateChangeNotification",
                       "Windows Notification Facility state names");
    m.set_return(kStatusNotImplemented);
}

constexpr ExportRow<RtlStaplesCtx> kRtlStaplesRows[] = {
    row<RtlStaplesCtx, rtl_get_last_win32_error>("RtlGetLastWin32Error", 0, 0),
    row<RtlStaplesCtx, rtl_set_last_win32_error>("RtlSetLastWin32Error", 0, 4),
    row<RtlStaplesCtx, rtl_compare_memory>("RtlCompareMemory", 0, 12),
    row<RtlStaplesCtx, rtl_query_performance_counter>("RtlQueryPerformanceCounter", 0, 4),
    row<RtlStaplesCtx, rtl_sleep_condition_variable_srw>("RtlSleepConditionVariableSRW", 0, 16),
    row<RtlStaplesCtx, alpc_initialize_message_attribute>("AlpcInitializeMessageAttribute", 0, 16),
    row<RtlStaplesCtx, alpc_get_message_attribute>("AlpcGetMessageAttribute", 0, 8),
    row<RtlStaplesCtx, dbg_prompt>("DbgPrompt", 0, 12),
    row<RtlStaplesCtx, rtl_get_device_family_info_enum>("RtlGetDeviceFamilyInfoEnum", 0, 12),
    row<RtlStaplesCtx, rtl_is_multi_session_sku>("RtlIsMultiSessionSku", 0, 0),
    // __fastcall on x86: both arguments in registers, nothing to pop.
    row<RtlStaplesCtx, rtl_activate_activation_context_unsafe_fast>(
        "RtlActivateActivationContextUnsafeFast", 0, 0),
    row<RtlStaplesCtx, rtl_deactivate_activation_context_unsafe_fast>(
        "RtlDeactivateActivationContextUnsafeFast", 0, 0),
    row<RtlStaplesCtx, rtl_query_information_active_activation_context>(
        "RtlQueryInformationActiveActivationContext", 0, 16),
    row<RtlStaplesCtx, rtl_release_activation_context>("RtlReleaseActivationContext", 0, 4),
    row<RtlStaplesCtx, rtl_subscribe_wnf_state_change_notification>(
        "RtlSubscribeWnfStateChangeNotification", 0, 36),
    row<RtlStaplesCtx, rtl_unsubscribe_wnf_state_change_notification>(
        "RtlUnsubscribeWnfStateChangeNotification", 0, 4),
};

}  // namespace

DllExports make_rtl_staples_exports(NtdllExtManager& mgr, RtlStaplesServices services) {
    DllExports exports;
    auto ctx = std::make_shared<RtlStaplesCtx>(RtlStaplesCtx{&mgr, std::move(services)});
    append_rows(exports, std::span<const ExportRow<RtlStaplesCtx>>(kRtlStaplesRows), ctx);
    append_rows(exports, generic_table_rows(), ctx);
    append_rows(exports, debug_buffer_rows(), ctx);
    append_rows(exports, dos_path_rows(), ctx);
    return exports;
}

}  // namespace vitreo::winapi::ntdll
