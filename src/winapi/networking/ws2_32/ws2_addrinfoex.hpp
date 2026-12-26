// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ws2_addrinfoex.hpp
/// @brief GetAddrInfoEx requests that complete later

#include "winapi/networking/ws2_32/ws2_resolve.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <thread>

namespace vitreo::winapi::inline ws2_32 {

/// The pending requests, their timeouts and their cancellation. Whoever takes a
/// request out of the pending set completes it, so it completes once: the
/// worker when the answer or the timeout comes, or the thread that cancels it.
class AddrInfoLookups {
public:
    struct Request {
        WinAiRequest query;
        u32 refusal = 0;           // complete with this error, without a lookup
        GuestAddr result = 0;      // PADDRINFOEXW*
        GuestAddr overlapped = 0;
        GuestAddr routine = 0;     // or the event of the OVERLAPPED
        bool is_64bit = false;
        std::optional<std::chrono::steady_clock::time_point> deadline;
        std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    };
    /// Called without a lock held. @p here: on the thread that cancels.
    using Complete =
        std::function<void(const Request&, u32 error, const WinAiResult&, bool here)>;

    using Resolve = std::function<u32(const std::string& host_name, const WinAiRequest&,
                                      WinAiResult&)>;

    explicit AddrInfoLookups(Complete complete);
    ~AddrInfoLookups();
    AddrInfoLookups(const AddrInfoLookups&) = delete;
    AddrInfoLookups& operator=(const AddrInfoLookups&) = delete;

    /// Handle for GetAddrInfoExCancel, never 0. @p started is called with it
    /// before the request can complete.
    void start(Request request, const std::string& host_name,
               const std::function<void(u32 handle)>& started);
    /// Complete the request with WSA_E_CANCELLED on this thread; false when it
    /// is not pending.
    bool cancel(u32 handle);
    /// Look names up with @p resolve instead of resolve_windows (tests: a name
    /// that takes a while, without the network).
    void set_resolver(Resolve resolve);
    /// Drop the pending requests without completing them (process shutdown).
    void stop();

private:
    struct State;
    void run();

    std::shared_ptr<State> m_state;  // shared with lookups that outlive a request
    Complete m_complete;
    std::thread m_worker;
};

}  // namespace vitreo::winapi::ws2_32
