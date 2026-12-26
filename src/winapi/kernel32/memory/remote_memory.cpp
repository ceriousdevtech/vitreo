// SPDX-License-Identifier: LGPL-2.1-only
/// @file remote_memory.cpp

#include "winapi/system/ntdll/io/thread_io_pending.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/object/shared_resource_handle.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace vitreo::ipc {
namespace {

constexpr u32 kMagic = 0x56524D45; // "VRME"
constexpr u32 kVersion = 10;
constexpr u64 kMaxTransfer = 1024 * 1024;
constexpr u32 kMaxGuestCallArguments = 32;
/// Window present payloads (RGBA) can exceed the memory-RPC limit. A
/// 350×700×4 frame is about 1 MB, and a desktop surface is larger.
constexpr u64 kMaxPresentTransfer = 16ull * 1024ull * 1024ull;

enum class Operation : u32 {
    Read = 1,
    Write = 2,
    Resume = 3,
    Shutdown = 4,
    VirtualAlloc = 5,
    VirtualFree = 6,
    VirtualProtect = 7,
    ImportHandle = 8,
    VirtualQuery = 9,
    ExportHandle = 10,
    PresentWindowPixels = 11,
    // Close a HANDLE in the peer process. Used to apply DUPLICATE_CLOSE_SOURCE
    // after FROM-remote import so the section/sync object stays alive until the
    // importer has opened shared backing (Windows creates the target handle
    // before closing the source).
    CloseHandle = 12,
    RefreshWindowPixels = 13,
    CallGuest = 14,
    PresentWindowSurface = 15,
    MarshalComInterface = 16,
    SetWindowPos = 17,
    SetParent = 18,
    PostThreadMessage = 19,
    // WM_NCHITTEST against a window owned by the peer. Without this a process
    // that does not own the window under the cursor answers HTCLIENT on its
    // behalf, which reads as "this window has no caption" and disables
    // dragging for every cross-process window.
    HitTestWindow = 20,
    // SendMessage/SendMessageTimeout to a window the peer owns. Request bytes:
    // SendHeader + marshaled payload; response: value = LRESULT,
    // reserved = RemoteSendStatus, then `transferred` copied-back bytes.
    SendWindowMessage = 21,
    // PostMessage to a window the peer owns (Learn: an HWND is valid
    // system-wide). argument1 = hwnd, argument2 = message, address = wParam,
    // size = lParam; posted values are not marshaled (messages carrying
    // pointers are synchronous-only and refused before this point).
    PostWindowMessage = 22,
    // ShowWindow on a window the peer owns: argument1 = hwnd, argument2 =
    // nCmdShow; value = ShowWindow's return.
    ShowWindow = 23,
    // Get/SetThreadContext on the primary thread while CREATE_SUSPENDED holds
    // it: argument1 = 1 for set, argument2 = 1 for a 64-bit CONTEXT, address
    // = the CONTEXT record in this process; value = NTSTATUS.
    PrimaryThreadContext = 24,
    // Request size is response capacity (<= kMaxTransfer); all other request
    // fields are zero. Response transferred is an opaque owned byte count.
    // Appending an operation leaves the existing version/layout compatible:
    // older peers return failure for an unknown operation.
    WindowSceneSnapshot = 25,
    // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE across host processes. The job owner
    // sends this on a connection it then keeps open for as long as the peer
    // is a member of a kill-on-close job. All of a job's handles live in the
    // owner's handle table, so the owner process ending -- ExitProcess,
    // TerminateProcess (SIGKILL) or a crash, none of which can run job
    // teardown code -- is the job's last handle closing; the host closes the
    // connection in every case. The peer then ends itself with exit code 0
    // (Learn: members of a kill-on-close job are terminated when the last
    // handle closes). A single kKillOnCloseRelease byte before the close
    // means the job no longer kills on close and the peer keeps running.
    JobKillOnCloseLink = 26,
    ModuleSnapshot = 27,
    // The primary thread's suspend count, which lives here (the process that
    // owns the thread) so every process holding a handle to it -- its
    // creator, OpenThread, DuplicateHandle -- sees one count, as on Windows.
    // argument1: 0 query, 1 SuspendThread, 2 ResumeThread. value: the
    // previous count in bits 0-31; bit 32 set on failure with the reason in
    // bits 33-34 (1 MAXIMUM_SUSPEND_COUNT, 2 the thread already runs).
    PrimarySuspendCount = 28,
    // GetThreadIOPendingFlag on a thread of this process: argument1 is the
    // guest thread id; value is its count of outstanding I/O requests
    // (thread_io_pending.hpp), which only this process knows.
    ThreadIoPending = 29,
    WatchSharedJob = 30,
    // SetForegroundWindow on a window the peer owns (Learn: any top-level
    // window of the desktop): argument1 = hwnd; value = its BOOL result.
    SetForegroundWindow = 31,
    // A WinEvent for the peer's SetWinEventHook registrations: argument1 =
    // event, argument2 = hwnd, address = idObject << 32 | idChild, size =
    // thread ID << 32 | time, reserved = process ID.
    WinEvent = 32,
};

bool returns_snapshot(Operation operation) {
    return operation == Operation::WindowSceneSnapshot ||
           operation == Operation::ModuleSnapshot;
}

constexpr u32 kPostedMessageHasPoint = 1;
static_assert(sizeof(PostedMessagePoint) == 8);

bool posts_message(Operation operation) noexcept {
    return operation == Operation::PostWindowMessage ||
           operation == Operation::PostThreadMessage;
}

// The frame and its fields use fixed widths, independent of guest bitness.
struct ModuleSnapshotRecord {
    u64 base;
    u64 entry;
    u32 size;
    u32 path_size;
};
static_assert(sizeof(ModuleSnapshotRecord) == 24);

std::optional<std::vector<Byte>> encode_module_snapshot(
    const winapi::ProcessModuleSnapshot& snapshot, usize capacity) {
    const u32 bitness = snapshot.is_64bit ? 64u : 32u;
    if (capacity < sizeof(bitness)) return std::nullopt;
    std::vector<Byte> bytes(sizeof(bitness));
    std::memcpy(bytes.data(), &bitness, sizeof(bitness));
    for (const auto& module : snapshot.modules) {
        const usize remaining = capacity - bytes.size();
        if (remaining < sizeof(ModuleSnapshotRecord) ||
            module.path.size() > remaining - sizeof(ModuleSnapshotRecord)) {
            return std::nullopt;
        }
        const ModuleSnapshotRecord record{
            module.base, module.entry, module.size, static_cast<u32>(module.path.size())};
        const usize start = bytes.size();
        bytes.resize(start + sizeof(record) + module.path.size());
        std::memcpy(bytes.data() + start, &record, sizeof(record));
        std::memcpy(bytes.data() + start + sizeof(record), module.path.data(),
                    module.path.size());
    }
    return bytes;
}

/// Sent on a JobKillOnCloseLink connection before the owner closes it when
/// the job stopped killing on close (the limit was cleared).
constexpr char kKillOnCloseRelease = 'R';

struct SendHeader {
    u64 wparam;
    u64 lparam;
    u32 flags;
    u32 timeout_ms;
    u32 out_capacity;
    u32 pad;
};

struct Request {
    u32 magic;
    u32 version;
    u32 operation;
    u32 argument1;
    u64 address;
    u64 size;
    u32 argument2;
    u32 reserved;
};

struct Response {
    u32 magic;
    u32 version;
    u32 success;
    u32 reserved;
    u64 transferred;
    u64 value;
};

/// Every remote-memory socket is this process's own: worker spawns inherit
/// all descriptors not marked close-on-exec, and a child holding a copy of
/// this listener keeps accepting connections after this process exits, so a
/// peer's request to the dead endpoint waits forever for a reply. Darwin has
/// no SOCK_CLOEXEC; mark each socket as soon as it exists.
int own_socket(int fd) {
    if (fd >= 0) {
        const int flags = ::fcntl(fd, F_GETFD);
        if (flags >= 0) (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
    return fd;
}

std::string socket_path(pid_t pid) {
    const char* temp_dir = ::getenv("TMPDIR");
    if (temp_dir == nullptr || temp_dir[0] == '\0') temp_dir = "/tmp";
    std::string path(temp_dir);
    if (path.back() != '/') path.push_back('/');
    path += "vitreo-rmem-" +
            std::to_string(static_cast<int>(::getuid())) + "-" +
            std::to_string(static_cast<int>(pid)) + ".sock";
    return path;
}

bool send_all(int fd, const void* data, usize size) {
    const auto* bytes = static_cast<const u8*>(data);
    usize sent = 0;
    while (sent < size) {
        const ssize_t result =
            ::send(fd, bytes + sent, size - sent, MSG_NOSIGNAL);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) return false;
        sent += static_cast<usize>(result);
    }
    return true;
}

bool receive_all(int fd, void* data, usize size) {
    auto* bytes = static_cast<u8*>(data);
    usize received = 0;
    while (received < size) {
        const ssize_t result = ::recv(fd, bytes + received, size - received, 0);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) return false;
        received += static_cast<usize>(result);
    }
    return true;
}

bool send_fd(int sock, int fd_to_send) {
    char byte = 0;
    iovec iov{};
    iov.iov_base = &byte;
    iov.iov_len = 1;
    alignas(cmsghdr) char cmsgbuf[CMSG_SPACE(sizeof(int))];
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsgbuf;
    msg.msg_controllen = sizeof(cmsgbuf);
    cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(fd_to_send));
    for (;;) {
        const ssize_t result = ::sendmsg(sock, &msg, MSG_NOSIGNAL);
        if (result < 0 && errno == EINTR) continue;
        return result == 1;
    }
}

