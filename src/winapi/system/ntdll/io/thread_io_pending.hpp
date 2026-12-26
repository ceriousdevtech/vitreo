// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file thread_io_pending.hpp
/// @brief Per-thread count of outstanding I/O: what GetThreadIOPendingFlag and
///        NtQueryInformationThread(ThreadIsIoPending) report.
///
/// Windows (tools/oracle_probe/thread_io_pending_probe.expected, x86 = x64):
/// a thread has I/O pending while a request it issued is outstanding: an
/// overlapped pipe ReadFile or ConnectNamedPipe, a ReadDirectoryChangesW, a
/// socket recv, or a synchronous read the thread is blocked in. The request
/// stops counting once its completion is recorded or it is cancelled
/// (CancelIoEx from another thread). It counts for the thread that issued it,
/// not the one asking. A pipe request still counts when the pipe is
/// associated with an I/O completion port; a socket request on a socket
/// associated with one does not (it is thread-agnostic). An exited thread
/// has none.
///
/// Each pending request holds an IoPendingMark for its issuing thread for as
/// long as the subsystem keeps the request in its pending table, so every way
/// a request leaves that table (completion, cancellation, handle close,
/// shutdown) releases it. A thread blocked in synchronous I/O holds an
/// IoPendingScope.

#include <vitreo/common.hpp>

#include <memory>

namespace vitreo::winapi::inline ntdll {

/// One outstanding request of one thread; the count drops when the last copy
/// is released.
class IoPendingMark {
public:
    explicit IoPendingMark(u32 thread_id) noexcept;
    ~IoPendingMark();
    IoPendingMark(const IoPendingMark&) = delete;
    IoPendingMark& operator=(const IoPendingMark&) = delete;

private:
    u32 m_thread_id;
};

using IoPendingToken = std::shared_ptr<IoPendingMark>;

/// A token for a request the CURRENT guest thread is issuing now.
[[nodiscard]] IoPendingToken io_pending_for_current_thread();
/// A token for a request issued by guest thread @p thread_id (0 = none).
[[nodiscard]] IoPendingToken io_pending_for_thread(u32 thread_id);

/// The current guest thread is blocked in synchronous I/O for this scope.
class IoPendingScope {
public:
    IoPendingScope();
    IoPendingScope(const IoPendingScope&) = delete;
    IoPendingScope& operator=(const IoPendingScope&) = delete;

private:
    IoPendingToken m_token;
};

/// Outstanding requests of guest thread @p thread_id in this process.
[[nodiscard]] u32 io_pending_count(u32 thread_id) noexcept;

} // namespace vitreo::winapi::ntdll
