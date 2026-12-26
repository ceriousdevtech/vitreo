// SPDX-License-Identifier: LGPL-2.1-only

/// @file io_completion_port.cpp
/// @brief I/O completion ports and the completion of overlapped and NT file I/O.
///
/// CreateIoCompletionPort, PostQueuedCompletionStatus,
/// GetQueuedCompletionStatus(Ex) and SetFileCompletionNotificationModes, with
/// complete_overlapped_file_io / complete_nt_io / enqueue_completion_packet,
/// which finish a request and post its packet.
///
/// Uses iocp_diag_log, the VITREO_IOCP_DIAG tracer declared in
/// kernel32_ext_internal.hpp, which timestamps each line and locks stderr so
/// completions arriving on several threads stay readable.

#include "winapi/kernel32/synchronization/io_event_contract.generated.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/kernel32/kernel32_switches.hpp"
#include "winapi/system/ntdll/object/synthetic_handle_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/sync/ntsync.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "ipc/process_handle.hpp"

#include <chrono>
#include <mutex>
#include <cstring>
#include <string>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

void Kernel32ExtManager::complete_overlapped_file_io(
    Handle file_handle, u32 bytes_transferred, GuestAddr overlapped,
    bool is_64bit, u32 nt_status, u32 win_error,
    bool completed_synchronously) {
    if (overlapped == 0) return;

    const GuestAddr internal_high = overlapped + (is_64bit ? 8u : 4u);
    const GuestAddr event_field = overlapped + (is_64bit ? 24u : 16u);
    // The final Internal value publishes completion to polling guests. Read
    // every guest input and write the count before making that status visible.
    u64 event_value=0;bool event_prepared=false;std::shared_ptr<SyncEvent> event_reference;
    auto hid_route=hid_completion_route(file_handle,false);
    std::shared_ptr<CompletionPort> port;
    u32 port_handle = 0;
    u64 completion_key = 0;
    u8 modes = 0;
    std::shared_ptr<HidCompletionSignal> hid_signal;bool hid_synchronous=false;
    bool association_found = false;
    {
        std::lock_guard<std::mutex> lock(m_iocp_registry_mutex);
        if (auto pending = m_pending_file_completions.find(overlapped);
            pending != m_pending_file_completions.end()) {
            association_found = true;
            event_prepared=pending->second.event_prepared;event_value=pending->second.event_value;event_reference=pending->second.event_reference;
            hid_signal=pending->second.hid_signal;hid_synchronous=pending->second.hid_synchronous;
            port = pending->second.port;
            port_handle = pending->second.port_handle;
            completion_key = pending->second.completion_key;
            modes = pending->second.modes;
            m_pending_file_completions.erase(pending);
        } else if(hid_route) {
            hid_signal=hid_route->hid_signal;hid_synchronous=hid_route->hid_synchronous;
            port=hid_route->port;port_handle=hid_route->port_handle;
            completion_key=hid_route->completion_key;modes=hid_route->modes;association_found=bool(port);
        } else {
            if (auto mode = m_file_completion_modes.find(file_handle);
                mode != m_file_completion_modes.end()) {
                modes = mode->second;
            }
            if (auto association = m_iocp_file_associations.find(file_handle);
                association != m_iocp_file_associations.end()) {
                association_found = true;
                port_handle = association->second.port_handle;
                completion_key = association->second.completion_key;
                if (auto found = m_iocp_ports.find(association->second.port_handle);
                    found != m_iocp_ports.end()) {
                    port = found->second;
                }
            }
        }
    }
    if(!event_prepared) event_value=is_64bit ? m_memory.read_u64(event_field).value_or(0) : m_memory.read_u32(event_field).value_or(0);
    record_completion_trace(
        OverlappedIoTraceStage::CompletionPrepared, file_handle, overlapped,
        bytes_transferred, port_handle, completion_key, event_value, modes,
        association_found, nt_status, win_error);

    static const bool input_diag=[] {const char* p=std::getenv("VITREO_INPUT_DIAG");return p && *p && *p!='0';}();
    auto log_hid_completion=[&](const char* phase,int set_result) {
        if(!hid_signal || !input_diag) return;
        static std::atomic<unsigned> logged{0};if(logged.fetch_add(1)>=96) return;
        bool manual=false,signaled=false;const bool queried=event_reference && event_reference->query_for_io(manual,signaled);
        const auto file_state=ntsync::global().snapshot(hid_signal->native_id());
        std::fprintf(stderr,"[input-delivery] HID complete phase=%s file=0x%x ov=0x%llx status=0x%x error=%u bytes=%u event=0x%llx prepared=%u ref=%p set=%d queried=%u manual=%u signaled=%u file_signaled=%u modes=0x%x port=0x%x\n",
            phase,file_handle,static_cast<unsigned long long>(overlapped),nt_status,win_error,bytes_transferred,static_cast<unsigned long long>(event_value),
            unsigned(event_prepared),static_cast<void*>(event_reference.get()),set_result,unsigned(queried),unsigned(manual),unsigned(signaled),
            unsigned(file_state && file_state->signaled),modes,port_handle);
    };

    // FILE_SKIP_COMPLETION_PORT_ON_SUCCESS only suppresses packets for I/O that
    // completed inline (ReadFile/WriteFile returned TRUE). Async completions
    // that previously returned ERROR_IO_PENDING must still reach the port.
    // The low bit of hEvent still suppresses the packet for any completion,
    // matching Windows.
    constexpr u8 FILE_SKIP_COMPLETION_PORT_ON_SUCCESS = 0x01;
    const bool skip_completion_port =
        !port ||
        (event_value & 1u) != 0 ||
        (completed_synchronously &&
         (modes & FILE_SKIP_COMPLETION_PORT_ON_SUCCESS) != 0);
    // An asynchronous completion that goes to a port and names no hEvent
    // leaves Internal at STATUS_PENDING until its packet is dequeued; the
    // dequeuing thread writes the status block before GetQueuedCompletionStatus
    // returns (pipe_cancel_close_probe, port cases: the packet is queued while
    // Internal is still 0x103). A caller that closes the handle and frees the
    // OVERLAPPED without draining the port is never written to.
    const bool defer_status =
        !skip_completion_port && event_value == 0 && !completed_synchronously;
    if (defer_status) {
        std::atomic_thread_fence(std::memory_order_release);
    } else {
    const auto count_write = is_64bit
        ? m_memory.write_u64(internal_high, bytes_transferred)
        : m_memory.write_u32(internal_high, bytes_transferred);
    if(count_write.is_err()) {
        log_hid_completion("count-failed",-1);
        VITREO_TRACE("[iocp] completion file=0x%x has invalid OVERLAPPED=0x%llx\n",
                     file_handle,static_cast<unsigned long long>(overlapped));return;
    }
    std::atomic_thread_fence(std::memory_order_release);
    const auto status_write = is_64bit
        ? m_memory.write_u64(overlapped, nt_status)
        : m_memory.write_u32(overlapped, nt_status);
    if(status_write.is_err()) {
        log_hid_completion("status-failed",-1);
        VITREO_TRACE("[iocp] completion file=0x%x has invalid OVERLAPPED=0x%llx\n",
                     file_handle,static_cast<unsigned long long>(overlapped));return;
    }
    }
    // No guest memory access below this publication point: a polling caller
    // may already have observed completion and released OVERLAPPED.

    // Publish the file object's completion after Internal is final and before
    // event/IOCP notification can permit the guest to release OVERLAPPED.
    if(hid_signal && (modes & hid_sdk::kFILE_SKIP_SET_EVENT_ON_HANDLE)==0 && (!event_value || hid_synchronous)) hid_signal->signal();

    {
        // Internal/InternalHigh are final: wake GetOverlappedResult calls
        // that wait on the file object (hEvent NULL).
        std::lock_guard done_lock(m_overlapped_done_mutex);
    }
    m_overlapped_done_cv.notify_all();

    // FILE_SKIP_SET_EVENT_ON_HANDLE only stops the I/O manager signalling the
    // file object itself; "if an explicit event is provided for the request,
    // it is still signaled" (Learn, SetFileCompletionNotificationModes).
    // Skipping OVERLAPPED.hEvent here left libuv-style waiters on hEvent|1
    // blocked forever.
    int event_set=-1;
    if(event_prepared) {
        if(event_reference) event_set=event_reference->signal_for_io() ? 1:0;
    } else if (event_value != 0 && m_sync_manager) {
        event_set=m_sync_manager->set_event(static_cast<Handle>(event_value & ~u64{1})) ? 1:0;
    }
    log_hid_completion("notified",event_set);

    if (skip_completion_port) {
        VITREO_TRACE("[iocp] completed file=0x%x bytes=%u ovlp=0x%llx event=0x%llx "
                     "sync=%u modes=0x%x (no port packet)\n",
                     file_handle, bytes_transferred,
                     static_cast<unsigned long long>(overlapped),
                     static_cast<unsigned long long>(event_value),
                     completed_synchronously ? 1u : 0u, modes);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(port->mutex);
        port->queue.push_back(
            {bytes_transferred, completion_key, overlapped,
             nt_status, win_error, defer_status, is_64bit});
    }
    port->cv.notify_one();
    record_completion_trace(
        OverlappedIoTraceStage::PacketQueued, file_handle, overlapped,
        bytes_transferred, port_handle, completion_key, event_value, modes,
        association_found, nt_status, win_error);
    VITREO_TRACE("[iocp] completed file=0x%x bytes=%u key=0x%llx ovlp=0x%llx -> queued\n",
                 file_handle, bytes_transferred,
                 static_cast<unsigned long long>(completion_key),
                 static_cast<unsigned long long>(overlapped));
}