bool receive_fd(int sock, int& out_fd) {
    char byte = 0;
    iovec iov{};
    iov.iov_base = &byte;
    iov.iov_len = 1;
    alignas(cmsghdr) char cmsgbuf[CMSG_SPACE(sizeof(int))];
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsgbuf;
    msg.msg_controllen = sizeof(cmsgbuf);
    for (;;) {
        const ssize_t result = ::recvmsg(sock, &msg, 0);
        if (result < 0 && errno == EINTR) continue;
        if (result != 1) return false;
        break;
    }
    out_fd = -1;
    for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
         cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET &&
            cmsg->cmsg_type == SCM_RIGHTS &&
            cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
            std::memcpy(&out_fd, CMSG_DATA(cmsg), sizeof(out_fd));
            return out_fd >= 0;
        }
    }
    return false;
}

/// The pause before connection attempt @p attempt + 1; false once ~30 s of
/// patience is spent. A launched child normally publishes its endpoint within
/// a fraction of a second and its creator is blocked in CreateProcess until
/// then, so the first second looks every millisecond.
bool wait_for_endpoint(u32 attempt) {
    constexpr u32 kEager = 1000;
    constexpr u32 kPatient = 2900;
    if (attempt >= kEager + kPatient) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(attempt < kEager ? 1 : 10));
    return true;
}

int connect_once(pid_t pid) {
    const std::string path = socket_path(pid);
    const int fd = own_socket(::socket(AF_UNIX, SOCK_STREAM, 0));
    if (fd < 0) return -1;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) {
        ::close(fd);
        return -1;
    }
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address),
                  sizeof(address)) == 0) {
        return fd;
    }
    ::close(fd);
    return -1;
}

int connect_to(pid_t pid) {
    const std::string path = socket_path(pid);
    // A CREATE_SUSPENDED worker materializes its static PE/module address
    // space before publishing this endpoint. Large vendor DLLs can make that
    // loader phase noticeably slower than native CreateProcess.
    for (u32 attempt = 0;; ++attempt) {
        const int fd = own_socket(::socket(AF_UNIX, SOCK_STREAM, 0));
        if (fd < 0) return -1;
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        if (path.size() >= sizeof(address.sun_path)) {
            ::close(fd);
            return -1;
        }
        std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&address),
                      sizeof(address)) == 0) {
            return fd;
        }
        const int error = errno;
        ::close(fd);
        if (error != ENOENT && error != ECONNREFUSED) return -1;
        // A host process that no longer exists will never publish its
        // endpoint: waiting out the 30 s of patience meant for a loading
        // CREATE_SUSPENDED child stalled every caller that names a dead
        // peer (a stale HWND-registry owner made each GDI system-region
        // capture take 30 s per dead process).
        if (::kill(pid, 0) != 0 && errno == ESRCH) return -1;
        if (!wait_for_endpoint(attempt)) return -1;
    }
}

bool transact(pid_t pid, Operation operation, GuestAddr address,
              u64 operation_size, u32 argument1, u32 argument2,
              std::span<const Byte> input, std::span<Byte> output,
              u64* value = nullptr, u64* transferred = nullptr,
              u32 reserved = 0) {
    const bool returns_bytes =
        operation == Operation::Read || operation == Operation::VirtualQuery ||
        operation == Operation::ExportHandle ||
        returns_snapshot(operation);
    const bool sends_bytes =
        operation == Operation::Write ||
        operation == Operation::ImportHandle ||
        operation == Operation::PresentWindowPixels ||
        operation == Operation::CallGuest ||
        operation == Operation::MarshalComInterface;
    const u64 size =
        sends_bytes
        ? static_cast<u64>(input.size())
        : returns_bytes
            ? static_cast<u64>(output.size())
            : operation_size;
    const u64 size_limit =
        (operation == Operation::PresentWindowPixels)
            ? kMaxPresentTransfer
            : kMaxTransfer;
    if ((operation == Operation::Read || operation == Operation::Write ||
         operation == Operation::ImportHandle ||
         operation == Operation::VirtualQuery ||
         operation == Operation::ExportHandle ||
         returns_snapshot(operation) ||
         operation == Operation::PresentWindowPixels ||
         operation == Operation::CallGuest ||
         operation == Operation::MarshalComInterface) &&
        size > size_limit) {
        return false;
    }
    const int fd = connect_to(pid);
    if (fd < 0) return false;
    const Request request{
        kMagic, kVersion, static_cast<u32>(operation), argument1,
        address, size, argument2, reserved};
    bool ok = send_all(fd, &request, sizeof(request));
    const bool sends_post_point = posts_message(operation) && reserved == kPostedMessageHasPoint;
    if (ok && (sends_bytes || sends_post_point) && !input.empty()) {
        ok = send_all(fd, input.data(), input.size());
    }
    Response response{};
    if (ok) ok = receive_all(fd, &response, sizeof(response));
    const bool snapshot_response_valid =
        !returns_snapshot(operation) ||
        (response.success == 1 && response.reserved == 0 &&
         response.value == 0 && response.transferred <= size &&
         response.transferred <= kMaxTransfer);
    if (ok && snapshot_response_valid && response.magic == kMagic && response.version == kVersion &&
        response.success != 0 && returns_bytes && !output.empty() &&
        response.transferred > 0 && response.transferred <= size) {
        ok = receive_all(fd, output.data(),
                         static_cast<usize>(response.transferred));
    }
    ::close(fd);
    const bool response_ok =
        ok && response.magic == kMagic && response.version == kVersion &&
        response.success != 0 &&
        ((operation != Operation::Read && operation != Operation::Write &&
          operation != Operation::VirtualQuery &&
          operation != Operation::PresentWindowPixels) ||
         response.transferred == size) &&
        (operation != Operation::ExportHandle ||
         (response.transferred > 0 && response.transferred <= size)) &&
        snapshot_response_valid;
    if (response_ok && value != nullptr) *value = response.value;
    if (response_ok && transferred != nullptr) {
        *transferred = response.transferred;
    }
    return response_ok;
}

} // namespace

RemoteMemoryServer::RemoteMemoryServer(
    GuestMemory& memory, winapi::VirtualMemoryManager& virtual_memory,
    winapi::SyncManager* sync_manager,
    winapi::FileMappingManager* file_mapping_manager,
    winapi::HandleTable* handle_table,
    winapi::FileManager* file_manager,
    winapi::Kernel32ExtManager* kernel32_ext)
    : m_memory(memory),
      m_virtual_memory(virtual_memory),
      m_sync_manager(sync_manager),
      m_file_mapping_manager(file_mapping_manager),
      m_handle_table(handle_table), m_kernel32_ext(kernel32_ext),
      m_file_manager(file_manager) {}

RemoteMemoryServer::~RemoteMemoryServer() {
    if (m_listener >= 0) {
        (void)transact(
            ::getpid(), Operation::Shutdown, 0, 0, 0, 0, {}, {});
        if (m_thread.joinable()) m_thread.join();
        ::close(m_listener);
        m_listener = -1;
    }
    if (!m_path.empty()) (void)::unlink(m_path.c_str());
}

bool RemoteMemoryServer::start(bool initially_suspended) {
    m_path = socket_path(::getpid());
    (void)::unlink(m_path.c_str());
    m_listener = own_socket(::socket(AF_UNIX, SOCK_STREAM, 0));
    if (m_listener < 0) {
        ipc_log("remote GuestMemory socket failed errno=%d (%s)",
                errno, std::strerror(errno));
        return false;
    }

    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (m_path.size() >= sizeof(address.sun_path)) {
        ipc_log("remote GuestMemory socket path too long path='%s'",
                m_path.c_str());
        ::close(m_listener);
        m_listener = -1;
        return false;
    }
    std::memcpy(address.sun_path, m_path.c_str(), m_path.size() + 1);
    if (::bind(m_listener, reinterpret_cast<sockaddr*>(&address),
               sizeof(address)) != 0) {
        const int error = errno;
        ipc_log("remote GuestMemory bind failed path='%s' errno=%d (%s)",
                m_path.c_str(), error, std::strerror(error));
        ::close(m_listener);
        m_listener = -1;
        (void)::unlink(m_path.c_str());
        return false;
    }
    if (::chmod(m_path.c_str(), 0600) != 0) {
        const int error = errno;
        ipc_log("remote GuestMemory chmod failed path='%s' errno=%d (%s)",
                m_path.c_str(), error, std::strerror(error));
        ::close(m_listener);
        m_listener = -1;
        (void)::unlink(m_path.c_str());
        return false;
    }
    if (::listen(m_listener, 8) != 0) {
        const int error = errno;
        ipc_log("remote GuestMemory listen failed path='%s' errno=%d (%s)",
                m_path.c_str(), error, std::strerror(error));
        ::close(m_listener);
        m_listener = -1;
        (void)::unlink(m_path.c_str());
        return false;
    }
    m_initially_suspended = initially_suspended;
    m_resumed = !initially_suspended;
    m_suspend_count = initially_suspended ? 1u : 0u;
    m_thread = std::thread([this] { serve(); });
    ipc_log("remote GuestMemory server ready path='%s' suspended=%d",
            m_path.c_str(), initially_suspended ? 1 : 0);
    return true;
}

