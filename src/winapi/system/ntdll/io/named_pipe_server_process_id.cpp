/// @file named_pipe_server_process_id.cpp
/// @brief FileManager::named_pipe_server_process_id: the GetNamedPipeServerProcessId body.
///
/// Reports the process that owns the server end of a named pipe, for a server
/// handle or an inherited client end, preferring the peer's live identity over
/// a cached creator id.

#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/io/file_pipe_internal.hpp"
#include "winapi/kernel32/filesystem/file_profile_internal.hpp"
#include "winapi/kernel32/filesystem/file_path_internal.hpp"
#include "winapi/kernel32/console/console.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/filesystem/filepos.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/kernel32/system/virtual_firmware.hpp"
#include "winapi/core/thunk_registry.hpp"

#include "capsule/vfs/filesystem.hpp"
#include "winapi/common/write_sha1_debug.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/ipc_name.hpp"
#include "ipc/unix_pipe.hpp"
#include "ipc/process_registry.hpp"
#include "ipc/hwnd_registry.hpp"

#include <algorithm>
#include <vector>
#include <array>
#include <deque>
#include <memory>
#include <mutex>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sys/file.h>
#include <unistd.h>

namespace vitreo::winapi::inline ntdll {

bool FileManager::named_pipe_server_process_id(
    Handle h, u32& out_pid, u32& error) {
    // Learn documents CreateNamedPipe handles. The inherited CreateFile
    // client end also calls this to learn the parent's pid before
    // OpenProcess(PROCESS_DUP_HANDLE).
    auto ep = m_handles.get_shared<PipeEndpoint>(h, HandleType::Pipe);
    if (!ep) {
        error = error_codes::ERROR_INVALID_HANDLE;
        return false;
    }
    std::lock_guard<std::mutex> lock(ep->mutex);
    if (ep->closed) {
        error = error_codes::ERROR_INVALID_HANDLE;
        return false;
    }
    if (ep->kind == PipeKind::NamedServer) {
        out_pid = ep->server_process_id != 0
                      ? ep->server_process_id
                      : ipc::guest_process_id();
        error = error_codes::ERROR_SUCCESS;
        return true;
    }
    if (ep->kind == PipeKind::NamedClient) {
        std::shared_ptr<ipc::UnixPipe> io = ep->conn;
        if (!io && ep->sock && !ep->sock->is_server()) {
            io = ep->sock;
        }
        if (!io) {
            error = error_codes::ERROR_PIPE_NOT_CONNECTED;
            return false;
        }
        // Prefer the peer's live identity; fall back to a cached creator id
        // carried across inheritance when LOCAL_PEERPID is unavailable.
        // The identity the caller gets is the server's Windows process
        // id -- the one OpenProcess takes and the server's own
        // GetCurrentProcessId returns (named_pipe_peer_id_probe) -- not the
        // host pid the socket reports.
        const int peer = io->peer_pid();
        if (peer > 0) {
            const u32 windows =
                ipc::windows_process_id_for_host(static_cast<u32>(peer));
            if (windows != 0) {
                out_pid = windows;
                error = error_codes::ERROR_SUCCESS;
                return true;
            }
        }
        if (ep->server_process_id != 0) {
            out_pid = ep->server_process_id;
            error = error_codes::ERROR_SUCCESS;
            return true;
        }
        // A peer this capsule has not published (a bare host process).
        if (peer > 0) {
            out_pid = static_cast<u32>(peer);
            error = error_codes::ERROR_SUCCESS;
            return true;
        }
        error = error_codes::ERROR_INVALID_FUNCTION;
        return false;
    }
    error = error_codes::ERROR_INVALID_HANDLE;
    return false;
}

} // namespace vitreo::winapi::ntdll