void Kernel32ExtManager::publish_deferred_status(const CompletionEntry& entry) {
    if (!entry.deferred_status || entry.overlapped == 0) return;
    const GuestAddr internal_high = entry.overlapped + (entry.is_64bit ? 8u : 4u);
    if (entry.is_64bit) {
        (void)m_memory.write_u64(internal_high, entry.bytes_transferred);
        (void)m_memory.write_u64(entry.overlapped, entry.nt_status);
    } else {
        (void)m_memory.write_u32(internal_high, entry.bytes_transferred);
        (void)m_memory.write_u32(entry.overlapped, entry.nt_status);
    }
}

void Kernel32ExtManager::complete_nt_io(
    Handle file_handle, GuestAddr apc_context, Handle event,
    GuestAddr apc_routine, GuestAddr io_status_block, u32 issuing_tid,
    u32 bytes_transferred, u32 nt_status, u32 win_error, bool synchronous) {
    {
        // The status block is final: wake GetOverlappedResult waiters.
        std::lock_guard done_lock(m_overlapped_done_mutex);
    }
    m_overlapped_done_cv.notify_all();

    if (event != NULL_HANDLE && m_sync_manager) {
        (void)m_sync_manager->set_event(event);
    }
    // An APC routine is the request's notification; the I/O manager posts no
    // completion packet for it.
    if (apc_routine != 0) {
        if (m_thread_manager) {
            (void)m_thread_manager->queue_nt_io_apc_to(issuing_tid, apc_routine, apc_context,
                                                       io_status_block);
        }
        return;
    }

    const bool failed = (nt_status & 0xC0000000u) == 0xC0000000u;  // NT_ERROR
    const bool succeeded = (nt_status & 0x80000000u) == 0;         // NT_SUCCESS
    std::shared_ptr<CompletionPort> port;
    u64 completion_key = 0;
    u8 modes = 0;
    {
        std::lock_guard<std::mutex> lock(m_iocp_registry_mutex);
        if (auto mode = m_file_completion_modes.find(file_handle); mode != m_file_completion_modes.end()) {
            modes = mode->second;
        }
        if (auto association = m_iocp_file_associations.find(file_handle);
            association != m_iocp_file_associations.end()) {
            completion_key = association->second.completion_key;
            if (auto found = m_iocp_ports.find(association->second.port_handle); found != m_iocp_ports.end()) {
                port = found->second;
            }
        }
    }
    constexpr u8 FILE_SKIP_COMPLETION_PORT_ON_SUCCESS = 0x01;
    if (!port || (synchronous && failed) ||
        (synchronous && succeeded && (modes & FILE_SKIP_COMPLETION_PORT_ON_SUCCESS) != 0)) {
        VITREO_TRACE("[iocp] nt request file=0x%x status=0x%x bytes=%u sync=%u modes=0x%x (no port packet)\n",
                     file_handle, nt_status, bytes_transferred, synchronous ? 1u : 0u, modes);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(port->mutex);
        port->queue.push_back({bytes_transferred, completion_key, apc_context, nt_status, win_error});
    }
    port->cv.notify_one();
    VITREO_TRACE("[iocp] nt request file=0x%x status=0x%x bytes=%u key=0x%llx ctx=0x%llx -> queued\n",
                 file_handle, nt_status, bytes_transferred, static_cast<unsigned long long>(completion_key),
                 static_cast<unsigned long long>(apc_context));
}