void RemoteMemoryServer::wait_for_initial_resume() {
    if (!m_initially_suspended) return;
    ipc_log("primary thread waiting for ResumeThread");
    std::unique_lock lock(m_resume_mutex);
    m_resume_cv.wait(lock, [this] { return m_resumed; });
    ipc_log("primary thread resumed");
}

namespace {

// serve() runs once per cross-process RPC (ReadProcessMemory, SendMessage,
// window present, ...). Its phases below keep internal linkage; the ones on
// the common request path are force-inlined back into the accept loop.

[[gnu::always_inline]] inline bool request_exceeds_size_limit(
    Operation operation, const Request& request) {
    const u64 size_limit =
        (operation == Operation::PresentWindowPixels)
            ? kMaxPresentTransfer
            : kMaxTransfer;
    return (operation == Operation::Read ||
            operation == Operation::Write ||
            operation == Operation::ImportHandle ||
            operation == Operation::ExportHandle ||
            returns_snapshot(operation) ||
            operation == Operation::VirtualQuery ||
            operation == Operation::PresentWindowPixels ||
            operation == Operation::CallGuest ||
            operation == Operation::MarshalComInterface ||
            operation == Operation::SendWindowMessage) &&
           request.size > size_limit;
}

[[gnu::always_inline]] inline void serve_send_window_message(
    int client, const Request& request,
    const WindowSendMessageHandler& window_send_message) {
    // The send blocks on the receiving guest thread (up to its
    // timeout); run it off the accept loop so other RPCs -- including
    // ones the receiver makes back to this process -- still flow.
    std::vector<Byte> in(static_cast<usize>(request.size));
    bool got = request.size >= sizeof(SendHeader) &&
               receive_all(client, in.data(), in.size());
    std::thread([handler = &window_send_message, client, request, got,
                 in = std::move(in)] {
        u64 lresult = 0;
        std::vector<Byte> out;
        auto status = RemoteSendStatus::TargetGone;
        bool handled = false;
        if (got && *handler) {
            SendHeader h{};
            std::memcpy(&h, in.data(), sizeof(h));
            status = (*handler)(
                request.argument1, request.argument2, h.wparam,
                h.lparam, h.flags, h.timeout_ms,
                std::span<const Byte>(in).subspan(sizeof(SendHeader)),
                h.out_capacity, lresult, out);
            handled = true;
            if (out.size() > h.out_capacity) out.resize(h.out_capacity);
        }
        const Response response{
            kMagic, kVersion, handled ? 1u : 0u,
            static_cast<u32>(status),
            handled ? static_cast<u64>(out.size()) : 0u, lresult};
        if (send_all(client, &response, sizeof(response)) && handled &&
            !out.empty()) {
            (void)send_all(client, out.data(), out.size());
        }
        ::close(client);
    }).detach();
}

void serve_job_kill_on_close_link(int client) {
    const Response response{kMagic, kVersion, 1u, 0u, 0u, 0u};
    if (!send_all(client, &response, sizeof(response))) {
        ::close(client);
        return;
    }
    suppress_sigpipe(client);
    std::thread([client] {
        char byte = 0;
        ssize_t got = 0;
        do {
            got = ::read(client, &byte, 1);
        } while (got < 0 && errno == EINTR);
        ::close(client);
        if (got == 1 && byte == kKillOnCloseRelease) {
            ipc_log("job kill-on-close link released pid=%d",
                    static_cast<int>(::getpid()));
            return;
        }
        // The owner is gone, and with it the job's last handle.
        // TerminateProcess semantics: no guest code runs, no unwind.
        std::fprintf(stderr,
                     "[process] job owner closed its last handle to a "
                     "JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE job; member "
                     "pid=%d terminates with exit code 0\n",
                     static_cast<int>(::getpid()));
        std::fflush(nullptr);
        ::_exit(0);
    }).detach();
}

/// Sizes the payload buffer and receives the bytes the request carries;
/// returns the updated request status.
[[gnu::always_inline]] inline bool receive_request_bytes(
    int client, Operation operation, const Request& request, bool ok,
    std::vector<Byte>& bytes) {
    if (operation == Operation::Read || operation == Operation::Write ||
        operation == Operation::ImportHandle ||
        operation == Operation::ExportHandle ||
        operation == Operation::VirtualQuery ||
        operation == Operation::PresentWindowPixels ||
        operation == Operation::CallGuest ||
        operation == Operation::MarshalComInterface) {
        bytes.resize(static_cast<usize>(request.size));
    }
    if (ok && (operation == Operation::Write ||
               operation == Operation::ImportHandle ||
               operation == Operation::PresentWindowPixels ||
               operation == Operation::CallGuest ||
               operation == Operation::MarshalComInterface) &&
        !bytes.empty()) {
        ok = receive_all(client, bytes.data(), bytes.size());
    }
    return ok;
}

[[gnu::always_inline]] inline bool serve_read(
    GuestMemory& memory, const Request& request, std::vector<Byte>& bytes,
    u64& response_transferred) {
    const bool ok = memory.read_bytes(
        request.address, bytes.data(), bytes.size()).is_ok();
    if (ok) response_transferred = request.size;
    return ok;
}

[[gnu::always_inline]] inline bool serve_write(
    GuestMemory& memory, const Request& request, std::vector<Byte>& bytes,
    u64& response_transferred) {
    const bool ok = memory.write_bytes(
        request.address, bytes.data(), bytes.size()).is_ok();
    if (ok) response_transferred = request.size;
    return ok;
}

void serve_resume(std::mutex& resume_mutex, bool& resumed,
                  u32& suspend_count, std::condition_variable& resume_cv) {
    {
        std::lock_guard lock(resume_mutex);
        resumed = true;
        suspend_count = 0;
    }
    resume_cv.notify_all();
}

[[gnu::always_inline]] inline void serve_primary_suspend_count(
    const Request& request, std::mutex& resume_mutex, bool& resumed,
    u32& suspend_count, u32& running_suspend_count,
    const std::function<bool(bool)>& primary_running_suspend,
    std::condition_variable& resume_cv, u64& response_value) {
    constexpr u32 kMaximumSuspendCount = 127;  // MAXIMUM_SUSPEND_COUNT
    bool released = false;
    {
        std::lock_guard lock(resume_mutex);
        if (request.argument1 == 1 && resumed) {
            // The thread runs: park it here (SuspendThread blocks
            // until the target stops, as on Windows).
            if (running_suspend_count >= kMaximumSuspendCount) {
                response_value = (1ull << 32) | (1ull << 33);
            } else if (running_suspend_count == 0 &&
                       (!primary_running_suspend ||
                        !primary_running_suspend(true))) {
                // Parked once, on the first suspend; deeper
                // suspends only count.
                response_value = (1ull << 32) | (2ull << 33);
            } else {
                response_value = running_suspend_count++;
            }
        } else if (request.argument1 == 2 && resumed) {
            response_value = running_suspend_count;
            if (running_suspend_count > 0 && --running_suspend_count == 0 &&
                primary_running_suspend) {
                (void)primary_running_suspend(false);
            }
        } else if (request.argument1 == 1) {
            if (suspend_count >= kMaximumSuspendCount) {
                response_value = (1ull << 32) | (1ull << 33);
            } else {
                response_value = suspend_count++;
            }
        } else if (request.argument1 == 2) {
            response_value = resumed ? 0 : suspend_count;
            if (!resumed && suspend_count > 0 && --suspend_count == 0) {
                resumed = true;
                released = true;
            }
        } else {
            response_value = resumed ? running_suspend_count : suspend_count;
        }
    }
    if (released) resume_cv.notify_all();
}

[[gnu::always_inline]] inline bool serve_virtual_alloc(
    winapi::VirtualMemoryManager& virtual_memory, const Request& request,
    u64& response_value) {
    response_value = virtual_memory.virtual_alloc(
        request.address, request.size,
        request.argument1, request.argument2);
    return response_value != 0;
}

[[gnu::always_inline]] inline bool serve_virtual_free(
    winapi::VirtualMemoryManager& virtual_memory, const Request& request) {
    return virtual_memory.virtual_free(
        request.address, request.size, request.argument1);
}

[[gnu::always_inline]] inline bool serve_virtual_protect(
    winapi::VirtualMemoryManager& virtual_memory, const Request& request,
    u64& response_value) {
    u32 old_protect = 0;
    const bool ok = virtual_memory.virtual_protect(
        request.address, request.size,
        request.argument1, &old_protect);
    response_value = old_protect;
    return ok;
}

[[gnu::always_inline]] inline bool serve_virtual_query(
    GuestMemory& memory, winapi::VirtualMemoryManager& virtual_memory,
    const Request& request, std::vector<Byte>& bytes,
    u64& response_transferred) {
    bool ok = bytes.size() == sizeof(RemoteMemoryBasicInformation);
    if (ok) {
        winapi::VirtualQueryManager manager(
            memory, &virtual_memory);
        winapi::MemoryBasicInformation queried{};
        const u64 maximum_address =
            static_cast<u64>(request.argument1) |
            (static_cast<u64>(request.argument2) << 32);
        ok = manager.virtual_query(
                 request.address, queried, maximum_address) != 0;
        if (ok) {
            const RemoteMemoryBasicInformation result{
                queried.base_address,
                queried.allocation_base,
                queried.region_size,
                queried.allocation_protect,
                queried.state,
                queried.protect,
                queried.type,
            };
            std::memcpy(bytes.data(), &result, sizeof(result));
            response_transferred = sizeof(result);
        }
    }
    return ok;
}

/// "R,<access>,<flags>,<pid>" -- Process by host pid.
[[gnu::always_inline]] inline u32 import_process_handle(
    std::string_view descriptor, winapi::HandleTable& handle_table) {
    u32 handle = 0;
    std::array<std::string_view, 4> fields{};
    usize field_start = 2;
    bool parsed = true;
    for (usize index = 1; index < fields.size(); ++index) {
        const usize comma = descriptor.find(',', field_start);
        if (index + 1 == fields.size()) {
            if (comma != std::string_view::npos) {
                parsed = false;
                break;
            }
            fields[index] = descriptor.substr(field_start);
        } else {
            if (comma == std::string_view::npos) {
                parsed = false;
                break;
            }
            fields[index] =
                descriptor.substr(field_start, comma - field_start);
            field_start = comma + 1;
        }
    }
    u32 access = 0;
    u32 flags = 0;
    long long pid_value = 0;
    if (parsed) {
        const auto access_end = std::from_chars(
            fields[1].data(),
            fields[1].data() + fields[1].size(), access);
        const auto flags_end = std::from_chars(
            fields[2].data(),
            fields[2].data() + fields[2].size(), flags);
        const auto pid_end = std::from_chars(
            fields[3].data(),
            fields[3].data() + fields[3].size(), pid_value);
        parsed = access_end.ec == std::errc{} &&
                 access_end.ptr ==
                     fields[1].data() + fields[1].size() &&
                 flags_end.ec == std::errc{} &&
                 flags_end.ptr ==
                     fields[2].data() + fields[2].size() &&
                 pid_end.ec == std::errc{} &&
                 pid_end.ptr ==
                     fields[3].data() + fields[3].size() &&
                 pid_value > 0;
    }
    if (parsed) {
        ipc::ProcessObject* process =
            ipc::track_process(static_cast<pid_t>(pid_value));
        if (process != nullptr) {
            handle = handle_table.allocate(
                winapi::HandleType::Process, process, flags,
                access);
        }
    }
    return handle;
}

[[gnu::always_inline]] inline bool serve_import_handle(
    int client, winapi::SyncManager* sync_manager,
    winapi::FileMappingManager* file_mapping_manager,
    winapi::HandleTable* handle_table, winapi::FileManager* file_manager,
    winapi::Kernel32ExtManager* kernel32_ext,
    const std::vector<Byte>& bytes, u64& response_value) {
    bool ok = true;
    const std::string_view descriptor(
        reinterpret_cast<const char*>(bytes.data()), bytes.size());
    u32 handle = 0;
    if (descriptor.starts_with("S,") && sync_manager != nullptr) {
        handle = sync_manager->import_transferred_handle(descriptor);
    } else if (descriptor.starts_with("M,") &&
               file_mapping_manager != nullptr) {
        handle =
            file_mapping_manager->import_transferred_handle(descriptor);
    } else if (descriptor.starts_with("R,") &&
               handle_table != nullptr) {
        handle = import_process_handle(descriptor, *handle_table);
    } else if (descriptor.starts_with("D,") &&
               handle_table != nullptr) {
        // A DXGI shared-resource NT handle.
        handle = winapi::import_shared_resource_transfer(
            *handle_table, descriptor);
    } else if (descriptor.starts_with("J,") && kernel32_ext != nullptr) {
        handle = kernel32_ext->import_job_transfer_descriptor(descriptor);
    } else if (descriptor.starts_with("P,") ||
               descriptor.starts_with("F,")) {
        int transferred_fd = -1;
        ok = receive_fd(client, transferred_fd);
        if (ok && file_manager != nullptr) {
            handle = file_manager->import_transferred_handle(
                descriptor, transferred_fd);
        } else {
            if (transferred_fd >= 0) ::close(transferred_fd);
            ok = false;
        }
    }
    response_value = handle;
    return ok && handle != 0;
}

[[gnu::always_inline]] inline bool serve_snapshot(
    Operation operation, const Request& request,
    const ModuleSnapshotHandler& module_snapshot,
    std::mutex& window_scene_snapshot_mutex,
    const WindowSceneSnapshotHandler& window_scene_snapshot,
    std::vector<Byte>& bytes, u64& response_transferred) {
    // Validate before fetching local state; do not allocate from an
    // untrusted request length or invoke the handler on bad frames.
    bool ok = request.address == 0 && request.argument1 == 0 &&
              request.argument2 == 0 && request.reserved == 0 &&
              request.size <= kMaxTransfer;
    std::optional<std::vector<Byte>> snapshot;
    if (ok) {
        if (operation == Operation::ModuleSnapshot) {
            if (module_snapshot) {
                snapshot = encode_module_snapshot(
                    module_snapshot(), static_cast<usize>(request.size));
            }
        } else {
            WindowSceneSnapshotHandler handler;
            {
                std::lock_guard lock(window_scene_snapshot_mutex);
                handler = window_scene_snapshot;
            }
            if (handler) snapshot = handler();
        }
    }
    ok = ok && snapshot.has_value() && snapshot->size() <= request.size;
    if (ok) {
        bytes = std::move(*snapshot);
        response_transferred = static_cast<u64>(bytes.size());
    }
    return ok;
}

[[gnu::always_inline]] inline bool serve_export_handle(
    winapi::HandleTable* handle_table, winapi::SyncManager* sync_manager,
    winapi::FileMappingManager* file_mapping_manager,
    winapi::FileManager* file_manager, winapi::Kernel32ExtManager* kernel32_ext,
    const Request& request,
    std::vector<Byte>& bytes, u64& response_transferred,
    int& export_pipe_fd) {
    bool ok = true;
    constexpr u32 DUPLICATE_CLOSE_SOURCE = 0x00000001;
    constexpr u32 DUPLICATE_SAME_ACCESS = 0x00000002;
    const auto source = static_cast<winapi::Handle>(request.address);
    const bool same_access =
        (request.argument2 & DUPLICATE_SAME_ACCESS) != 0;
    const bool close_source =
        (request.argument2 & DUPLICATE_CLOSE_SOURCE) != 0;
    const u32 access = same_access
        ? (handle_table != nullptr
               ? handle_table->get_access(source)
               : winapi::HandleAccess::All)
        : request.argument1;
    std::optional<std::string> descriptor;
    int pipe_fd = -1;
    if (handle_table != nullptr &&
        handle_table->get_type(source) ==
            winapi::HandleType::Process) {
        auto* process = static_cast<ipc::ProcessObject*>(
            handle_table->get(source, winapi::HandleType::Process));
        if (process != nullptr) {
            descriptor =
                "R," + std::to_string(access) + ",0," +
                std::to_string(
                    static_cast<long long>(process->pid));
        }
    }
    if (!descriptor && handle_table != nullptr &&
        handle_table->get_type(source) ==
            winapi::HandleType::SharedResource) {
        descriptor = winapi::prepare_shared_resource_transfer(
            *handle_table, source, access, /*inherit=*/false);
    }
    if (!descriptor && handle_table != nullptr && kernel32_ext != nullptr &&
        handle_table->get_type(source) == winapi::HandleType::Job) {
        descriptor = kernel32_ext->prepare_job_transfer_descriptor(source, access, false);
    }
    if (!descriptor && sync_manager != nullptr) {
        descriptor = sync_manager->prepare_transferred_handle(
            source, access, /*inheritable=*/false);
    }
    if (!descriptor && file_mapping_manager != nullptr) {
        descriptor =
            file_mapping_manager->prepare_transferred_handle(
                source, access, /*inheritable=*/false);
    }
    if (!descriptor && file_manager != nullptr) {
        descriptor = file_manager->prepare_transferred_handle(
            source, access, /*inheritable=*/false, pipe_fd);
    }
    if (!descriptor || descriptor->size() > bytes.size()) {
        if (pipe_fd >= 0) ::close(pipe_fd);
        ok = false;
    } else {
        std::memcpy(bytes.data(), descriptor->data(),
                    descriptor->size());
        response_transferred = descriptor->size();
        export_pipe_fd = pipe_fd;
        // Do not honor close_source here. Closing the last section
        // handle before the peer imports drops SharedMemory lifetime
        // refs and unlinks POSIX shm (especially when the sender never
        // MapViewOfFile'd). Callers apply DUPLICATE_CLOSE_SOURCE via
        // remote_close_handle after a successful local import.
        (void)close_source;
    }
    return ok;
}

[[gnu::always_inline]] inline bool serve_close_handle(
    winapi::HandleTable* handle_table, const Request& request) {
    bool ok = true;
    const auto handle =
        static_cast<winapi::Handle>(request.address);
    if (handle_table == nullptr || handle == 0) {
        ok = false;
    } else {
        ok = handle_table->close(handle);
    }
    return ok;
}

[[gnu::always_inline]] inline bool serve_present_window_pixels(
    const WindowPresentHandler& window_present, const Request& request,
    const std::vector<Byte>& bytes, u64& response_transferred) {
    const auto hwnd = request.argument1;
    const i32 width = static_cast<i32>(request.address & 0xffffffffu);
    const i32 height =
        static_cast<i32>((request.address >> 32) & 0xffffffffu);
    const u64 expected =
        (width > 0 && height > 0)
            ? static_cast<u64>(width) * static_cast<u64>(height) * 4ull
            : 0ull;
    const bool ok = window_present && width > 0 && height > 0 &&
         expected == request.size &&
         bytes.size() == static_cast<usize>(expected) &&
         window_present(hwnd, std::span<const Byte>(bytes), width,
                        height);
    if (ok) response_transferred = request.size;
    VITREO_TRACE(
        "[ipc] PresentWindowPixels hwnd=0x%x %dx%d bytes=%llu -> %s\n",
        hwnd, width, height,
        static_cast<unsigned long long>(request.size),
        ok ? "ok" : "FAIL");
    return ok;
}

[[gnu::always_inline]] inline bool serve_present_window_surface(
    const WindowSurfacePresentHandler& window_surface_present,
    const Request& request) {
    const u32 hwnd = request.argument1;
    const u64 shared_handle = request.address;
    const i32 width = static_cast<i32>(request.size & 0xffffffffu);
    const i32 height =
        static_cast<i32>((request.size >> 32) & 0xffffffffu);
    // Microsoft Learn, IDXGISwapChain::Present: SyncInterval 0
    // presents immediately, 1-4 waits that many vertical blanks.
    // Anything else is invalid, so clamp rather than trust a peer.
    const u32 sync_interval =
        request.argument2 <= 4u ? request.argument2 : 1u;
    const u32 src_x = request.reserved & 0xFFFFu;
    const u32 src_y = (request.reserved >> 16) & 0xFFFFu;
    // A zero rectangle clears a fully clipped visual without hiding its HWND.
    const bool empty = width == 0 && height == 0 && src_x == 0 && src_y == 0;
    const bool ok = hwnd != 0 && shared_handle != 0 &&
         ((width > 0 && height > 0) || empty) &&
         window_surface_present &&
         window_surface_present(
             hwnd, shared_handle, width, height, sync_interval,
             src_x, src_y);
    VITREO_TRACE(
        "[ipc] PresentWindowSurface hwnd=0x%x handle=0x%llx "
        "%dx%d -> %s\n",
        hwnd, static_cast<unsigned long long>(shared_handle),
        width, height, ok ? "ok" : "FAIL");
    return ok;
}

[[gnu::always_inline]] inline bool serve_refresh_window_pixels(
    const WindowRefreshHandler& window_refresh, const Request& request) {
    const u32 hwnd = request.argument1;
    const bool ok = hwnd != 0 && window_refresh && window_refresh(hwnd);
    VITREO_TRACE(
        "[ipc] RefreshWindowPixels hwnd=0x%x -> %s\n", hwnd,
        ok ? "ok" : "FAIL");
    return ok;
}

[[gnu::always_inline]] inline bool serve_set_window_pos(
    const WindowSetWindowPosHandler& window_set_window_pos,
    const Request& request) {
    const u32 hwnd = request.argument1;
    const u32 insert_after =
        static_cast<u32>(request.address & 0xffffffffu);
    const i32 x = static_cast<i32>(
        (request.address >> 32) & 0xffffffffu);
    const i32 y = static_cast<i32>(request.size & 0xffffffffu);
    const i32 cx = static_cast<i32>(
        (request.size >> 32) & 0xffffffffu);
    const i32 cy = static_cast<i32>(request.reserved);
    const u32 flags = request.argument2;
    const bool ok = hwnd != 0 && window_set_window_pos &&
         window_set_window_pos(hwnd, insert_after, x, y, cx, cy,
                               flags);
    VITREO_TRACE(
        "[ipc] SetWindowPos hwnd=0x%x after=0x%x "
        "(%d,%d %dx%d) flags=0x%x -> %s\n",
        hwnd, insert_after, x, y, cx, cy, flags,
        ok ? "ok" : "FAIL");
    return ok;
}

[[gnu::always_inline]] inline bool serve_show_window(
    const WindowShowHandler& window_show, const Request& request,
    u64& response_value) {
    const u32 hwnd = request.argument1;
    const i32 cmd = static_cast<i32>(request.argument2);
    const auto shown = hwnd != 0 && window_show ? window_show(hwnd, cmd)
                                                : std::nullopt;
    const bool ok = shown.has_value();
    if (ok) response_value = *shown;
    VITREO_TRACE("[ipc] ShowWindow hwnd=0x%x cmd=%d -> %s 0x%llx\n", hwnd, cmd,
                 ok ? "ok" : "FAIL", static_cast<unsigned long long>(response_value));
    return ok;
}

[[gnu::always_inline]] inline bool serve_set_foreground_window(
    const WindowSetForegroundHandler& set_foreground, const Request& request,
    u64& response_value) {
    const u32 hwnd = request.argument1;
    const auto done = hwnd != 0 && set_foreground ? set_foreground(hwnd)
                                                  : std::nullopt;
    if (done) response_value = *done ? 1 : 0;
    VITREO_TRACE("[ipc] SetForegroundWindow hwnd=0x%x -> %s %d\n", hwnd,
                 done ? "ok" : "FAIL", done && *done ? 1 : 0);
    return done.has_value();
}

[[gnu::always_inline]] inline void serve_primary_thread_context(
    std::mutex& resume_mutex, const bool& resumed_state,
    const PrimaryContextHandler& primary_context, const Request& request,
    u64& response_value) {
    constexpr u32 STATUS_INVALID_HANDLE = 0xC0000008u;
    bool resumed = false;
    {
        std::lock_guard lock(resume_mutex);
        resumed = resumed_state;
    }
    // The handler serves the held start state and, once the thread
    // runs, its live (or parked) register file.
    (void)resumed;
    response_value = primary_context
        ? primary_context(request.argument1 != 0, request.address,
                          request.argument2 != 0)
        : STATUS_INVALID_HANDLE;
}

[[gnu::always_inline]] inline bool serve_set_parent(
    const WindowSetParentHandler& window_set_parent, const Request& request) {
    const u32 child = request.argument1;
    const u32 parent = request.argument2;
    const bool ok = child != 0 && window_set_parent &&
         window_set_parent(child, parent);
    VITREO_TRACE("[ipc] SetParent child=0x%x parent=0x%x -> %s\n",
                 child, parent, ok ? "ok" : "FAIL");
    return ok;
}

[[gnu::always_inline]] inline bool serve_hit_test_window(
    const WindowHitTestHandler& window_hit_test, const Request& request,
    u64& response_value) {
    const u32 hwnd = request.argument1;
    const i32 screen_x = static_cast<i32>(
        static_cast<i16>(request.address & 0xffffu));
    const i32 screen_y = static_cast<i32>(
        static_cast<i16>((request.address >> 16) & 0xffffu));
    const bool ok = hwnd != 0 && window_hit_test;
    if (ok) {
        response_value = static_cast<u64>(static_cast<u32>(
            window_hit_test(hwnd, screen_x, screen_y)));
    }
    VITREO_TRACE("[ipc] HitTestWindow hwnd=0x%x (%d,%d) -> %llu %s\n",
                 hwnd, screen_x, screen_y,
                 static_cast<unsigned long long>(response_value),
                 ok ? "ok" : "FAIL");
    return ok;
}

[[gnu::always_inline]] inline bool serve_post_thread_message(
    const ThreadMessageHandler& thread_message, const Request& request,
    std::optional<PostedMessagePoint> cursor) {
    const u32 message = request.argument1;
    const bool ok = thread_message &&
         thread_message(message, request.address, request.size, cursor);
    ipc_log(
        "received PostThreadMessage msg=0x%x wParam=0x%llx "
        "lParam=0x%llx result=%d",
        message, static_cast<unsigned long long>(request.address),
        static_cast<unsigned long long>(request.size), ok ? 1 : 0);
    VITREO_TRACE(
        "[ipc] PostThreadMessage msg=0x%x wParam=0x%llx "
        "lParam=0x%llx -> %s\n",
        message, static_cast<unsigned long long>(request.address),
        static_cast<unsigned long long>(request.size),
        ok ? "ok" : "FAIL");
    return ok;
}

[[gnu::always_inline]] inline bool serve_post_window_message(
    const WindowPostMessageHandler& window_post_message,
    const Request& request, std::optional<PostedMessagePoint> cursor) {
    const bool ok = request.argument1 != 0 && window_post_message &&
         window_post_message(request.argument1, request.argument2,
                             request.address, request.size, cursor);
    VITREO_TRACE(
        "[ipc] PostWindowMessage hwnd=0x%x msg=0x%x wParam=0x%llx "
        "lParam=0x%llx -> %s\n",
        request.argument1, request.argument2,
        static_cast<unsigned long long>(request.address),
        static_cast<unsigned long long>(request.size),
        ok ? "ok" : "FAIL");
    return ok;
}

[[gnu::always_inline]] inline bool serve_win_event(
    const WinEventHandler& win_event, const Request& request) {
    if (!win_event) return false;
    win_event(RemoteWinEvent{
        request.argument1, request.argument2,
        static_cast<i32>(request.address >> 32), static_cast<i32>(request.address),
        request.reserved, static_cast<u32>(request.size >> 32),
        static_cast<u32>(request.size)});
    return true;
}

[[gnu::always_inline]] inline bool serve_call_guest(
    const GuestCallHandler& guest_call, const Request& request,
    const std::vector<Byte>& bytes, u64& response_value) {
    const u32 argument_count = request.argument1;
    bool ok = guest_call && request.address != 0 &&
         argument_count <= kMaxGuestCallArguments &&
         request.size ==
             static_cast<u64>(argument_count) * sizeof(u64) &&
         bytes.size() == static_cast<usize>(request.size);
    if (ok) {
        std::vector<u64> arguments(argument_count);
        if (!bytes.empty()) {
            std::memcpy(arguments.data(), bytes.data(), bytes.size());
        }
        const auto result = guest_call(
            request.address, std::span<const u64>(arguments),
            request.argument2 != 0);
        ok = result.has_value();
        if (ok) response_value = *result;
    }
    return ok;
}

[[gnu::always_inline]] inline bool serve_marshal_com_interface(
    const ComInterfaceMarshalHandler& com_interface_marshal,
    const Request& request, const std::vector<Byte>& bytes,
    u64& response_value) {
    bool ok = com_interface_marshal && request.argument1 != 0 &&
         request.address != 0 &&
         (request.argument2 == 4 || request.argument2 == 8) &&
         bytes.size() == 16;
    if (ok) {
        response_value = com_interface_marshal(
            request.argument1, request.address, request.argument2,
            std::span<const Byte>(bytes));
        ok = response_value != 0;
    }
    return ok;
}

[[gnu::always_inline]] inline void send_reply(
    int client, Operation operation, bool ok, u64 response_value,
    u64 response_transferred, const std::vector<Byte>& bytes,
    int export_pipe_fd) {
    const Response response{
        kMagic, kVersion, ok ? 1u : 0u, 0,
        ok ? response_transferred : 0u,
        response_value};
    (void)send_all(client, &response, sizeof(response));
    if (ok && response_transferred > 0 &&
        (operation == Operation::Read ||
         operation == Operation::VirtualQuery ||
         operation == Operation::ExportHandle ||
         returns_snapshot(operation))) {
        (void)send_all(client, bytes.data(),
                       static_cast<usize>(response_transferred));
    }
    if (export_pipe_fd >= 0) {
        if (ok) (void)send_fd(client, export_pipe_fd);
        ::close(export_pipe_fd);
    }
}

} // namespace

