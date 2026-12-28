// SPDX-License-Identifier: LGPL-2.1-only

/// @file sync_exports.cpp
/// @brief kernel32 critical-section, mutex, event, wait and Interlocked*
/// exports, and the sync export table (WIN32-020)

#include "winapi/kernel32/synchronization/sync_exports.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "vitreo/filetime.hpp"
#include "winapi/system/ntdll/sync/sync_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/ntdll_switches.hpp"
#include "graphics/common/perf_diag.hpp"
#include "winapi/common/timer_resolution.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "core/sync/ntsync.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "ipc/named_sync.hpp"

#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>
#include <unistd.h>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

namespace {
// Serialize Interlocked* API emulation so read-modify-write operations are
// atomic across concurrently running guest threads.
std::mutex g_interlocked_api_mutex;
} // namespace

// =============================================================================
// Win32 Thunk Implementations
// =============================================================================

void impl_InitializeCriticalSection(Marshaler& m, SyncManager& mgr) {
    GuestAddr cs_addr = m.arg_ptr(0);
    mgr.initialize_critical_section(cs_addr);
}

void impl_InitializeCriticalSectionAndSpinCount(Marshaler& m, SyncManager& mgr) {
    GuestAddr cs_addr = m.arg_ptr(0);
    u32 spin_count    = static_cast<u32>(m.arg(1));
    mgr.initialize_critical_section_and_spin_count(cs_addr, spin_count);
    m.set_return(1);
}

void impl_EnterCriticalSection(Marshaler& m, SyncManager& mgr) {
    GuestAddr cs_addr = m.arg_ptr(0);
    mgr.enter_critical_section(cs_addr);
}

void impl_TryEnterCriticalSection(Marshaler& m, SyncManager& mgr) {
    GuestAddr cs_addr = m.arg_ptr(0);
    bool ok = mgr.try_enter_critical_section(cs_addr);
    m.set_return(ok ? 1u : 0u);
}

void impl_LeaveCriticalSection(Marshaler& m, SyncManager& mgr) {
    GuestAddr cs_addr = m.arg_ptr(0);
    mgr.leave_critical_section(cs_addr);
}

void impl_DeleteCriticalSection(Marshaler& m, SyncManager& mgr) {
    GuestAddr cs_addr = m.arg_ptr(0);
    mgr.delete_critical_section(cs_addr);
}

void impl_OpenMutexW(Marshaler& m, SyncManager& mgr) {
    // HANDLE OpenMutexW(DWORD dwDesiredAccess, BOOL bInheritHandle, LPCWSTR lpName)
    GuestAddr name_ptr = m.arg_ptr(2);
    std::string name;
    if (name_ptr != 0) {
        auto name_result = m.read_wide_string(name_ptr);
        if (name_result.is_ok()) {
            name = name_result.value();
        }
    }
    Handle h = mgr.open_mutex(name, m.arg32(0), m.arg32(1) != 0);
    VITREO_TRACE("[sync] OpenMutexW(name='%s') => 0x%x\n", name.c_str(), h);
    m.set_return(static_cast<u64>(h));
}

void impl_OpenMutexA(Marshaler& m, SyncManager& mgr) {
    // HANDLE OpenMutexA(DWORD dwDesiredAccess, BOOL bInheritHandle, LPCSTR lpName)
    GuestAddr name_ptr = m.arg_ptr(2);
    std::string name;
    if (name_ptr != 0) {
        auto name_result = m.read_ansi_string(name_ptr);
        if (name_result.is_ok()) {
            name = name_result.value();
        }
    }
    Handle h = mgr.open_mutex(name, m.arg32(0), m.arg32(1) != 0);
    VITREO_TRACE("[sync] OpenMutexA(name='%s') => 0x%x\n", name.c_str(), h);
    m.set_return(static_cast<u64>(h));
}

void impl_OpenSemaphoreW(Marshaler& m, SyncManager& mgr) {
    // HANDLE OpenSemaphoreW(DWORD dwDesiredAccess, BOOL bInheritHandle, LPCWSTR lpName)
    GuestAddr name_ptr = m.arg_ptr(2);
    std::string name;
    if (name_ptr != 0) {
        auto name_result = m.read_wide_string(name_ptr);
        if (name_result.is_ok()) {
            name = name_result.value();
        }
    }
    Handle h = mgr.open_semaphore(name, m.arg32(0), m.arg32(1) != 0);
    VITREO_TRACE("[sync] OpenSemaphoreW(name='%s') => 0x%x\n", name.c_str(), h);
    m.set_return(static_cast<u64>(h));
}

void impl_OpenSemaphoreA(Marshaler& m, SyncManager& mgr) {
    // HANDLE OpenSemaphoreA(DWORD dwDesiredAccess, BOOL bInheritHandle, LPCSTR lpName)
    GuestAddr name_ptr = m.arg_ptr(2);
    std::string name;
    if (name_ptr != 0) {
        auto name_result = m.read_ansi_string(name_ptr);
        if (name_result.is_ok()) {
            name = name_result.value();
        }
    }
    Handle h = mgr.open_semaphore(name, m.arg32(0), m.arg32(1) != 0);
    VITREO_TRACE("[sync] OpenSemaphoreA(name='%s') => 0x%x\n", name.c_str(), h);
    m.set_return(static_cast<u64>(h));
}

