// SPDX-License-Identifier: LGPL-2.1-only

/// @file net_recorder.cpp
/// @brief The network call recorder's file, per-second counts and the
///        call/result wrapper shared by the networking DLLs.

#include "winapi/networking/net_recorder.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/networking/networking_switches.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <memory>
#include <utility>

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

namespace vitreo::winapi::networking {

namespace {

constexpr u32 kErrorLinesPerSecond = 100;
constexpr u32 kWouldBlock = 10035;  // WSAEWOULDBLOCK: a poll, not a failure
constexpr u32 kIoPending = 997;            // ERROR_IO_PENDING
constexpr u32 kDnsRequestPending = 9506;   // DNS_REQUEST_PENDING
constexpr usize kSeenLimit = 20000;

const char* outcome_name(NetOutcome outcome) {
    switch (outcome) {
    case NetOutcome::Ok: return "ok";
    case NetOutcome::Fail: return "FAIL";
    case NetOutcome::Pending: return "pending";
    case NetOutcome::Timeout: return "timeout";
    }
    return "?";
}

/// Local wall-clock time, so a line can be matched with what was on screen.
std::string time_text() {
    timeval now{};
    (void)::gettimeofday(&now, nullptr);
    tm local{};
    (void)::localtime_r(&now.tv_sec, &local);
    char text[32];
    std::snprintf(text, sizeof(text), "%02d:%02d:%02d.%03d", local.tm_hour, local.tm_min, local.tm_sec,
                  static_cast<int>(now.tv_usec / 1000));
    return text;
}

/// " err=10054"; the codes above the Winsock range read better in hex.
std::string error_text(u32 error) {
    char part[32];
    std::snprintf(part, sizeof(part), error > 0xFFFF ? " err=0x%08x" : " err=%u", error);
    return part;
}

/// " sock=0x10000 udp port=6672 private" -- the fields that are there.
std::string subject_text(u32 socket, const char* proto, int local_port, int remote_port,
                         const char* address_class_name) {
    std::string text;
    char part[48];
    if (socket != 0) {
        std::snprintf(part, sizeof(part), " sock=0x%x %s", socket, proto);
        text += part;
    }
    if (local_port >= 0) {
        std::snprintf(part, sizeof(part), " lport=%d", local_port);
        text += part;
    }
    if (remote_port >= 0) {
        std::snprintf(part, sizeof(part), " port=%d", remote_port);
        text += part;
    }
    if (address_class_name[0] != '-') {
        text += ' ';
        text += address_class_name;
    }
    return text;
}

}  // namespace

NetRecorder::NetRecorder(const std::string& path, u64 max_bytes) : m_left(max_bytes) {
    m_fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    {
        std::lock_guard lock(m_mutex);
        write_line_locked(time_text() +
                          " # one line per call, first use or error; '+' lines are counts for the second before");
    }
    m_thread = std::thread([this] { run(); });
}

NetRecorder::~NetRecorder() {
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    m_cv.notify_all();
    if (m_thread.joinable()) m_thread.join();
    flush();
    if (m_fd >= 0) (void)::close(m_fd);
}

void NetRecorder::write_line_locked(const std::string& line) {
    if (m_fd < 0 || m_left == 0) return;
    if (line.size() + 1 > m_left) {
        static constexpr char kFull[] = "# size limit reached, recording stopped\n";
        (void)!::write(m_fd, kFull, sizeof(kFull) - 1);
        m_left = 0;
        return;
    }
    std::string text = line;
    text += '\n';
    m_left -= text.size();
    (void)!::write(m_fd, text.data(), text.size());
}

void NetRecorder::write_record_locked(const NetRecord& r) {
    char part[96];
    std::string line = time_text() + ' ' + r.call +
                       subject_text(r.socket, r.proto, r.local_port, r.remote_port, r.address_class) + " -> " +
                       outcome_name(r.outcome);
    if (r.outcome == NetOutcome::Fail || r.error != 0) {
        line += error_text(r.error);
    }
    if (r.bytes >= 0) {
        std::snprintf(part, sizeof(part), " bytes=%lld", static_cast<long long>(r.bytes));
        line += part;
    } else if (r.result != 0) {
        std::snprintf(part, sizeof(part), " rc=0x%llx", static_cast<unsigned long long>(r.result));
        line += part;
    }
    std::snprintf(part, sizeof(part), " ms=%.1f", r.ms);
    line += part;
    if (!r.detail.empty()) line += " [" + r.detail + ']';
    write_line_locked(line);
}

void NetRecorder::add(const NetRecord& r) {
    std::lock_guard lock(m_mutex);
    if (r.every) {
        write_record_locked(r);
        return;
    }
    Key key{r.call, r.socket, r.remote_port, r.address_class, r.outcome, r.error};
    if (m_seen.size() >= kSeenLimit) m_seen.clear();
    const bool first = m_seen.try_emplace(key, true).second;
    const bool failed = r.outcome == NetOutcome::Fail && r.error != kWouldBlock;
    if (first || (failed && m_error_lines < kErrorLinesPerSecond)) {
        if (failed) ++m_error_lines;
        write_record_locked(r);
    }
    Count& count = m_counts[std::move(key)];
    count.proto = r.proto;
    ++count.calls;
    if (r.bytes > 0) count.bytes += static_cast<u64>(r.bytes);
    count.largest = std::max(count.largest, r.bytes);
    count.longest_ms = std::max(count.longest_ms, r.ms);
}

void NetRecorder::flush_locked() {
    m_error_lines = 0;
    if (m_counts.empty()) return;
    const std::string time = time_text();
    for (const auto& [key, count] : m_counts) {
        const auto& [call, socket, port, class_name, outcome, error] = key;
        char part[128];
        std::string line = time + " + " + call + subject_text(socket, count.proto, -1, port, class_name.c_str()) +
                           " -> " + outcome_name(outcome);
        if (error != 0) line += error_text(error);
        std::snprintf(part, sizeof(part), " n=%llu", static_cast<unsigned long long>(count.calls));
        line += part;
        if (count.largest >= 0) {
            std::snprintf(part, sizeof(part), " bytes=%llu largest=%lld",
                          static_cast<unsigned long long>(count.bytes), static_cast<long long>(count.largest));
            line += part;
        }
        std::snprintf(part, sizeof(part), " maxms=%.1f", count.longest_ms);
        line += part;
        write_line_locked(line);
    }
    m_counts.clear();
}

void NetRecorder::flush() {
    std::lock_guard lock(m_mutex);
    flush_locked();
}

void NetRecorder::run() {
    (void)::pthread_setname_np("vitreo-net-record");
    std::unique_lock lock(m_mutex);
    while (!m_stop) {
        (void)m_cv.wait_for(lock, std::chrono::seconds(1), [this] { return m_stop; });
        flush_locked();
    }
}

NetRecorder* start_net_recorder() {
    // Leaked: guest threads may still be inside a wrapped call at exit.
    static NetRecorder* const recorder = []() -> NetRecorder* {
        if (!switches::networking::net_record_marker.present()) return nullptr;
        (void)::mkdir("/tmp/vitreo-net-record.d", 0700);
        auto* started =
            new NetRecorder("/tmp/vitreo-net-record.d/" + std::to_string(::getpid()) + ".txt");
        g_net_recorder.store(started, std::memory_order_release);
        return started;
    }();
    return recorder != nullptr ? recorder : net_recorder();
}

// =============================================================================
// Address classes
// =============================================================================

namespace {

/// Whether @p ip (host order) is the directed broadcast address of a subnet
/// this machine is on.
bool is_subnet_broadcast(u32 ip) {
    ifaddrs* interfaces = nullptr;
    if (::getifaddrs(&interfaces) != 0) return false;
    bool match = false;
    for (const ifaddrs* it = interfaces; it != nullptr && !match; it = it->ifa_next) {
        if (it->ifa_addr == nullptr || it->ifa_addr->sa_family != AF_INET) continue;
        if ((it->ifa_flags & IFF_BROADCAST) == 0 || it->ifa_broadaddr == nullptr) continue;
        match = ntohl(reinterpret_cast<const sockaddr_in*>(it->ifa_broadaddr)->sin_addr.s_addr) == ip;
    }
    ::freeifaddrs(interfaces);
    return match;
}

const char* ipv4_class(u32 ip) {
    if (ip == 0) return "any";
    if (ip == 0xFFFFFFFFu) return "broadcast";
    if ((ip >> 24) == 127) return "loopback";
    if ((ip >> 28) == 0xE) return "multicast";
    if ((ip >> 16) == 0xA9FE) return "linklocal";
    const bool is_private = (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8 ||
                            (ip >> 22) == (0x64400000u >> 22);  // 100.64.0.0/10, carrier NAT
    if (!is_private) return "public";
    return is_subnet_broadcast(ip) ? "broadcast" : "private";
}

}  // namespace

const char* address_class(const sockaddr_storage& address) {
    if (address.ss_family == AF_UNSPEC) return "none";
    if (address.ss_family == AF_INET) {
        return ipv4_class(ntohl(reinterpret_cast<const sockaddr_in&>(address).sin_addr.s_addr));
    }
    if (address.ss_family != AF_INET6) return "other";
    const in6_addr& ip = reinterpret_cast<const sockaddr_in6&>(address).sin6_addr;
    if (IN6_IS_ADDR_V4MAPPED(&ip)) {
        return ipv4_class((u32{ip.s6_addr[12]} << 24) | (u32{ip.s6_addr[13]} << 16) |
                          (u32{ip.s6_addr[14]} << 8) | u32{ip.s6_addr[15]});
    }
    if (IN6_IS_ADDR_UNSPECIFIED(&ip)) return "any";
    if (IN6_IS_ADDR_LOOPBACK(&ip)) return "loopback";
    if (IN6_IS_ADDR_MULTICAST(&ip)) return "multicast";
    if (IN6_IS_ADDR_LINKLOCAL(&ip)) return "linklocal";
    if ((ip.s6_addr[0] & 0xFE) == 0xFC) return "private";
    return "public";
}

int address_port(const sockaddr_storage& address) {
    if (address.ss_family == AF_INET) return ntohs(reinterpret_cast<const sockaddr_in&>(address).sin_port);
    if (address.ss_family == AF_INET6) return ntohs(reinterpret_cast<const sockaddr_in6&>(address).sin6_port);
    return -1;
}

// =============================================================================
// Call and result of a whole DLL
// =============================================================================

namespace {

struct RecordedCall {
    NetRecorder* recorder;
    std::string name;
    NetResult kind;
};

void call_recorded(void* context, HostCall inner, Marshaler& m) {
    const auto& call = *static_cast<const RecordedCall*>(context);
    const NetStopwatch watch;
    inner(m);
    NetRecord record;
    record.call = call.name.c_str();
    record.ms = watch.ms();
    const u64 value = m.return_value();
    switch (call.kind) {
    case NetResult::Status:
        record.error = static_cast<u32>(value);
        if (record.error == kIoPending || record.error == kDnsRequestPending) {
            record.outcome = NetOutcome::Pending;
        } else if (record.error != 0) {
            record.outcome = NetOutcome::Fail;
        }
        break;
    case NetResult::Security:
        record.error = static_cast<u32>(value);
        if ((record.error & 0x80000000u) != 0) record.outcome = NetOutcome::Fail;
        break;
    case NetResult::Bool:
        // The result of a success may be a handle; it is not recorded.
        if (value != 0) break;
        record.outcome = NetOutcome::Fail;
        record.error = get_last_error();
        break;
    case NetResult::None:
        break;
    }
    call.recorder->add(record);
}

}  // namespace

void record_calls(DllExports& exports, const char* dll, NetResult (*kind_of)(std::string_view name)) {
    NetRecorder* const recorder = start_net_recorder();
    if (recorder == nullptr) return;
    for (ExportEntry& entry : exports.entries) {
        if (!entry.handler) continue;
        // Lives as long as the process: guest threads may be inside a call at exit.
        auto* context = new RecordedCall{recorder, std::string(dll) + '!' + entry.name, kind_of(entry.name)};
        entry.handler = wrap_handler(std::move(entry.handler), &call_recorded, context);
    }
}

void record_result(const char* what, u32 error, double ms, std::string detail) {
    NetRecorder* const recorder = net_recorder();
    if (recorder == nullptr) return;
    NetRecord record;
    record.call = what;
    record.every = true;
    record.error = error;
    if (error != 0) record.outcome = NetOutcome::Fail;
    record.ms = ms;
    record.detail = std::move(detail);
    recorder->add(record);
}

}  // namespace vitreo::winapi::networking