void RemoteMemoryServer::serve() {
    for (;;) {
        const int client = own_socket(::accept(m_listener, nullptr, nullptr));
        if (client < 0) {
            if (errno == EINTR) continue;
            return;
        }
        Request request{};
        bool ok = receive_all(client, &request, sizeof(request)) &&
                  request.magic == kMagic && request.version == kVersion;
        const auto operation = static_cast<Operation>(request.operation);
        if (ok) {
            if (request_exceeds_size_limit(operation, request)) {
                ok = false;
            }
        }
        if (ok && operation == Operation::SendWindowMessage) {
            serve_send_window_message(client, request, m_window_send_message);
            continue;
        }
        if (ok && operation == Operation::JobKillOnCloseLink) {
            serve_job_kill_on_close_link(client);
            continue;
        }
        std::vector<Byte> bytes;
        ok = receive_request_bytes(client, operation, request, ok, bytes);
        std::optional<PostedMessagePoint> posted_cursor;
        if (ok && posts_message(operation) && request.reserved != 0) {
            auto& point = posted_cursor.emplace();
            ok = request.reserved == kPostedMessageHasPoint &&
                 receive_all(client, &point, sizeof(point));
        }

        u64 response_value = 0;
        u64 response_transferred = 0;
        int export_pipe_fd = -1;
        if (ok) {
            switch (operation) {
            case Operation::Read:
                ok = serve_read(m_memory, request, bytes, response_transferred);
                break;
            case Operation::Write:
                ok = serve_write(m_memory, request, bytes, response_transferred);
                break;
            case Operation::Resume:
                serve_resume(m_resume_mutex, m_resumed, m_suspend_count,
                             m_resume_cv);
                break;
            case Operation::ThreadIoPending:
                response_value = winapi::io_pending_count(request.argument1);
                break;
            case Operation::WatchSharedJob:
                ok = m_kernel32_ext != nullptr &&
                     m_kernel32_ext->watch_shared_job_member(request.address);
                break;
            case Operation::PrimarySuspendCount:
                serve_primary_suspend_count(
                    request, m_resume_mutex, m_resumed, m_suspend_count,
                    m_running_suspend_count, m_primary_running_suspend,
                    m_resume_cv, response_value);
                break;
            case Operation::VirtualAlloc:
                ok = serve_virtual_alloc(m_virtual_memory, request,
                                         response_value);
                break;
            case Operation::VirtualFree:
                ok = serve_virtual_free(m_virtual_memory, request);
                break;
            case Operation::VirtualProtect:
                ok = serve_virtual_protect(m_virtual_memory, request,
                                           response_value);
                break;
            case Operation::VirtualQuery:
                ok = serve_virtual_query(m_memory, m_virtual_memory, request,
                                         bytes, response_transferred);
                break;
            case Operation::ImportHandle:
                ok = serve_import_handle(
                    client, m_sync_manager, m_file_mapping_manager,
                    m_handle_table, m_file_manager, m_kernel32_ext, bytes, response_value);
                break;
            case Operation::WindowSceneSnapshot:
            case Operation::ModuleSnapshot:
                ok = serve_snapshot(
                    operation, request, m_module_snapshot,
                    m_window_scene_snapshot_mutex, m_window_scene_snapshot,
                    bytes, response_transferred);
                break;
            case Operation::ExportHandle:
                ok = serve_export_handle(
                    m_handle_table, m_sync_manager, m_file_mapping_manager,
                    m_file_manager, m_kernel32_ext, request, bytes, response_transferred,
                    export_pipe_fd);
                break;
            case Operation::CloseHandle:
                ok = serve_close_handle(m_handle_table, request);
                break;
            case Operation::PresentWindowPixels:
                ok = serve_present_window_pixels(m_window_present, request,
                                                 bytes, response_transferred);
                break;
            case Operation::PresentWindowSurface:
                ok = serve_present_window_surface(m_window_surface_present,
                                                  request);
                break;
            case Operation::RefreshWindowPixels:
                ok = serve_refresh_window_pixels(m_window_refresh, request);
                break;
            case Operation::SetWindowPos:
                ok = serve_set_window_pos(m_window_set_window_pos, request);
                break;
            case Operation::ShowWindow:
                ok = serve_show_window(m_window_show, request, response_value);
                break;
            case Operation::SetForegroundWindow:
                ok = serve_set_foreground_window(m_window_set_foreground, request,
                                                 response_value);
                break;
            case Operation::PrimaryThreadContext:
                serve_primary_thread_context(m_resume_mutex, m_resumed,
                                             m_primary_context, request,
                                             response_value);
                break;
            case Operation::SetParent:
                ok = serve_set_parent(m_window_set_parent, request);
                break;
            case Operation::HitTestWindow:
                ok = serve_hit_test_window(m_window_hit_test, request,
                                           response_value);
                break;
            case Operation::PostThreadMessage:
                ok = serve_post_thread_message(m_thread_message, request, posted_cursor);
                break;
            case Operation::PostWindowMessage:
                ok = serve_post_window_message(m_window_post_message, request, posted_cursor);
                break;
            case Operation::WinEvent:
                ok = serve_win_event(m_win_event, request);
                break;
            case Operation::CallGuest:
                ok = serve_call_guest(m_guest_call, request, bytes,
                                      response_value);
                break;
            case Operation::MarshalComInterface:
                ok = serve_marshal_com_interface(m_com_interface_marshal,
                                                 request, bytes,
                                                 response_value);
                break;
            case Operation::Shutdown:
                break;
            default:
                ok = false;
                break;
            }
        }

        send_reply(client, operation, ok, response_value,
                   response_transferred, bytes, export_pipe_fd);
        ::close(client);
        if (operation == Operation::Shutdown) return;
    }
}