namespace {
bool capture_sync_security(Marshaler& m,GuestAddr attributes,object_access::Descriptor& out) {
    if(!attributes)return true;
    const GuestAddr descriptor_slot=attributes+(m.cpu_is_64bit()?8:4);
    const auto pointer=m.cpu_is_64bit()?m.read_u64(descriptor_slot).value_or(0):m.read_u32(descriptor_slot).value_or(0);
    if(!pointer)return true;
    const auto revision=m.read_u8(pointer);
    if(revision.is_err()) {set_last_error(error_codes::ERROR_NOACCESS);return false;}
    if(revision.value()!=1) {set_last_error(sync_access::ERROR_UNKNOWN_REVISION);return false;} // Windows sync_security_probe: ERROR_UNKNOWN_REVISION.
    out.supplied=true;
    const auto control=m.read_u16(pointer+2);
    if(control.is_err()){set_last_error(error_codes::ERROR_NOACCESS);return false;}
    const bool relative=(control.value()&sync_access::SE_SELF_RELATIVE)!=0;
    std::array<Byte,40> header{};
    const usize header_size=relative?20u:(m.cpu_is_64bit()?40u:20u);
    if(m.memory().read_bytes(pointer,header.data(),header_size).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);return false;
    }
    auto component=[&](u32 index)->GuestAddr {
        if(relative){const auto offset=m.read_u32(pointer+4+4*index).value_or(0);return offset?pointer+offset:0;}
        const auto slot=pointer+(m.cpu_is_64bit()?8+8*index:4+4*index);
        return m.cpu_is_64bit()?m.read_u64(slot).value_or(0):m.read_u32(slot).value_or(0);
    };
    if(const GuestAddr owner=component(0);owner){
        const auto count=m.read_u8(owner+1);
        if(count.is_err() || count.value()>15){set_last_error(error_codes::ERROR_INVALID_SECURITY_DESCR);return false;}
        out.owner.resize(8+4u*count.value());
        if(m.memory().read_bytes(owner,reinterpret_cast<Byte*>(out.owner.data()),out.owner.size()).is_err() ||
            !object_access::valid_sid(out.owner)){set_last_error(error_codes::ERROR_INVALID_SECURITY_DESCR);return false;}
    }
    if(control.value()&sync_access::SE_SACL_PRESENT){
        if(const GuestAddr sacl=component(2);sacl){
            // Measured (tools/oracle_probe/sync_sacl_label_probe.c): a SACL
            // holding a mandatory label and/or audit ACEs is accepted; audit
            // ACEs have no effect on access. Only the label is kept.
            const auto size=m.read_u16(sacl+2);
            const auto count=m.read_u16(sacl+4);
            if(size.is_err() || count.is_err() || size.value()<8){
                set_last_error(error_codes::ERROR_INVALID_SECURITY_DESCR);return false;
            }
            constexpr u8 SYSTEM_AUDIT_ACE_TYPE=0x2, SYSTEM_ALARM_ACE_TYPE=0x3,
                         SYSTEM_MANDATORY_LABEL_ACE_TYPE=0x11;
            u32 offset=8;
            for(u32 i=0;i<count.value();++i){
                const auto type=m.read_u8(sacl+offset);
                const auto flags=m.read_u8(sacl+offset+1);
                const auto ace_size=m.read_u16(sacl+offset+2);
                if(type.is_err()||flags.is_err()||ace_size.is_err()||ace_size.value()<8||
                    offset+ace_size.value()>size.value()){
                    set_last_error(error_codes::ERROR_INVALID_SECURITY_DESCR);return false;
                }
                if(!(flags.value()&sync_access::INHERIT_ONLY_ACE)){
                    if(type.value()==SYSTEM_MANDATORY_LABEL_ACE_TYPE){
                        // Mask, then the label SID S-1-16-RID.
                        const auto policy=m.read_u32(sacl+offset+4);
                        const auto sub_count=m.read_u8(sacl+offset+9);
                        if(policy.is_err()||sub_count.is_err()||sub_count.value()==0||
                            16u+4u*sub_count.value()>ace_size.value()){
                            set_last_error(error_codes::ERROR_INVALID_SECURITY_DESCR);return false;
                        }
                        const auto rid=m.read_u32(sacl+offset+8+8+4u*(sub_count.value()-1u));
                        if(rid.is_err()){set_last_error(error_codes::ERROR_INVALID_SECURITY_DESCR);return false;}
                        out.has_label=true;out.label_rid=rid.value();out.label_policy=policy.value();
                    } else if(type.value()==SYSTEM_AUDIT_ACE_TYPE || type.value()==SYSTEM_ALARM_ACE_TYPE){
                        out.has_audit=true;
                    } else {
                        out.unsupported_sacl=true;
                    }
                }
                offset+=ace_size.value();
            }
        }
    }
    if(control.value()&sync_access::SE_DACL_PRESENT){
        const GuestAddr dacl=component(3);
        if(!dacl)out.dacl.reset();
        else {
            const auto size=m.read_u16(dacl+2);
            if(size.is_err() || size.value()<8){set_last_error(error_codes::ERROR_INVALID_SECURITY_DESCR);return false;}
            out.dacl.emplace(size.value());
            if(m.memory().read_bytes(dacl,reinterpret_cast<Byte*>(out.dacl->data()),out.dacl->size()).is_err()){
                set_last_error(error_codes::ERROR_NOACCESS);return false;
            }
        }
    }
    return true;
}
SyncManager::SecurityFactory sync_security_factory(Marshaler& m,GuestAddr attributes) {
    return [&m,attributes](object_access::Descriptor& descriptor){return capture_sync_security(m,attributes,descriptor);};
}
void impl_SyncEx(Marshaler& m,SyncManager& mgr,bool mutex,bool wide) {
    const auto attributes=m.arg_ptr(0);const auto name_ptr=m.arg_ptr(1);
    const u32 flags=m.arg32(2);const u32 access=m.arg32(3);
    const u32 valid_flags=mutex?sync_access::CREATE_MUTEX_INITIAL_OWNER:
        sync_access::CREATE_EVENT_MANUAL_RESET|sync_access::CREATE_EVENT_INITIAL_SET;
    if(flags&~valid_flags){set_last_error(error_codes::ERROR_INVALID_PARAMETER);m.set_return(0);return;}
    std::string name;
    if(name_ptr){
        const auto value=wide?m.read_wide_string(name_ptr):m.read_ansi_string(name_ptr);
        if(value.is_err()){set_last_error(error_codes::ERROR_NOACCESS);m.set_return(0);return;}
        name=value.value();
    }
    bool inherit=false;
    if(attributes){
        const auto value=m.read_u32(attributes+(m.cpu_is_64bit()?16:8));
        if(value.is_err()){set_last_error(error_codes::ERROR_NOACCESS);m.set_return(0);return;}
        inherit=value.value()!=0;
    }
    const auto factory=sync_security_factory(m,attributes);
    const Handle h=mutex?mgr.create_mutex((flags&sync_access::CREATE_MUTEX_INITIAL_OWNER)!=0,name,inherit,access,factory):
        mgr.create_event((flags&sync_access::CREATE_EVENT_MANUAL_RESET)!=0,
            (flags&sync_access::CREATE_EVENT_INITIAL_SET)!=0,name,inherit,
            make_sync_trace_context(m,wide?"CreateEventExW":"CreateEventExA",mgr.causal_trace_enabled()),access,factory);
    m.set_return(h);
}
}

