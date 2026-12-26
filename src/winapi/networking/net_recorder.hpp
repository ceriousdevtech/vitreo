// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file net_recorder.hpp
/// @brief Network call recorder: what a guest asks of Winsock, name
///        resolution, HTTP, TLS and the adapter tables, and what it is told.
///
/// touch /tmp/vitreo-net-record before the guest starts; each process then
/// writes /tmp/vitreo-net-record.d/<pid>.txt. A marker file, because the
/// environment does not reach a guest that a store client starts.
///
/// The recorder is attached when the export tables are built, by wrapping the
/// handlers, so a run without the marker executes exactly the code it always
/// did (one relaxed load per overlapped socket completion and per finished
/// HTTP exchange is the whole cost).
///
/// PRIVACY: a record can hold only what NetRecord has a field for: the call,
/// socket number, protocol, port numbers, the CLASS of an address, byte
/// counts, results and durations. There is deliberately no field for an
/// address, a host name, a URL or data, and `detail` is written from numbers
/// and fixed words only.

#include "winapi/core/thunk_registry.hpp"

#include <vitreo/types.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>

#include <sys/socket.h>

namespace vitreo::winapi::networking {

/// How a call ended.
enum class NetOutcome : u8 { Ok, Fail, Pending, Timeout };

struct NetRecord {
    const char* call = "";     ///< the function, with an option or control code
    u32 socket = 0;            ///< guest SOCKET, 0 when the call has none
    const char* proto = "-";   ///< static text: tcp, udp, tcp6, udp6, ...
    int local_port = -1;
    int remote_port = -1;
    const char* address_class = "-";  ///< address_class()
    NetOutcome outcome = NetOutcome::Ok;
    u64 result = 0;
    u32 error = 0;
    i64 bytes = -1;            ///< payload bytes of a transfer
    double ms = 0;             ///< how long the call took
    /// Write a line for every occurrence (socket life-cycle calls). Otherwise
    /// the first occurrence and every error get a line and the rest are
    /// counted per second.
    bool every = false;
    std::string detail;        ///< numbers and fixed words only
};

class NetRecorder {
public:
    /// Records into the file @p path (created, mode 0600). At most
    /// @p max_bytes are written.
    explicit NetRecorder(const std::string& path, u64 max_bytes = 64ull * 1024 * 1024);
    ~NetRecorder();
    NetRecorder(const NetRecorder&) = delete;
    NetRecorder& operator=(const NetRecorder&) = delete;

    void add(const NetRecord& record);
    /// Write the running per-second counts now.
    void flush();

private:
    /// Everything that makes two occurrences "the same" for counting.
    using Key = std::tuple<std::string, u32, int, std::string, NetOutcome, u32>;
    struct Count {
        const char* proto = "-";
        u64 calls = 0;
        u64 bytes = 0;
        i64 largest = -1;
        double longest_ms = 0;
    };

    void write_line_locked(const std::string& line);
    void write_record_locked(const NetRecord& record);
    void flush_locked();
    void run();

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::map<Key, Count> m_counts;   // since the last flush
    std::map<Key, bool> m_seen;      // since the start
    u32 m_error_lines = 0;           // since the last flush
    int m_fd = -1;
    u64 m_left = 0;
    bool m_stop = false;
    std::thread m_thread;
};

/// The recorder of this process, or nullptr when recording is off.
inline constinit std::atomic<NetRecorder*> g_net_recorder{nullptr};
[[nodiscard]] inline NetRecorder* net_recorder() noexcept {
    return g_net_recorder.load(std::memory_order_acquire);
}

/// Start recording when the marker exists. Called by the factories of the
/// export tables; the first call decides for the process.
NetRecorder* start_net_recorder();

/// "loopback", "private", "linklocal", "multicast", "broadcast" (limited or a
/// local subnet's), "any" or "public"; "none" without an address and "other"
/// for a family that is not IP.
[[nodiscard]] const char* address_class(const sockaddr_storage& address);
/// The port of an IP address in host order, or -1.
[[nodiscard]] int address_port(const sockaddr_storage& address);

/// What the return value of a DLL's functions means.
enum class NetResult : u8 {
    Status,    ///< 0 is success, anything else is the error itself
    Bool,      ///< nonzero is success; otherwise GetLastError has the error
    Security,  ///< SECURITY_STATUS: a failure has the top bit set, SEC_I_* does not
    None,      ///< returns nothing, or nothing that can fail
};

/// When recording, wrap every handler of @p exports so that each call leaves
/// "<dll>!<name>", its result and its error. @p kind_of tells what the return
/// value of the export of that name means.
void record_calls(DllExports& exports, const char* dll, NetResult (*kind_of)(std::string_view name));

/// Record the end of something that no call returns: an HTTP exchange, an
/// asynchronous lookup. Does nothing when not recording.
void record_result(const char* what, u32 error, double ms, std::string detail = {});

/// Milliseconds since construction.
class NetStopwatch {
public:
    [[nodiscard]] double ms() const {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_start).count();
    }

private:
    std::chrono::steady_clock::time_point m_start = std::chrono::steady_clock::now();
};

}  // namespace vitreo::winapi::networking
