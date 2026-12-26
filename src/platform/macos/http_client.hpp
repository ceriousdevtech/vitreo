// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file http_client.hpp
/// @brief Buffered synchronous host HTTP requests.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitreo::platform::macos {

/// Result of an HTTP request
struct HttpResponse {
    int status_code = 0;                        ///< HTTP status code (200, 404, etc.)
    std::unordered_map<std::string, std::string> headers; ///< Response headers (lowercase keys)
    std::vector<uint8_t> body;                  ///< Response body
    bool success = false;                       ///< True if request completed
};

/// Perform a synchronous HTTP/HTTPS request using NSURLSession.
/// @param method  HTTP method ("GET", "POST", etc.)
/// @param url     Full URL (e.g. "https://example.com/path")
/// @param headers Request headers as key-value pairs
/// @param body    Request body (empty for GET)
/// @return HttpResponse with status, headers, and body
HttpResponse http_request(
    const std::string& method,
    const std::string& url,
    const std::unordered_map<std::string, std::string>& headers = {},
    const std::vector<uint8_t>& body = {});

} // namespace vitreo::platform::macos