void impl_CreateMutexW(Marshaler& m, SyncManager& mgr) {
    bool initial_owner = m.arg(1) != 0;
    GuestAddr name_ptr = m.arg_ptr(2);
    std::string name;
    if (name_ptr != 0) {
        auto name_result = m.read_wide_string(name_ptr);
        if (name_result.is_ok()) {
            name = name_result.value();
        }
    }
    const auto attributes=m.arg_ptr(0);
    const bool inherit=attributes && m.read_u32(attributes+(m.cpu_is_64bit()?16:8)).value_or(0)!=0;
    Handle h = mgr.create_mutex(initial_owner,name,inherit,sync_access::MUTEX_ALL_ACCESS,sync_security_factory(m,attributes));
    m.set_return(static_cast<u64>(h));
}

void impl_CreateMutexA(Marshaler& m, SyncManager& mgr) {
    bool initial_owner = m.arg(1) != 0;
    GuestAddr name_ptr = m.arg_ptr(2);
    std::string name;
    if (name_ptr != 0) {
        auto name_result = m.read_ansi_string(name_ptr);
        if (name_result.is_ok()) {
            name = name_result.value();
        }
    }
    const auto attributes=m.arg_ptr(0);
    const bool inherit=attributes && m.read_u32(attributes+(m.cpu_is_64bit()?16:8)).value_or(0)!=0;
    Handle h = mgr.create_mutex(initial_owner,name,inherit,sync_access::MUTEX_ALL_ACCESS,sync_security_factory(m,attributes));
    VITREO_TRACE("[sync] CreateMutexA(initial_owner=%d, name='%s') -> 0x%x\n",
                 initial_owner, name.c_str(), h);
    m.set_return(static_cast<u64>(h));
}

void impl_ReleaseMutex(Marshaler& m, SyncManager& mgr) {
    Handle handle = static_cast<Handle>(m.arg(0));
    bool ok = mgr.release_mutex(handle);
    m.set_return(ok ? 1u : 0u);
}

