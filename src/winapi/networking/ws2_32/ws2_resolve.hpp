// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ws2_resolve.hpp
/// @brief The resolver behind getaddrinfo, GetAddrInfoW and GetAddrInfoEx

#include <vitreo/common.hpp>

#include <string>
#include <vector>

#include <sys/socket.h>

namespace vitreo::winapi::inline ws2_32 {

/// One getaddrinfo result before it is laid out in guest memory.
struct WinAi {
    sockaddr_storage ss{};  // host layout, port filled in
    u32 flags = 0;          // ai_flags Windows reports for this entry
};

struct WinAiRequest {
    bool node_given = false;
    std::string node;
    bool serv_given = false;
    std::string serv;
    u32 flags = 0;
    int family = 0;    // Windows AF_* (0, 2, 23)
    int socktype = 0;
    int protocol = 0;
};

struct WinAiResult {
    std::vector<WinAi> entries;
    std::string canon;      // ai_canonname of the first entry, when requested
    bool has_canon = false;
    int socktype = 0;       // ai_socktype of every entry
};

/// Windows getaddrinfo, measured end to end by ws2_resolve_probe gai_*,
/// ws2_corex_probe gx_* and ws2_addrinfoex_probe canon_*: one entry per address
/// (never one per socket type), ai_socktype / ai_protocol as the hints give
/// them, AI_NUMERICHOST reported in ai_flags of a numeric node's entries, IPv6
/// before IPv4 for AF_UNSPEC. Returns 0 or the WSA error.
///
/// @p host_name is what gethostname reports; it names the local addresses.
/// With @p needs_lookup the call answers what it can without looking a name up,
/// and says so instead of looking one up.
[[nodiscard]] u32 resolve_windows(const std::string& host_name, const WinAiRequest& rq,
                                  WinAiResult& out, bool* needs_lookup = nullptr);

}  // namespace vitreo::winapi::ws2_32