std::optional<std::vector<Byte>> remote_window_scene_snapshot(pid_t owner_pid) {
    if (owner_pid <= 0) return std::nullopt;
    std::vector<Byte> bytes(static_cast<usize>(kMaxTransfer));
    u64 transferred = 0;
    if (!transact(owner_pid, Operation::WindowSceneSnapshot, 0, 0, 0, 0,
                  {}, bytes, nullptr, &transferred)) return std::nullopt;
    bytes.resize(static_cast<usize>(transferred));
    return bytes;
}

std::optional<winapi::ProcessModuleSnapshot> remote_module_snapshot(pid_t owner_pid) {
    if (owner_pid <= 0) return std::nullopt;
    std::vector<Byte> bytes(static_cast<usize>(kMaxTransfer));
    u64 transferred = 0;
    if (!transact(owner_pid, Operation::ModuleSnapshot, 0, 0, 0, 0,
                  {}, bytes, nullptr, &transferred) || transferred < sizeof(u32)) {
        return std::nullopt;
    }
    u32 bitness = 0;
    std::memcpy(&bitness, bytes.data(), sizeof(bitness));
    if (bitness != 32 && bitness != 64) return std::nullopt;
    winapi::ProcessModuleSnapshot snapshot{bitness == 64, {}};
    usize cursor = sizeof(bitness);
    while (cursor < transferred) {
        ModuleSnapshotRecord record{};
        if (transferred - cursor < sizeof(record)) return std::nullopt;
        std::memcpy(&record, bytes.data() + cursor, sizeof(record));
        cursor += sizeof(record);
        if (record.path_size > transferred - cursor) return std::nullopt;
        snapshot.modules.push_back(winapi::LoadedModuleSnapshot{
            record.base, record.size, record.entry,
            std::string(reinterpret_cast<const char*>(bytes.data() + cursor),
                        record.path_size)});
        cursor += record.path_size;
    }
    return snapshot;
}