void impl_CreateEventW(Marshaler& m, SyncManager& mgr) {
    const GuestAddr security_attributes = m.arg_ptr(0);
    bool manual_reset  = m.arg(1) != 0;
    bool initial_state = m.arg(2) != 0;
    GuestAddr name_ptr = m.arg_ptr(3);
    std::string name;
    if (name_ptr != 0) {
        auto name_result = m.read_wide_string(name_ptr);
        if (name_result.is_ok()) {
            name = name_result.value();
        }
    }
    bool inheritable = false;
    if (security_attributes != 0) {
        const GuestAddr offset = m.cpu_is_64bit() ? 16 : 8;
        auto value = m.read_u32(security_attributes + offset);
        inheritable = value.is_ok() && value.value() != 0;
    }
    const SyncTraceContext trace = make_sync_trace_context(
        m, "CreateEventW", mgr.causal_trace_enabled());
    Handle h = mgr.create_event(
        manual_reset, initial_state, name, inheritable, trace,
        sync_access::EVENT_ALL_ACCESS,sync_security_factory(m,security_attributes));
    if (mgr.causal_trace_enabled(h)) {
        ipc::ipc_log(
            "CreateEventW h=0x%x manual=%d init=%d name='%s' "
            "caller=0x%llx parents=%s",
            static_cast<unsigned>(h), manual_reset ? 1 : 0,
            initial_state ? 1 : 0, name.c_str(),
            static_cast<unsigned long long>(trace.caller),
            format_parent_chain(trace.parents, trace.parent_count).c_str());
    }
    VITREO_TRACE("[sync] CreateEventW(manual=%d, init=%d, name=\"%s\") -> 0x%x\n",
                manual_reset, initial_state, name.c_str(), h);
    m.set_return(static_cast<u64>(h));
}

void impl_CreateEventA(Marshaler& m, SyncManager& mgr) {
    // HANDLE CreateEventA(LPSECURITY_ATTRIBUTES, BOOL bManualReset,
    //                     BOOL bInitialState, LPCSTR lpName)
    const GuestAddr security_attributes = m.arg_ptr(0);
    bool manual_reset  = m.arg(1) != 0;
    bool initial_state = m.arg(2) != 0;
    GuestAddr name_ptr = m.arg_ptr(3);
    std::string name;
    if (name_ptr != 0) {
        auto name_result = m.read_ansi_string(name_ptr, 260);
        if (name_result.is_ok()) {
            name = name_result.value();
        }
    }
    bool inheritable = false;
    if (security_attributes != 0) {
        const GuestAddr offset = m.cpu_is_64bit() ? 16 : 8;
        auto value = m.read_u32(security_attributes + offset);
        inheritable = value.is_ok() && value.value() != 0;
    }
    Handle h = mgr.create_event(
        manual_reset, initial_state, name, inheritable,
        make_sync_trace_context(
            m, "CreateEventA", mgr.causal_trace_enabled()),
        sync_access::EVENT_ALL_ACCESS,sync_security_factory(m,security_attributes));
    VITREO_TRACE( "[sync] CreateEventA(manual=%d, init=%d, name=\"%s\") -> 0x%x\n",
                manual_reset, initial_state, name.c_str(), h);
    m.set_return(static_cast<u64>(h));
}

void impl_CreateEventExW(Marshaler& m, SyncManager& mgr) {
    impl_SyncEx(m,mgr,false,true);
}