bool Kernel32ExtManager::enqueue_completion_packet(
    u32 port_handle, CompletionEntry entry) {
    std::shared_ptr<CompletionPort> port;
    {
        std::lock_guard<std::mutex> lock(m_iocp_registry_mutex);
        const auto found = m_iocp_ports.find(port_handle);
        if (found != m_iocp_ports.end()) port = found->second;
    }
    if (!port) return false;
    {
        std::lock_guard<std::mutex> lock(port->mutex);
        if (port->closed) return false;
        port->queue.push_back(entry);
    }
    port->cv.notify_one();
    return true;
}

void Kernel32ExtManager::impl_CreateIoCompletionPort(Marshaler& m) {
    // HANDLE CreateIoCompletionPort(HANDLE FileHandle,
    //   HANDLE ExistingCompletionPort, ULONG_PTR CompletionKey,
    //   DWORD NumberOfConcurrentThreads)
    Handle file_handle = static_cast<Handle>(m.arg(0));
    u32 existing_port  = static_cast<u32>(m.arg(1));
    u64 completion_key = m.arg(2);
    (void)m.arg(3);  // NumberOfConcurrentThreads

    const char* associate_type = "?";
    if (file_handle != INVALID_HANDLE) {
        if (file_handle == NULL_HANDLE || !m_handle_table) {
            ipc::ipc_log(
                "CreateIoCompletionPort reject h=0x%x (null/no table)",
                static_cast<unsigned>(file_handle));
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        const HandleType type = m_handle_table->get_type(file_handle);
        // Any file object can be associated, device handles included (an
        // HTTP Server API request queue is one).
        const bool is_file_or_pipe =
            type == HandleType::File || type == HandleType::Pipe ||
            type == HandleType::Device || type == HandleType::HidDevice;
        // Vitreo sockets are ws2-managed IDs, not HandleTable File/Pipe
        // entries. Windows still allows CreateIoCompletionPort(SOCKET, …)
        // for overlapped Winsock. The caller associates the socket and does
        // not connect if association fails.
        const bool is_socket =
            !is_file_or_pipe && m_socket_handle_probe &&
            m_socket_handle_probe(static_cast<u32>(file_handle));
        if (!is_file_or_pipe && !is_socket) {
            ipc::ipc_log(
                "CreateIoCompletionPort reject h=0x%x type=%s",
                static_cast<unsigned>(file_handle),
                handle_type_to_string(type));
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        associate_type = is_socket ? "Socket" : handle_type_to_string(type);
    }

    if(auto route=hid_completion_route(file_handle,true)) {
        // One association belongs to the shared file object. Creation and the
        // first association serialize under the same completion registry lock.
        std::lock_guard lock(m_iocp_registry_mutex);
        if(route->port) {set_last_error(error_codes::ERROR_INVALID_PARAMETER);m.set_return(0);return;}
        u32 port_handle=existing_port;
        std::shared_ptr<CompletionPort> port;
        if(existing_port) {
            const auto found=m_iocp_ports.find(existing_port);
            if(found==m_iocp_ports.end()) {set_last_error(error_codes::ERROR_INVALID_HANDLE);m.set_return(0);return;}
            port=found->second;
        } else {
            const Handle allocated=m_handle_table->allocate(HandleType::IoCompletionPort,nullptr);
            if(!allocated || allocated==INVALID_HANDLE) {set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);m.set_return(0);return;}
            port_handle=allocated;port=std::make_shared<CompletionPort>();m_iocp_ports[port_handle]=port;
        }
        route->port=std::move(port);route->port_handle=port_handle;route->completion_key=completion_key;
        m.set_return(port_handle);return;
    }

    std::shared_ptr<CompletionPort> port;
    u32 port_handle = existing_port;
    Handle allocated_port = NULL_HANDLE;

    if (existing_port != 0) {
        std::lock_guard<std::mutex> lock(m_iocp_registry_mutex);
        auto found = m_iocp_ports.find(existing_port);
        if (found == m_iocp_ports.end()) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        port = found->second;
        if (file_handle != INVALID_HANDLE) {
            m_iocp_file_associations[file_handle] = {port_handle, completion_key};
        }
    } else {
        // Prefer HandleTable so CloseHandle / DuplicateHandle work. Fall back to
        // the legacy 0xCC namespace only when no table is wired (rare unit paths).
        if (m_handle_table) {
            allocated_port = m_handle_table->allocate(
                HandleType::IoCompletionPort, nullptr);
            if (allocated_port == NULL_HANDLE) {
                set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
                m.set_return(0);
                return;
            }
            port_handle = allocated_port;
        }
        port = std::make_shared<CompletionPort>();
        {
            std::lock_guard<std::mutex> lock(m_iocp_registry_mutex);
            if (!m_handle_table) {
                port_handle = 0xCC000000u + (++m_iocp_counter);
                synthetic_handles::note_issued(port_handle);
            }
            m_iocp_ports[port_handle] = port;
            if (file_handle != INVALID_HANDLE) {
                m_iocp_file_associations[file_handle] =
                    {port_handle, completion_key};
            }
        }
    }

    if (file_handle != INVALID_HANDLE) {
        ipc::ipc_log(
            "CreateIoCompletionPort associate h=0x%x port=0x%x key=0x%llx type=%s",
            static_cast<unsigned>(file_handle), port_handle,
            static_cast<unsigned long long>(completion_key), associate_type);
        VITREO_TRACE("[iocp] CreateIoCompletionPort: associate file=0x%x with port=0x%x key=0x%llx\n",
                     file_handle, port_handle,
                     static_cast<unsigned long long>(completion_key));
    } else {
        ipc::ipc_log("CreateIoCompletionPort new port=0x%x", port_handle);
        VITREO_TRACE("[iocp] CreateIoCompletionPort: new port=0x%x\n", port_handle);
    }
    m.set_return(port_handle);
}

void Kernel32ExtManager::impl_PostQueuedCompletionStatus(Marshaler& m) {
    // BOOL PostQueuedCompletionStatus(HANDLE CompletionPort,
    //   DWORD dwNumberOfBytesTransferred, ULONG_PTR dwCompletionKey,
    //   LPOVERLAPPED lpOverlapped)
    u32 port_handle = static_cast<u32>(m.arg(0));
    u32 bytes       = static_cast<u32>(m.arg(1));
    u64 key         = m.arg(2);          // ULONG_PTR -- full width
    GuestAddr ovlp  = m.arg_ptr(3);

    std::shared_ptr<CompletionPort> port;
    {
        std::lock_guard<std::mutex> lock(m_iocp_registry_mutex);
        if (auto it = m_iocp_ports.find(port_handle); it != m_iocp_ports.end()) {
            port = it->second;
        }
    }
    if (!port) {
        VITREO_TRACE("[iocp] PostQueuedCompletionStatus: unknown port 0x%x\n", port_handle);
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0); // FALSE
        return;
    }

    {
        std::lock_guard<std::mutex> lk(port->mutex);
        port->queue.push_back({bytes, key, ovlp, 0, 0});
    }
    port->cv.notify_one();
    static const bool iocp_diag_posts =
        switches::kernel32::iocp_diag_posts.enabled();
    if (iocp_diag_posts) {
        iocp_diag_log(
            "stage=ExplicitPacketQueued tid=%u port=0x%x bytes=%u "
            "key=0x%llx ov=0x%llx",
            ThreadManager::get_current_thread_id_static(), port_handle, bytes,
            static_cast<unsigned long long>(key),
            static_cast<unsigned long long>(ovlp));
    }
    VITREO_TRACE("[iocp] PostQueuedCompletionStatus: port=0x%x bytes=%u key=0x%llx ovlp=0x%llx\n",
                 port_handle, bytes, static_cast<unsigned long long>(key),
                 static_cast<unsigned long long>(ovlp));
    m.set_return(1); // TRUE
}