bool remote_read_process_memory(
    pid_t pid, GuestAddr address, std::span<Byte> output) {
    return transact(pid, Operation::Read, address, output.size(), 0, 0,
                    {}, output);
}

bool remote_write_process_memory(
    pid_t pid, GuestAddr address, std::span<const Byte> input) {
    return transact(pid, Operation::Write, address, input.size(), 0, 0,
                    input, {});
}

GuestAddr remote_virtual_alloc(
    pid_t pid, GuestAddr address, u64 size, u32 allocation_type, u32 protect) {
    u64 result = 0;
    if (!transact(pid, Operation::VirtualAlloc, address, size,
                  allocation_type, protect, {}, {}, &result)) {
        return 0;
    }
    return result;
}

bool remote_virtual_free(
    pid_t pid, GuestAddr address, u64 size, u32 free_type) {
    return transact(pid, Operation::VirtualFree, address, size,
                    free_type, 0, {}, {});
}

bool remote_virtual_protect(
    pid_t pid, GuestAddr address, u64 size,
    u32 new_protect, u32& old_protect) {
    u64 result = 0;
    if (!transact(pid, Operation::VirtualProtect, address, size,
                  new_protect, 0, {}, {}, &result)) {
        return false;
    }
    old_protect = static_cast<u32>(result);
    return true;
}