void impl_OpenEventW(Marshaler& m, SyncManager& mgr) {
    const u32 desired_access = static_cast<u32>(m.arg(0));
    const bool inheritable = m.arg(1) != 0;
    const GuestAddr name_ptr = m.arg_ptr(2);
    if (name_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    std::string name;
    if (name_ptr != 0) {
        auto result = m.read_wide_string(name_ptr);
        if (result.is_ok()) name = result.value();
    }
    const Handle h = mgr.open_event(desired_access, name, inheritable);
    VITREO_TRACE("[sync] OpenEventW(access=0x%x, inherit=%d, name=\"%s\") -> 0x%x\n",
                 desired_access, inheritable, name.c_str(), h);
    m.set_return(static_cast<u64>(h));
}

void impl_OpenEventA(Marshaler& m, SyncManager& mgr) {
    const u32 desired_access = static_cast<u32>(m.arg(0));
    const bool inheritable = m.arg(1) != 0;
    const GuestAddr name_ptr = m.arg_ptr(2);
    if (name_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    std::string name;
    if (name_ptr != 0) {
        auto result = m.read_ansi_string(name_ptr, 260);
        if (result.is_ok()) name = result.value();
    }
    const Handle h = mgr.open_event(desired_access, name, inheritable);
    VITREO_TRACE("[sync] OpenEventA(access=0x%x, inherit=%d, name=\"%s\") -> 0x%x\n",
                 desired_access, inheritable, name.c_str(), h);
    m.set_return(static_cast<u64>(h));
}

SyncManager::SecurityFactory sync_security_attributes_factory(Marshaler& m, GuestAddr attributes) {
    return sync_security_factory(m, attributes);
}

void impl_SetEvent(Marshaler& m, SyncManager& mgr) {
    // BOOL SetEvent(HANDLE hEvent) -- Learn: nonzero on success; on failure
    // zero and GetLastError (typically ERROR_INVALID_HANDLE).
    Handle handle = static_cast<Handle>(m.arg(0));
    bool ok = mgr.set_event(
        handle, make_sync_trace_context(
                    m, "SetEvent", mgr.causal_trace_enabled(handle)));
    if (!ok) {
        ipc::ipc_log("SetEvent FAIL h=0x%x gle=%u",
                     static_cast<unsigned>(handle),
                     error_codes::ERROR_INVALID_HANDLE);
    }
    // SetEvent never blocks the caller. Waiters are separate host threads
    // woken by the signal itself; a timed sleep here is coalesced by macOS to
    // tens of milliseconds and stalls whatever lock the caller holds.
    VITREO_TRACE("[sync] SetEvent(0x%x) -> %s\n", handle, ok ? "TRUE" : "FALSE");
    m.set_return(ok ? 1u : 0u);
}

void impl_ResetEvent(Marshaler& m, SyncManager& mgr) {
    // BOOL ResetEvent(HANDLE hEvent) -- Learn: nonzero on success; on failure
    // zero and GetLastError (ERROR_INVALID_HANDLE / ERROR_ACCESS_DENIED).
    Handle handle = static_cast<Handle>(m.arg(0));
    bool ok = mgr.reset_event(
        handle, make_sync_trace_context(
                    m, "ResetEvent", mgr.causal_trace_enabled()));
    if (!ok && get_last_error() == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
    }
    m.set_return(ok ? 1u : 0u);
}

void impl_PulseEvent(Marshaler& m, SyncManager& mgr) {
    // BOOL PulseEvent(HANDLE hEvent) -- Learn: signals the event, releases the
    // threads already waiting on it, then resets it to non-signalled in one
    // step. A thread that was not yet waiting misses the pulse, which is why
    // Microsoft documents the call as unreliable; it is still what a caller
    // gets, so set-then-reset reproduces both the release and the miss.
    //
    // Implementing it matters beyond the semantics: the generic missing-export
    // stub pops 0 stdcall bytes, so an unimplemented PulseEvent left this
    // call's 4 argument bytes on the guest stack and the caller returned to a
    // garbage address.
    Handle handle = static_cast<Handle>(m.arg(0));
    bool ok = mgr.pulse_event(
        handle, make_sync_trace_context(
                    m, "PulseEvent", mgr.causal_trace_enabled()));
    VITREO_TRACE("[sync] PulseEvent(0x%x) -> %s\n", handle,
                 ok ? "TRUE" : "FALSE");
    m.set_return(ok ? 1u : 0u);
}

void impl_WaitForSingleObject(Marshaler& m, SyncManager& mgr) {
    Handle handle    = static_cast<Handle>(m.arg(0));
    u32 milliseconds = static_cast<u32>(m.arg(1));
    // Pair VITREO_THREAD_DIAG's CreateThread records with the first blocking
    // wait reached by each guest thread. This is intentionally bounded and
    // opt-in: it makes a stuck worker's guest caller address and handle
    // observable without enabling the prohibitively noisy full instruction
    // trace. Include the handle in the de-duplication key because one caller
    // waits on many distinct events.
    static const bool thread_diag_enabled = [] {
        const char* value = std::getenv("VITREO_THREAD_DIAG");
        return value && value[0] != '\0' && value[0] != '0';
    }();
    if (thread_diag_enabled && milliseconds == INFINITE_WAIT && m.has_cpu()) {
            struct WaitDiagKey {
                u32 tid;
                Handle handle;
                u64 caller;

                bool operator==(const WaitDiagKey&) const = default;
            };
            static std::mutex s_wait_diag_mu;
            static std::vector<WaitDiagKey> s_wait_diag_seen;
            auto* cpu = m.cpu();
            u64 caller = 0;
            if (cpu->is_64bit()) {
                auto read = m.memory().read_u64(
                    static_cast<GuestAddr>(cpu->gpr.rsp));
                if (read.is_ok()) caller = read.value();
            } else {
                auto read = m.memory().read_u32(
                    static_cast<GuestAddr>(cpu->sp()));
                if (read.is_ok()) caller = read.value();
            }
            const u32 tid = ThreadManager::get_current_thread_id_static();
            const WaitDiagKey key{tid, handle, caller};
            std::lock_guard<std::mutex> lock(s_wait_diag_mu);
            if (s_wait_diag_seen.size() < 128 &&
                std::find(s_wait_diag_seen.begin(),
                          s_wait_diag_seen.end(),
                          key) == s_wait_diag_seen.end()) {
                s_wait_diag_seen.push_back(key);
                std::fprintf(
                    stderr,
                    "[thread-diag] pid=%d wait self=%u handle=0x%x "
                    "caller_ret=0x%llx rip=0x%llx ms=INFINITE\n",
                    static_cast<int>(::getpid()), tid,
                    static_cast<unsigned>(handle),
                    static_cast<unsigned long long>(caller),
                    static_cast<unsigned long long>(cpu->rip));
            }
    }
    const SyncTraceContext trace = make_sync_trace_context(
        m, "WaitForSingleObject", mgr.causal_trace_enabled(handle));
    // The synchronization backend measures only time actually parked. This
    // keeps always-on phase accounting without clocking immediately satisfied
    // waits. Explicit profiling still measures the complete API call.
    const bool profile_wait = g_wait_profile.enabled ||
                              diagnostics::perf_window_active();
    const auto t0 = profile_wait ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
    u64 blocked_ns = 0;
    u32 ret = mgr.wait_for_single_object(
        handle, milliseconds, trace, &blocked_ns);
    diagnostics::phase_add_wfso_wall(blocked_ns);
    log_long_wait("WaitForSingleObject", handle, milliseconds, blocked_ns,
                  trace.caller);
    u64 ns = blocked_ns;
    if (profile_wait) {
        const auto t1 = std::chrono::steady_clock::now();
        ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                .count());
    }
    if (g_wait_profile.enabled || diagnostics::perf_window_active()) {
        if (g_wait_profile.enabled) {
            auto& s = g_wait_profile.get(static_cast<u32>(handle));
            s.count.fetch_add(1, std::memory_order_relaxed);
            s.total_ns.fetch_add(ns, std::memory_order_relaxed);
            if (milliseconds == 0) s.zero_ms_count.fetch_add(1, std::memory_order_relaxed);
            if (ret == WAIT_TIMEOUT) s.timeout_count.fetch_add(1, std::memory_order_relaxed);
            g_wait_profile.maybe_dump();
        }
        diagnostics::perf_add_wait(
            diagnostics::PerfWaitKind::WaitForSingleObject, ns);
    }
    VITREO_TRACE("[sync] WaitForSingleObject(0x%x, %u) -> 0x%x\n", handle, milliseconds, ret);
    m.set_return(static_cast<u64>(ret));
}

void impl_SignalObjectAndWait(Marshaler& m, SyncManager& mgr) {
    // DWORD SignalObjectAndWait(HANDLE hObjectToSignal, HANDLE hObjectToWaitOn,
    //                           DWORD dwMilliseconds, BOOL bAlertable)
    const Handle signal = static_cast<Handle>(m.arg(0));
    const Handle wait = static_cast<Handle>(m.arg(1));
    const u32 milliseconds = static_cast<u32>(m.arg(2));
    const bool alertable = m.arg32(3) != 0;
    const bool time_wait = diagnostics::perf_window_active();
    const auto t0 = time_wait ? std::chrono::steady_clock::now()
                              : std::chrono::steady_clock::time_point{};
    const u32 ret =
        mgr.signal_object_and_wait(signal, wait, milliseconds, alertable);
    if (time_wait) {
        const u64 ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0)
                .count());
        diagnostics::perf_add_wait(
            diagnostics::PerfWaitKind::SignalObjectAndWait, ns);
    }
    VITREO_TRACE(
        "[sync] SignalObjectAndWait(signal=0x%x wait=0x%x ms=%u alert=%u) "
        "-> 0x%x\n",
        signal, wait, milliseconds, alertable ? 1u : 0u, ret);
    m.set_return(static_cast<u64>(ret));
}