void Kernel32ExtManager::impl_GetQueuedCompletionStatus(Marshaler& m) {
    // BOOL GetQueuedCompletionStatus(HANDLE CompletionPort,
    //   LPDWORD lpNumberOfBytesTransferred, PULONG_PTR lpCompletionKey,
    //   LPOVERLAPPED* lpOverlapped, DWORD dwMilliseconds)
    u32 port_handle   = static_cast<u32>(m.arg(0));
    GuestAddr bytes_p = m.arg_ptr(1);
    GuestAddr key_p   = m.arg_ptr(2);
    GuestAddr ovlp_p  = m.arg_ptr(3);
    u32 timeout_ms    = static_cast<u32>(m.arg(4));

    // ULONG_PTR / LPOVERLAPPED are pointer-width: 8 bytes in x64, 4 in x32.
    // Writing only 4 bytes in x64 leaves the upper half as stack garbage,
    // so the guest sees a corrupt OVERLAPPED* and never matches its pending
    // async operation.
    const bool is64 = m.cpu_is_64bit();
    auto write_uptr = [&](GuestAddr addr, u64 value) {
        if (is64) (void)m.write_u64(addr, value);
        else      (void)m.write_u32(addr, static_cast<u32>(value));
    };

    std::shared_ptr<CompletionPort> port;
    {
        std::lock_guard<std::mutex> lock(m_iocp_registry_mutex);
        if (auto it = m_iocp_ports.find(port_handle); it != m_iocp_ports.end()) {
            port = it->second;
        }
    }
    if (!port) {
        VITREO_TRACE("[iocp] GetQueuedCompletionStatus: unknown port 0x%x\n", port_handle);
        if (ovlp_p) write_uptr(ovlp_p, 0);
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }

    std::unique_lock<std::mutex> lk(port->mutex);

    bool got = false;
    if (timeout_ms == 0) {
        got = !port->queue.empty();
    } else if (timeout_ms == 0xFFFFFFFF) {
        // INFINITE -- wait until entry available
        port->cv.wait(lk, [this, &port] {
            return !port->queue.empty() || port->closed ||
                   m_shutdown.load(std::memory_order_acquire);
        });
        got = !port->queue.empty();
    } else {
        got = port->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                [this, &port] {
                                    return !port->queue.empty() || port->closed ||
                                           m_shutdown.load(std::memory_order_acquire);
                                });
        if (got) got = !port->queue.empty();
    }

    if (!got) {
        if (ovlp_p) write_uptr(ovlp_p, 0);
        const bool cancelled =
            port->closed || m_shutdown.load(std::memory_order_acquire);
        set_last_error(cancelled ? error_codes::ERROR_OPERATION_ABORTED
                                 : 258u /* WAIT_TIMEOUT */);
        VITREO_TRACE(
            "[iocp] GetQueuedCompletionStatus: port=0x%x %s (%u ms)\n",
            port_handle, cancelled ? "cancelled by process shutdown" : "timeout",
            timeout_ms);
        m.set_return(0);
        return;
    }

    CompletionEntry entry = port->queue.front();
    port->queue.pop_front();
    lk.unlock();

    static const bool iocp_diag_posts =
        switches::kernel32::iocp_diag_posts.enabled();
    if (iocp_diag_posts) {
        // For ScheduleWork-shaped packets (bytes=0, key==ov), log the guest
        // return address so we can see whether MessagePump resumes into
        // ProcessInternalIOItem → DoWork after the wake.
        u64 guest_ret = 0;
        if (m.has_cpu() && !m.cpu_is_64bit()) {
            const GuestAddr sp = static_cast<GuestAddr>(m.cpu()->sp());
            guest_ret = m.read_u32(sp).value_or(0);
        } else if (m.has_cpu()) {
            const GuestAddr sp = static_cast<GuestAddr>(m.cpu()->sp());
            guest_ret = m.read_u64(sp).value_or(0);
        }
        iocp_diag_log(
            "stage=AnyPacketDequeued api=GQCS tid=%u port=0x%x bytes=%u "
            "key=0x%llx ov=0x%llx status=0x%x gle=%u ret=0x%llx",
            ThreadManager::get_current_thread_id_static(), port_handle,
            entry.bytes_transferred,
            static_cast<unsigned long long>(entry.completion_key),
            static_cast<unsigned long long>(entry.overlapped), entry.nt_status,
            entry.win_error,
            static_cast<unsigned long long>(guest_ret));
    }
    publish_deferred_status(entry);
    if (bytes_p) (void)m.write_u32(bytes_p, entry.bytes_transferred);
    if (key_p)   write_uptr(key_p, entry.completion_key);
    if (ovlp_p)  write_uptr(ovlp_p, entry.overlapped);
    record_completion_trace(
        OverlappedIoTraceStage::PacketDequeued, NULL_HANDLE,
        entry.overlapped, entry.bytes_transferred, port_handle,
        entry.completion_key, 0, 0, true, entry.nt_status, entry.win_error);

    VITREO_TRACE("[iocp] GetQueuedCompletionStatus: port=0x%x bytes=%u key=0x%llx ovlp=0x%llx\n",
                 port_handle, entry.bytes_transferred,
                 static_cast<unsigned long long>(entry.completion_key),
                 static_cast<unsigned long long>(entry.overlapped));
    if (entry.nt_status != 0) {
        set_last_error(entry.win_error != 0
                           ? entry.win_error
                           : error_codes::ERROR_GEN_FAILURE);
        m.set_return(0);
        return;
    }
    m.set_return(1); // TRUE
}