bool remote_virtual_query(
    pid_t pid, GuestAddr address, u64 maximum_address,
    RemoteMemoryBasicInformation& information) {
    auto output = std::span<Byte>(
        reinterpret_cast<Byte*>(&information), sizeof(information));
    return transact(
        pid, Operation::VirtualQuery, address, output.size(),
        static_cast<u32>(maximum_address),
        static_cast<u32>(maximum_address >> 32), {}, output);
}

bool remote_resume_primary_thread(pid_t pid) {
    return transact(pid, Operation::Resume, 0, 0, 0, 0, {}, {});
}

std::optional<u32> remote_thread_io_pending(pid_t pid, u32 thread_id) {
    if (pid <= 0) return std::nullopt;
    u64 value = 0;
    if (!transact(pid, Operation::ThreadIoPending, 0, 0, thread_id, 0, {}, {}, &value)) {
        return std::nullopt;
    }
    return static_cast<u32>(value);
}

std::optional<u64> remote_primary_suspend_count(pid_t pid, u32 action) {
    if (pid <= 0) return std::nullopt;
    u64 value = 0;
    if (!transact(pid, Operation::PrimarySuspendCount, 0, 0, action, 0, {}, {}, &value)) {
        return std::nullopt;
    }
    return value;
}

bool remote_watch_shared_job(pid_t member_pid, u64 job_identity) {
    return transact(member_pid, Operation::WatchSharedJob, job_identity, 0, 0, 0, {}, {});
}