namespace {

[[nodiscard]] bool read_wait_handle_array(Marshaler& m, u32 count,
                                          GuestAddr handles_ptr,
                                          std::vector<Handle>& handles_vec) {
    // Both a zero count and one past MAXIMUM_WAIT_OBJECTS are
    // ERROR_INVALID_PARAMETER on Windows. WAIT_FAILED without an error code
    // leaves the guest reading whatever the previous call happened to set.
    if (count == 0 || count > 64) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    const u32 handle_stride = m.cpu_is_64bit() ? 8u : 4u;
    handles_vec.resize(count);
    for (u32 i = 0; i < count; ++i) {
        const auto handle_addr =
            static_cast<GuestAddr>(handles_ptr) + i * handle_stride;
        const auto h_result = m.cpu_is_64bit()
            ? m.memory().read_u64(handle_addr)
            : m.memory().read_u32(handle_addr).map(
                  [](u32 v) { return static_cast<u64>(v); });
        if (h_result.is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            return false;
        }
        handles_vec[i] = static_cast<Handle>(h_result.value());
    }
    return true;
}

} // namespace

void impl_WaitForMultipleObjects(Marshaler& m, SyncManager& mgr) {
    const u32 count = static_cast<u32>(m.arg(0));
    const GuestAddr handles_ptr = m.arg_ptr(1);
    const bool wait_all = m.arg(2) != 0;
    const u32 milliseconds = static_cast<u32>(m.arg(3));

    std::vector<Handle> handles_vec;
    if (!read_wait_handle_array(m, count, handles_ptr, handles_vec)) {
        m.set_return(static_cast<u64>(WAIT_FAILED));
        return;
    }

    const bool time_wait = diagnostics::perf_window_active();
    const auto t0 = std::chrono::steady_clock::now();
    const u32 ret = mgr.wait_for_multiple_objects(
        count, handles_vec.data(), wait_all, milliseconds);
    const u64 ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - t0)
            .count());
    log_long_wait("WaitForMultipleObjects", handles_vec.empty() ? 0 : handles_vec[0],
                  milliseconds, ns, make_sync_trace_context(m, "WFMO", false).caller);
    if (time_wait) {
        diagnostics::perf_add_wait(
            diagnostics::PerfWaitKind::WaitForMultipleObjects, ns);
    }
    m.set_return(static_cast<u64>(ret));
}