void Kernel32ExtManager::impl_GetQueuedCompletionStatusEx(Marshaler& m) {
    // BOOL GetQueuedCompletionStatusEx(HANDLE CompletionPort,
    //   LPOVERLAPPED_ENTRY lpCompletionPortEntries, ULONG ulCount,
    //   PULONG ulNumEntriesRemoved, DWORD dwMilliseconds, BOOL fAlertable)
    // Learn (ioapiset): fAlertable TRUE performs an alertable wait when no
    // entries are available; an APC/completion-routine wake returns FALSE
    // after the APC runs (GetLastError = WAIT_IO_COMPLETION), matching
    // WaitForSingleObjectEx / SleepEx.
    u32 port_handle   = static_cast<u32>(m.arg(0));
    GuestAddr entries = m.arg_ptr(1);
    u32 max_count     = static_cast<u32>(m.arg(2));
    GuestAddr num_out = m.arg_ptr(3);
    u32 timeout_ms    = static_cast<u32>(m.arg(4));
    const bool alertable = m.arg(5) != 0;

    std::shared_ptr<CompletionPort> port;
    {
        std::lock_guard<std::mutex> lock(m_iocp_registry_mutex);
        if (auto it = m_iocp_ports.find(port_handle); it != m_iocp_ports.end()) {
            port = it->second;
        }
    }
    if (!port) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }

    auto fail_alertable_apc = [&]() {
        if (num_out) (void)m.write_u32(num_out, 0);
        set_last_error(WAIT_IO_COMPLETION);
        m.set_return(0);
    };

    // Pending APCs end an alertable wait before blocking on the port.
    if (alertable && try_deliver_user_apcs()) {
        fail_alertable_apc();
        return;
    }

    std::unique_lock<std::mutex> lk(port->mutex);

    auto queue_ready = [this, &port] {
        return !port->queue.empty() || port->closed ||
               m_shutdown.load(std::memory_order_acquire);
    };

    bool got = false;
    if (timeout_ms == 0) {
        got = !port->queue.empty();
    } else if (!alertable) {
        if (timeout_ms == 0xFFFFFFFF) {
            port->cv.wait(lk, queue_ready);
            got = !port->queue.empty();
        } else {
            got = port->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                    queue_ready);
            if (got) got = !port->queue.empty();
        }
    } else {
        // Slice so APCs queued after entry are observed promptly.
        const bool infinite = timeout_ms == 0xFFFFFFFF;
        u32 remaining = timeout_ms;
        constexpr u32 kSliceMs = 5u;
        for (;;) {
            if (!port->queue.empty()) {
                got = true;
                break;
            }
            if (port->closed || m_shutdown.load(std::memory_order_acquire)) {
                break;
            }
            lk.unlock();
            if (try_deliver_user_apcs()) {
                fail_alertable_apc();
                return;
            }
            lk.lock();
            if (!port->queue.empty()) {
                got = true;
                break;
            }
            const u32 slice = infinite ? kSliceMs
                                       : (remaining < kSliceMs ? remaining
                                                               : kSliceMs);
            const bool woke = port->cv.wait_for(
                lk, std::chrono::milliseconds(slice), queue_ready);
            if (woke && !port->queue.empty()) {
                got = true;
                break;
            }
            if (!infinite) {
                if (remaining <= slice) break;
                remaining -= slice;
            }
        }
    }

    if (!got) {
        if (num_out) (void)m.write_u32(num_out, 0);
        const bool cancelled =
            port->closed || m_shutdown.load(std::memory_order_acquire);
        set_last_error(cancelled ? error_codes::ERROR_OPERATION_ABORTED
                                 : 258u /* WAIT_TIMEOUT */);
        m.set_return(0);
        return;
    }

    // Dequeue up to max_count entries.
    // OVERLAPPED_ENTRY { ULONG_PTR lpCompletionKey, LPOVERLAPPED lpOverlapped,
    //                    ULONG_PTR Internal, DWORD dwNumberOfBytesTransferred }
    //   x86: 4-byte fields, 16 bytes per entry.
    //   x64: 8-byte pointer fields + 4-byte DWORD with trailing pad, 32 bytes.
    const bool is64 = m.cpu_is_64bit();
    const u32 entry_size = is64 ? 32u : 16u;
    u32 count = 0;
    static const bool iocp_diag_posts =
        switches::kernel32::iocp_diag_posts.enabled();
    while (count < max_count && !port->queue.empty()) {
        CompletionEntry ce = port->queue.front();
        port->queue.pop_front();
        if (iocp_diag_posts) {
            iocp_diag_log(
                "stage=AnyPacketDequeued api=GQCSEx tid=%u port=0x%x "
                "bytes=%u key=0x%llx ov=0x%llx status=0x%x gle=%u",
                ThreadManager::get_current_thread_id_static(), port_handle,
                ce.bytes_transferred,
                static_cast<unsigned long long>(ce.completion_key),
                static_cast<unsigned long long>(ce.overlapped), ce.nt_status,
                ce.win_error);
        }
        publish_deferred_status(ce);
        GuestAddr ep = entries + count * entry_size;
        if (is64) {
            (void)m.write_u64(ep + 0,  ce.completion_key);      // lpCompletionKey
            (void)m.write_u64(ep + 8,  ce.overlapped);          // lpOverlapped
            (void)m.write_u64(ep + 16, ce.nt_status);           // Internal
            (void)m.write_u32(ep + 24, ce.bytes_transferred);   // dwNumberOfBytesTransferred
        } else {
            (void)m.write_u32(ep + 0,  static_cast<u32>(ce.completion_key));
            (void)m.write_u32(ep + 4,  static_cast<u32>(ce.overlapped));
            (void)m.write_u32(ep + 8,  ce.nt_status);
            (void)m.write_u32(ep + 12, ce.bytes_transferred);
        }
        record_completion_trace(
            OverlappedIoTraceStage::PacketDequeued, NULL_HANDLE,
            ce.overlapped, ce.bytes_transferred, port_handle,
            ce.completion_key, 0, 0, true, ce.nt_status, ce.win_error);
        ++count;
    }
    lk.unlock();

    if (num_out) (void)m.write_u32(num_out, count);
    VITREO_TRACE("[iocp] GetQueuedCompletionStatusEx: port=0x%x returned %u entries\n",
                 port_handle, count);
    m.set_return(1); // TRUE
}