int remote_link_job_kill_on_close(pid_t member_pid,
                                  const std::function<bool()>& still_wanted) {
    if (member_pid <= 0 || member_pid == ::getpid()) return -1;
    // Same patience as connect_to (a CREATE_SUSPENDED member publishes its
    // endpoint only after loading), but give up as soon as the caller no
    // longer needs the link: the member exited or the job is gone.
    int fd = -1;
    for (u32 attempt = 0; fd < 0; ++attempt) {
        if (still_wanted && !still_wanted()) return -1;
        fd = connect_once(member_pid);
        if (fd >= 0) break;
        if (errno != ENOENT && errno != ECONNREFUSED) return -1;
        if (!wait_for_endpoint(attempt)) return -1;
    }
    // Only this process may hold the link: a launched child inheriting it
    // would keep the member alive past this process's death.
    (void)::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD) | FD_CLOEXEC);
    suppress_sigpipe(fd);
    const Request request{
        kMagic, kVersion, static_cast<u32>(Operation::JobKillOnCloseLink),
        0, 0, 0, 0, 0};
    Response response{};
    if (!send_all(fd, &request, sizeof(request)) ||
        !receive_all(fd, &response, sizeof(response)) ||
        response.magic != kMagic || response.version != kVersion ||
        response.success == 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void release_job_kill_on_close_link(int link_fd) {
    if (link_fd < 0) return;
    (void)send_all(link_fd, &kKillOnCloseRelease, 1);
    ::close(link_fd);
}

bool remote_process_endpoint_available(pid_t pid) {
    if (pid <= 0) return false;
    const int fd = connect_once(pid);
    if (fd < 0) return false;
    ::close(fd);
    return true;
}

std::optional<u64> remote_call_guest(
    pid_t pid, GuestAddr function, std::span<const u64> arguments,
    bool caller_elevated) {
    if (pid <= 0 || function == 0 ||
        arguments.size() > kMaxGuestCallArguments) {
        return std::nullopt;
    }
    const auto input = std::span<const Byte>(
        reinterpret_cast<const Byte*>(arguments.data()),
        arguments.size_bytes());
    u64 result = 0;
    if (!transact(pid, Operation::CallGuest, function, input.size(),
                  static_cast<u32>(arguments.size()),
                  caller_elevated ? 1u : 0u, input, {},
                  &result)) {
        return std::nullopt;
    }
    return result;
}

GuestAddr remote_marshal_com_interface(
    pid_t pid, u32 owner_pid, GuestAddr object, u32 owner_pointer_size,
    std::span<const Byte> iid) {
    if (pid <= 0 || owner_pid == 0 || object == 0 || iid.size() != 16 ||
        (owner_pointer_size != 4 && owner_pointer_size != 8)) {
        return 0;
    }
    u64 result = 0;
    if (!transact(pid, Operation::MarshalComInterface, object, iid.size(),
                  owner_pid, owner_pointer_size, iid, {}, &result)) {
        return 0;
    }
    return result;
}

u32 remote_import_handle(
    pid_t pid, std::string_view descriptor, int transferred_fd) {
    // Consume transferred_fd even on early failure so callers can pass ownership.
    struct FdCloser {
        int fd;
        ~FdCloser() {
            if (fd >= 0) ::close(fd);
        }
    } closer{transferred_fd};

    u64 result = 0;
    const auto input = std::span<const Byte>(
        reinterpret_cast<const Byte*>(descriptor.data()), descriptor.size());
    const int fd = connect_to(pid);
    if (fd < 0) return 0;
    const Request request{
        kMagic, kVersion, static_cast<u32>(Operation::ImportHandle), 0,
        0, static_cast<u64>(input.size()), 0, 0};
    bool ok = send_all(fd, &request, sizeof(request));
    if (ok && !input.empty()) {
        ok = send_all(fd, input.data(), input.size());
    }
    if (ok && (descriptor.starts_with("P,") || descriptor.starts_with("F,"))) {
        if (closer.fd < 0) {
            ok = false;
        } else {
            ok = send_fd(fd, closer.fd);
            ::close(closer.fd);
            closer.fd = -1;
        }
    }
    Response response{};
    if (ok) ok = receive_all(fd, &response, sizeof(response));
    ::close(fd);
    if (!ok || response.magic != kMagic || response.version != kVersion ||
        response.success == 0) {
        return 0;
    }
    result = response.value;
    return static_cast<u32>(result);
}

std::optional<std::string> remote_export_handle(
    pid_t pid, u32 source_handle, u32 desired_access, bool same_access,
    bool /*close_source*/, int* out_transferred_fd) {
    constexpr u32 DUPLICATE_SAME_ACCESS = 0x00000002;
    constexpr usize kMaxDescriptor = 2048;
    if (out_transferred_fd != nullptr) *out_transferred_fd = -1;

    // CLOSE_SOURCE is applied by the caller via remote_close_handle after
    // import (see Operation::CloseHandle). Passing it here is ignored so a
    // last-handle anonymous section survives until the importer attaches.
    const u32 options = same_access ? DUPLICATE_SAME_ACCESS : 0u;
    const int fd = connect_to(pid);
    if (fd < 0) return std::nullopt;

    const Request request{
        kMagic, kVersion, static_cast<u32>(Operation::ExportHandle),
        desired_access, static_cast<GuestAddr>(source_handle),
        static_cast<u64>(kMaxDescriptor), options, 0};
    bool ok = send_all(fd, &request, sizeof(request));
    Response response{};
    if (ok) ok = receive_all(fd, &response, sizeof(response));
    std::array<Byte, kMaxDescriptor> buffer{};
    if (ok && response.magic == kMagic && response.version == kVersion &&
        response.success != 0 && response.transferred > 0 &&
        response.transferred <= kMaxDescriptor) {
        ok = receive_all(fd, buffer.data(),
                         static_cast<usize>(response.transferred));
    } else {
        ok = false;
    }
    std::optional<std::string> descriptor;
    if (ok) {
        descriptor = std::string(
            reinterpret_cast<const char*>(buffer.data()),
            static_cast<usize>(response.transferred));
        if (descriptor->starts_with("P,") || descriptor->starts_with("F,")) {
            int transferred = -1;
            if (!receive_fd(fd, transferred)) {
                if (transferred >= 0) ::close(transferred);
                descriptor.reset();
            } else if (out_transferred_fd != nullptr) {
                *out_transferred_fd = transferred;
            } else {
                ::close(transferred);
            }
        }
    }
    ::close(fd);
    return descriptor;
}

bool remote_close_handle(pid_t pid, u32 handle) {
    if (pid <= 0 || handle == 0) return false;
    return transact(pid, Operation::CloseHandle,
                    static_cast<GuestAddr>(handle), 0, 0, 0, {}, {});
}

bool remote_present_window_pixels(
    pid_t owner_host_pid, u32 hwnd, std::span<const Byte> rgba, i32 width,
    i32 height) {
    if (owner_host_pid <= 0 || hwnd == 0 || width <= 0 || height <= 0 ||
        rgba.size() !=
            static_cast<usize>(width) * static_cast<usize>(height) * 4u) {
        return false;
    }
    const GuestAddr dims =
        static_cast<GuestAddr>(static_cast<u32>(width)) |
        (static_cast<GuestAddr>(static_cast<u32>(height)) << 32);
    return transact(owner_host_pid, Operation::PresentWindowPixels, dims,
                    rgba.size(), hwnd, 0, rgba, {});
}

bool remote_present_window_surface(
    pid_t owner_host_pid, u32 hwnd, u64 shared_handle, i32 width, i32 height,
    u32 sync_interval, u32 src_x, u32 src_y) {
    const bool empty = width == 0 && height == 0 && src_x == 0 && src_y == 0;
    if (owner_host_pid <= 0 || hwnd == 0 || shared_handle == 0 ||
        (!empty && (width <= 0 || height <= 0)) ||
        src_x > 0xFFFFu || src_y > 0xFFFFu) {
        return false;
    }
    const u64 dims = static_cast<u64>(static_cast<u32>(width)) |
                     (static_cast<u64>(static_cast<u32>(height)) << 32);
    // argument2 carries the guest's IDXGISwapChain::Present SyncInterval. It
    // has to cross the process boundary because the OWNER holds the layer:
    // dropping it here is what made every hosted child window display-synced
    // regardless of what its guest asked for.
    // `reserved` carries the source origin of the presented rectangle
    // inside the shared texture (16 bits each); `size` is the presented
    // size. Without the origin the owner shows a pooled chain in full.
    const u32 origin = (src_x & 0xFFFFu) | ((src_y & 0xFFFFu) << 16);
    return transact(owner_host_pid, Operation::PresentWindowSurface,
                    shared_handle, dims, hwnd, sync_interval, {}, {},
                    nullptr, nullptr, origin);
}

bool remote_refresh_window_pixels(pid_t owner_host_pid, u32 hwnd) {
    if (owner_host_pid <= 0 || hwnd == 0) return false;
    return transact(owner_host_pid, Operation::RefreshWindowPixels, 0, 0,
                    hwnd, 0, {}, {});
}

bool remote_set_window_pos(pid_t owner_host_pid, u32 hwnd, u32 insert_after,
                           i32 x, i32 y, i32 cx, i32 cy, u32 flags) {
    if (owner_host_pid <= 0 || hwnd == 0) return false;
    const GuestAddr after_x =
        static_cast<GuestAddr>(insert_after) |
        (static_cast<GuestAddr>(static_cast<u32>(x)) << 32);
    const u64 y_cx = static_cast<u64>(static_cast<u32>(y)) |
                     (static_cast<u64>(static_cast<u32>(cx)) << 32);
    return transact(owner_host_pid, Operation::SetWindowPos, after_x, y_cx,
                    hwnd, flags, {}, {}, nullptr, nullptr,
                    static_cast<u32>(cy));
}

bool remote_show_window(pid_t owner_host_pid, u32 hwnd, i32 cmd, u64& result) {
    if (owner_host_pid <= 0 || hwnd == 0) return false;
    u64 value = 0;
    if (!transact(owner_host_pid, Operation::ShowWindow, 0, 0, hwnd, static_cast<u32>(cmd), {},
                  {}, &value)) {
        return false;
    }
    result = value;
    return true;
}

bool remote_set_foreground_window(pid_t owner_host_pid, u32 hwnd, bool& result) {
    if (owner_host_pid <= 0 || hwnd == 0) return false;
    u64 value = 0;
    if (!transact(owner_host_pid, Operation::SetForegroundWindow, 0, 0, hwnd, 0, {}, {},
                  &value)) {
        return false;
    }
    result = value != 0;
    return true;
}

std::optional<u32> remote_primary_thread_context(
    pid_t pid, bool set, GuestAddr record, bool is_64bit) {
    if (pid <= 0 || record == 0) return std::nullopt;
    u64 value = 0;
    if (!transact(pid, Operation::PrimaryThreadContext, record, 0,
                  set ? 1u : 0u, is_64bit ? 1u : 0u, {}, {}, &value)) {
        return std::nullopt;
    }
    return static_cast<u32>(value);
}

bool remote_set_parent(pid_t owner_host_pid, u32 child, u32 parent) {
    if (owner_host_pid <= 0 || child == 0) return false;
    return transact(owner_host_pid, Operation::SetParent, 0, 0, child, parent,
                    {}, {});
}

bool remote_hit_test_window(pid_t owner_host_pid, u32 hwnd, i32 screen_x,
                            i32 screen_y, i32& hit) {
    if (owner_host_pid <= 0 || hwnd == 0) return false;
    const u64 point = (static_cast<u64>(static_cast<u16>(screen_x))) |
                      (static_cast<u64>(static_cast<u16>(screen_y)) << 16);
    u64 value = 0;
    if (!transact(owner_host_pid, Operation::HitTestWindow, point, 0, hwnd, 0,
                  {}, {}, &value)) {
        return false;
    }
    hit = static_cast<i32>(static_cast<u32>(value));
    return true;
}

bool remote_send_message(pid_t owner_host_pid, u32 hwnd, u32 message,
                         u64 wparam, u64 lparam, u32 flags, u32 timeout_ms,
                         std::span<const Byte> payload, u32 out_capacity,
                         RemoteSendStatus& status, u64& lresult,
                         std::vector<Byte>& out) {
    if (owner_host_pid <= 0 || hwnd == 0) return false;
    if (sizeof(SendHeader) + payload.size() > kMaxTransfer) return false;
    std::vector<Byte> in(sizeof(SendHeader) + payload.size());
    const SendHeader h{wparam, lparam, flags, timeout_ms, out_capacity, 0};
    std::memcpy(in.data(), &h, sizeof(h));
    if (!payload.empty()) {
        std::memcpy(in.data() + sizeof(h), payload.data(), payload.size());
    }
    const int fd = connect_to(owner_host_pid);
    if (fd < 0) return false;
    const Request request{kMagic, kVersion,
                          static_cast<u32>(Operation::SendWindowMessage), hwnd,
                          0, static_cast<u64>(in.size()), message, 0};
    bool ok = send_all(fd, &request, sizeof(request)) &&
              send_all(fd, in.data(), in.size());
    Response response{};
    if (ok) ok = receive_all(fd, &response, sizeof(response));
    ok = ok && response.magic == kMagic && response.version == kVersion &&
         response.success != 0 && response.transferred <= out_capacity;
    out.clear();
    if (ok && response.transferred > 0) {
        out.resize(static_cast<usize>(response.transferred));
        ok = receive_all(fd, out.data(), out.size());
    }
    ::close(fd);
    if (!ok) return false;
    status = static_cast<RemoteSendStatus>(response.reserved);
    lresult = response.value;
    return true;
}

static bool post_peer_message(pid_t owner, Operation operation, u32 argument1,
                              u32 argument2, u64 wparam, u64 lparam,
                              std::optional<PostedMessagePoint> cursor) {
    const auto bytes = cursor
        ? std::span<const Byte>{reinterpret_cast<const Byte*>(&*cursor), sizeof(*cursor)}
        : std::span<const Byte>{};
    // The fixed-sized trailer leaves lParam and the legacy request layout intact.
    return transact(owner, operation, wparam, lparam, argument1, argument2, bytes, {},
                    nullptr, nullptr, cursor ? kPostedMessageHasPoint : 0u);
}

bool remote_post_message(pid_t owner_host_pid, u32 hwnd, u32 message,
                         u64 wparam, u64 lparam, std::optional<PostedMessagePoint> cursor) {
    if (owner_host_pid <= 0 || hwnd == 0) return false;
    return post_peer_message(owner_host_pid, Operation::PostWindowMessage,
                             hwnd, message, wparam, lparam, cursor);
}

bool remote_win_event(pid_t pid, const RemoteWinEvent& event) {
    if (pid <= 0) return false;
    const auto pack = [](u32 high, u32 low) { return static_cast<u64>(high) << 32 | low; };
    return transact(pid, Operation::WinEvent,
                    pack(static_cast<u32>(event.object_id), static_cast<u32>(event.child_id)),
                    pack(event.thread_id, event.time), event.event, event.hwnd, {}, {},
                    nullptr, nullptr, event.process_id);
}

bool remote_post_thread_message(pid_t owner_host_pid, u32 message, u64 wparam,
                                u64 lparam, std::optional<PostedMessagePoint> cursor) {
    if (owner_host_pid <= 0) return false;
    return post_peer_message(owner_host_pid, Operation::PostThreadMessage,
                             message, 0, wparam, lparam, cursor);
}

} // namespace vitreo::ipc
