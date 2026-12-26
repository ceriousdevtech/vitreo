// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file http_wire.hpp
/// @brief HTTP/1.1 message syntax (RFC 9112) for the WinHTTP/WinINet
///        transport: request serialization, response-head parsing, body
///        framing and the chunked transfer coding.
///
/// The transport keeps what the server sent: the status line's version and
/// reason phrase and every field line in wire order, duplicates included.
/// WinHTTP and WinINet each rebuild their raw-header views from it with
/// their own rules (measured by tools/oracle_probe/http_request_probe.c):
/// both trim a value's surrounding whitespace and write "Name: value"; a
/// folded continuation line is joined by WinHTTP and dropped by WinINet;
/// WinHTTP lists the http.h HTTP_HEADER_ID headers first, in id order.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vitreo::winapi::http_wire {

/// One response field line. @p value has its leading and trailing spaces
/// and tabs removed. @p continuations are obsolete line folds (RFC 9112
/// 5.2) that followed the line, each exactly as received after the line
/// break (its leading whitespace kept).
struct Field {
    std::string name;
    std::string value;
    std::vector<std::string> continuations;
};

struct ResponseHead {
    std::string version;   ///< "HTTP/1.1" as on the status line
    int status = 0;
    std::string reason;    ///< reason phrase; empty when absent
    std::vector<Field> fields;

    /// Value of occurrence @p index of @p name (case-insensitive).
    const Field* find(std::string_view name, std::size_t index = 0) const;
};

enum class ParseResult { NeedMore, Done, Error };

/// Upper bound on a response head; a longer one is a protocol error.
inline constexpr std::size_t kMaxHeadBytes = 256 * 1024;

/// Parse one response head from the front of @p data. Lines end in CRLF or a
/// bare LF. On Done, @p consumed is the head's size including the empty line.
ParseResult parse_response_head(const std::uint8_t* data, std::size_t size,
                                ResponseHead& out, std::size_t& consumed);

/// How the response body is delimited (RFC 9112 section 6.3).
enum class BodyKind { None, Length, Chunked, UntilClose };

struct Framing {
    BodyKind kind = BodyKind::None;
    std::uint64_t length = 0;     ///< for BodyKind::Length
    bool keep_alive = false;      ///< connection reusable after the body
};

/// @p method is the request method; std::nullopt framing means the head is
/// malformed (conflicting or invalid Content-Length).
std::optional<Framing> response_framing(std::string_view method, const ResponseHead& head);

/// Serialize "METHOD target HTTP/1.1" and the header lines, verbatim and in
/// order, ending with the empty line.
std::string serialize_request_head(std::string_view method, std::string_view target,
                                   const std::vector<std::pair<std::string, std::string>>& headers);

/// Incremental decoder for the chunked transfer coding. Chunk extensions and
/// trailer fields are consumed and discarded (WinHTTP and WinINet expose
/// neither: http_request_probe "chunked" trailer -> HEADER_NOT_FOUND).
class ChunkedDecoder {
public:
    enum class Result { NeedMore, Done, Error };

    /// Decode from @p data; appends payload bytes to @p out and sets
    /// @p consumed to the input bytes used. Done once the last chunk and the
    /// trailer section have been read; bytes after that are not consumed.
    Result feed(const std::uint8_t* data, std::size_t size, std::size_t& consumed,
                std::vector<std::uint8_t>& out);

private:
    enum class State { Size, Extension, SizeLf, Data, DataCr, DataLf, Trailer, Done };
    State m_state = State::Size;
    std::uint64_t m_remaining = 0;
    bool m_have_digit = false;
    std::size_t m_trailer_line = 0;  ///< bytes in the current trailer line
    std::size_t m_trailer_total = 0;
};

/// Parsed absolute http/https URL.
struct Url {
    bool tls = false;
    std::string host;       ///< without brackets for an IPv6 literal
    std::uint16_t port = 0; ///< explicit or the scheme's default
    std::string target;     ///< origin-form: path and query, at least "/"
};
std::optional<Url> parse_url(std::string_view url);

/// Resolve @p location (a Location field value) against @p base (RFC 3986
/// section 5.2). Returns std::nullopt when the result is not http or https.
std::optional<std::string> resolve_location(std::string_view base, std::string_view location);

// -----------------------------------------------------------------------------
// The API views of a response head (tools/oracle_probe/http_request_probe.c,
// http_request_probe[.wininet][.x86].expected: raw-crlf, raw, fold).
// -----------------------------------------------------------------------------

enum class HeaderStyle { WinInet, WinHttp };

/// The value an API reports for @p field: WinHTTP appends each obsolete line
/// fold with its line break turned into two spaces ("X-Fold: one\r\n two" ->
/// "one   two"); WinINet keeps only the first line ("one").
std::string field_value(const Field& field, HeaderStyle style);

/// "HTTP/1.1 200 OK" (version, code and reason, single spaces; the space
/// before an absent reason stays: "HTTP/1.1 200 ").
std::string status_line(const ResponseHead& head);

/// Status line, then "Name: value" for each field. WinINet keeps wire order;
/// WinHTTP lists the fields with an http.h HTTP_HEADER_ID response id
/// first, in id order, then the others in wire order.
std::vector<std::string> raw_response_lines(const ResponseHead& head, HeaderStyle style);

/// HTTP_HEADER_ID (SDK http.h) of a request / response header name; -1 for
/// a name the enum does not list. Ids 0-19 are shared by both directions.
int request_header_id(std::string_view name);
int response_header_id(std::string_view name);

/// RAW_HEADERS_CRLF: each line + CRLF, then CRLF. RAW_HEADERS: each line +
/// NUL (the API adds its own terminator after that).
std::string join_raw(const std::vector<std::string>& lines, bool crlf);

} // namespace vitreo::winapi::http_wire