void impl_WaitForMultipleObjectsEx(Marshaler& m, SyncManager& mgr) {
    // DWORD WaitForMultipleObjectsEx(DWORD nCount, const HANDLE* lpHandles,
    //   BOOL bWaitAll, DWORD dwMilliseconds, BOOL bAlertable)
    // Learn: bAlertable TRUE → pending user APCs return WAIT_IO_COMPLETION.
    const u32 count = static_cast<u32>(m.arg(0));
    const GuestAddr handles_ptr = m.arg_ptr(1);
    const bool wait_all = m.arg32(2) != 0;
    const u32 milliseconds = static_cast<u32>(m.arg(3));
    // BOOL in the x64 stack slot [RSP+0x28]: only the low dword is defined.
    const bool alertable = m.arg32(4) != 0;

    std::vector<Handle> handles_vec;
    if (!read_wait_handle_array(m, count, handles_ptr, handles_vec)) {
        m.set_return(static_cast<u64>(WAIT_FAILED));
        return;
    }

    if (alertable && mgr.try_drain_alertable_apcs()) {
        m.set_return(static_cast<u64>(WAIT_IO_COMPLETION));
        return;
    }

    if (!alertable) {
        const bool time_wait = diagnostics::perf_window_active();
        const auto t0 = time_wait ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
        const u32 ret = mgr.wait_for_multiple_objects(
            count, handles_vec.data(), wait_all, milliseconds);
        if (time_wait) {
            const u64 ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count());
            diagnostics::perf_add_wait(
                diagnostics::PerfWaitKind::WaitForMultipleObjects, ns);
        }
        m.set_return(static_cast<u64>(ret));
        return;
    }

    m.set_return(static_cast<u64>(mgr.wait_for_multiple_objects_alertable(
        count, handles_vec.data(), wait_all, milliseconds)));
}

// =============================================================================
// Export Table Factory
// =============================================================================