void Kernel32ExtManager::impl_SetFileCompletionNotificationModes(Marshaler& m) {
    // BOOL SetFileCompletionNotificationModes(HANDLE FileHandle, UCHAR Flags)
    const Handle file_handle = static_cast<Handle>(m.arg(0));
    const u8 flags = static_cast<u8>(m.arg(1));
    const HandleType type = m_handle_table
        ? m_handle_table->get_type(file_handle)
        : HandleType::Invalid;
    const bool is_file_or_pipe =
        type == HandleType::File || type == HandleType::Pipe ||
        type == HandleType::Device || type == HandleType::HidDevice;
    // Winsock IFS sockets are file handles for overlapped-I/O notification
    // contracts even though Vitreo owns their values outside HandleTable.
    const bool is_socket =
        !is_file_or_pipe && m_socket_handle_probe &&
        m_socket_handle_probe(static_cast<u32>(file_handle));
    // Windows accepts a no-op (Flags == 0) even on an unrecognized handle and
    // leaves LastError unchanged. Nonzero flags still require a file, pipe, or
    // IFS socket.
    if (flags == 0 && !is_file_or_pipe && !is_socket) {
        m.set_return(1);
        return;
    }
    if ((flags & ~u8{0x03}) != 0 || (!is_file_or_pipe && !is_socket)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        ipc::ipc_log(
            "SetFileCompletionNotificationModes h=0x%x flags=0x%x type=%s -> "
            "FALSE gle=%u",
            static_cast<unsigned>(file_handle), flags,
            is_socket ? "Socket" : handle_type_to_string(type),
            get_last_error());
        m.set_return(0);
        return;
    }
    if(type==HandleType::HidDevice && flags!=0) {
        const auto file=m_handle_table->get_shared<HidOpenFile>(file_handle,HandleType::HidDevice);
        if(file && !file->overlapped) {set_last_error(error_codes::ERROR_INVALID_PARAMETER);m.set_return(0);return;}
    }
    auto hid_route=hid_completion_route(file_handle,true);
    u8 route_flags=flags;
    if(type==HandleType::HidDevice) {
        if(auto file=m_handle_table->get_shared<HidOpenFile>(file_handle,HandleType::HidDevice)) {
            file->notification_modes.fetch_or(flags);
            if(!file->overlapped) route_flags &= static_cast<u8>(~hid_sdk::kFILE_SKIP_COMPLETION_PORT_ON_SUCCESS);
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_iocp_registry_mutex);
        // Learn: once enabled for a handle, notification modes cannot be
        // removed. Preserve prior bits across repeated calls.
        if(hid_route) hid_route->modes |= route_flags;
        else m_file_completion_modes[file_handle] |= flags;
    }
    ipc::ipc_log("SetFileCompletionNotificationModes h=0x%x flags=0x%x -> TRUE",
                 static_cast<unsigned>(file_handle), flags);
    VITREO_TRACE("[iocp] SetFileCompletionNotificationModes(file=0x%x, flags=0x%x) -> TRUE\n",
                 file_handle, flags);
    m.set_return(1);
}

} // namespace vitreo::winapi::kernel32