namespace {

void sync_CreateEventExA(Marshaler& m, SyncManager& mgr) {
    impl_SyncEx(m,mgr,false,false);
}

void sync_CreateMutexExA(Marshaler& m, SyncManager& mgr) {
    impl_SyncEx(m,mgr,true,false);
}

void sync_CreateMutexExW(Marshaler& m, SyncManager& mgr) {
    impl_SyncEx(m,mgr,true,true);
}

void sync_InterlockedExchange(Marshaler& m) {
    // LONG InterlockedExchange(LONG volatile *Target, LONG Value)
    GuestAddr target = m.arg_ptr(0);
    u32 value = static_cast<u32>(m.arg(1));
    // Lock-free fast path: atomic xchg directly on host memory.
    if (auto* hp = m.memory().host_ptr_mut(target, 4)) {
        auto* p = reinterpret_cast<u32*>(hp);
        u32 old_value = __atomic_exchange_n(p, value, __ATOMIC_SEQ_CST);
        m.set_return(old_value);
        return;
    }
    // Fallback for non-contiguous mappings (rare).
    std::lock_guard<std::mutex> lock(g_interlocked_api_mutex);
    auto old_result = m.read_u32(target);
    u32 old_value = old_result.is_ok() ? old_result.value() : 0;
    (void)m.write_u32(target, value);
    m.set_return(old_value);
}

void sync_InterlockedCompareExchange(Marshaler& m) {
    // LONG InterlockedCompareExchange(
    //     LONG volatile *Destination, LONG Exchange, LONG Comperand)
    // Returns the original *Destination. Swaps in Exchange iff
    // *Destination == Comperand.
    GuestAddr dest = m.arg_ptr(0);
    u32 exchange = static_cast<u32>(m.arg(1));
    u32 comperand = static_cast<u32>(m.arg(2));
    if (auto* hp = m.memory().host_ptr_mut(dest, 4)) {
        auto* p = reinterpret_cast<u32*>(hp);
        u32 expected = comperand;
        (void)__atomic_compare_exchange_n(
            p, &expected, exchange,
            /*weak=*/false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        m.set_return(expected);
        return;
    }
    std::lock_guard<std::mutex> lock(g_interlocked_api_mutex);
    auto old_result = m.read_u32(dest);
    u32 old_value = old_result.is_ok() ? old_result.value() : 0;
    if (old_value == comperand) {
        (void)m.write_u32(dest, exchange);
    }
    m.set_return(old_value);
}

void sync_InterlockedIncrement(Marshaler& m) {
    // LONG InterlockedIncrement(LONG volatile *Addend) -> new value
    GuestAddr target = m.arg_ptr(0);
    if (auto* hp = m.memory().host_ptr_mut(target, 4)) {
        auto* p = reinterpret_cast<u32*>(hp);
        u32 new_value = __atomic_add_fetch(p, 1u, __ATOMIC_SEQ_CST);
        m.set_return(new_value);
        return;
    }
    std::lock_guard<std::mutex> lock(g_interlocked_api_mutex);
    auto old_result = m.read_u32(target);
    u32 new_value = (old_result.is_ok() ? old_result.value() : 0) + 1;
    (void)m.write_u32(target, new_value);
    m.set_return(new_value);
}

void sync_InterlockedDecrement(Marshaler& m) {
    // LONG InterlockedDecrement(LONG volatile *Addend) -> new value
    GuestAddr target = m.arg_ptr(0);
    if (auto* hp = m.memory().host_ptr_mut(target, 4)) {
        auto* p = reinterpret_cast<u32*>(hp);
        u32 new_value = __atomic_sub_fetch(p, 1u, __ATOMIC_SEQ_CST);
        m.set_return(new_value);
        return;
    }
    std::lock_guard<std::mutex> lock(g_interlocked_api_mutex);
    auto old_result = m.read_u32(target);
    u32 new_value = (old_result.is_ok() ? old_result.value() : 0) - 1;
    (void)m.write_u32(target, new_value);
    m.set_return(new_value);
}

// Critical-section exports are owned by CriticalSectionManager, which
// maintains the Windows-visible RTL_CRITICAL_SECTION layout. Registering
// host-only duplicates here silently shadowed that implementation.
constexpr ExportRow<SyncManager> kSyncExports[] = {
    row<SyncManager, impl_CreateMutexW>("CreateMutexW", 7, 12),
    row<SyncManager, impl_CreateMutexA>("CreateMutexA", 0, 12),
    row<SyncManager, impl_ReleaseMutex>("ReleaseMutex", 8, 4),
    row<SyncManager, impl_CreateEventW>("CreateEventW", 9, 16),
    row<SyncManager, impl_CreateEventA>("CreateEventA", 0, 16),
    row<SyncManager, sync_CreateEventExA>("CreateEventExA", 0, 16),
    row<SyncManager, sync_CreateMutexExA>("CreateMutexExA", 0, 16),
    row<SyncManager, sync_CreateMutexExW>("CreateMutexExW", 0, 16),
    row<SyncManager, impl_CreateEventExW>("CreateEventExW", 0, 16),
    row<SyncManager, impl_OpenEventW>("OpenEventW", 0, 12),
    row<SyncManager, impl_OpenEventA>("OpenEventA", 0, 12),
    row<SyncManager, impl_SetEvent>("SetEvent", 10, 4),
    row<SyncManager, impl_ResetEvent>("ResetEvent", 11, 4),
    row<SyncManager, impl_PulseEvent>("PulseEvent", 0, 4),
    row<SyncManager, impl_WaitForSingleObject>("WaitForSingleObject", 12, 8),
    row<SyncManager, impl_SignalObjectAndWait>("SignalObjectAndWait", 0, 16),
    row<SyncManager, impl_WaitForMultipleObjects>("WaitForMultipleObjects", 13, 16),
    row<SyncManager, impl_WaitForMultipleObjectsEx>("WaitForMultipleObjectsEx", 0, 20),
    row<SyncManager, impl_Sleep>("Sleep", 14, 4),
    row<SyncManager, impl_SleepEx>("SleepEx", 15, 8),

    // Waitable timers -- stubbed via the event machinery.
    row<SyncManager, impl_CreateWaitableTimerW>("CreateWaitableTimerW", 0, 12),
    row<SyncManager, impl_CreateWaitableTimerA>("CreateWaitableTimerA", 0, 12),
    row<SyncManager, impl_CreateWaitableTimerExW>("CreateWaitableTimerExW", 0, 16),
    row<SyncManager, impl_CreateWaitableTimerExA>("CreateWaitableTimerExA", 0, 16),
    row<SyncManager, impl_SetWaitableTimer>("SetWaitableTimer", 0, 24),
    row<SyncManager, impl_SetWaitableTimerEx>("SetWaitableTimerEx", 0, 28),
    row<SyncManager, impl_CancelWaitableTimer>("CancelWaitableTimer", 0, 4),

    // WaitOnAddress / WakeByAddress* (Win8+; api-ms-win-core-synch).
    row<SyncManager, impl_WaitOnAddress>("WaitOnAddress", 0, 16),
    row<SyncManager, impl_WakeByAddressSingle>("WakeByAddressSingle", 0, 4),
    row<SyncManager, impl_WakeByAddressAll>("WakeByAddressAll", 0, 4),

    // OpenMutexW (3 args, stdcall_bytes=12)
    row<SyncManager, impl_OpenMutexW>("OpenMutexW", 0, 12),
    // OpenMutexA (3 args, stdcall_bytes=12)
    row<SyncManager, impl_OpenMutexA>("OpenMutexA", 0, 12),
    // OpenSemaphoreW (3 args, stdcall_bytes=12)
    row<SyncManager, impl_OpenSemaphoreW>("OpenSemaphoreW", 0, 12),
    // OpenSemaphoreA (3 args, stdcall_bytes=12)
    row<SyncManager, impl_OpenSemaphoreA>("OpenSemaphoreA", 0, 12),

    // InterlockedExchange (2 args, stdcall_bytes=8)
    row<SyncManager, sync_InterlockedExchange>("InterlockedExchange", 0, 8),
    // InterlockedCompareExchange (3 args, stdcall_bytes=12)
    row<SyncManager, sync_InterlockedCompareExchange>("InterlockedCompareExchange", 0, 12),
    // InterlockedIncrement (1 arg, stdcall_bytes=4)
    row<SyncManager, sync_InterlockedIncrement>("InterlockedIncrement", 0, 4),
    // InterlockedDecrement (1 arg, stdcall_bytes=4)
    row<SyncManager, sync_InterlockedDecrement>("InterlockedDecrement", 0, 4),
};

} // namespace

DllExports create_sync_thunks(SyncManager& mgr) {
    DllExports exports;
    exports.entries.reserve(34);

    append_rows(exports, kSyncExports, mgr);

    return exports;
}

} // namespace vitreo::winapi::kernel32
