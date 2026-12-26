// SPDX-License-Identifier: LGPL-2.1-only
/// @file http_wire.cpp
/// @brief HTTP/1.1 message syntax (RFC 9112) and URL resolution (RFC 3986).

#include "http_wire.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace vitreo::winapi::http_wire {

namespace {

bool is_ows(char c) { return c == ' ' || c == '\t'; }

std::string_view trim(std::string_view s) {
    while (!s.empty() && is_ows(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_ows(s.back())) s.remove_suffix(1);
    return s;
}

// Comma-separated list elements of every field named @p name, trimmed and
// lowercased, empty elements dropped (RFC 9110 section 5.6.1).
std::vector<std::string> list_tokens(const ResponseHead& head, std::string_view name) {
    std::vector<std::string> out;
    for (const auto& f : head.fields) {
        if (!ascii_iequals(f.name, name)) continue;
        std::string_view v = f.value;
        while (!v.empty()) {
            const auto comma = v.find(',');
            const auto item = trim(v.substr(0, comma));
            if (!item.empty()) out.push_back(ascii_to_lower(item));
            if (comma == std::string_view::npos) break;
            v.remove_prefix(comma + 1);
        }
    }
    return out;
}

} // namespace

const Field* ResponseHead::find(std::string_view name, std::size_t index) const {
    for (const auto& f : fields)
        if (ascii_iequals(f.name, name) && index-- == 0) return &f;
    return nullptr;
}

ParseResult parse_response_head(const std::uint8_t* data, std::size_t size, ResponseHead& out,
                                std::size_t& consumed) {
    consumed = 0;
    const char* text = reinterpret_cast<const char*>(data);
    std::size_t pos = 0;
    // Empty lines before the status line are ignored (RFC 9112 section 2.2).
    while (pos < size && (text[pos] == '\r' || text[pos] == '\n')) ++pos;

    ResponseHead head;
    bool have_status = false;
    for (;;) {
        std::size_t eol = pos;
        while (eol < size && text[eol] != '\n') ++eol;
        if (eol >= size) return size > kMaxHeadBytes ? ParseResult::Error : ParseResult::NeedMore;
        if (eol + 1 > kMaxHeadBytes) return ParseResult::Error;
        std::string_view line(text + pos, eol - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        pos = eol + 1;

        if (!have_status) {
            // status-line = HTTP-version SP status-code SP [ reason-phrase ]
            if (line.size() < 12 || line.substr(0, 5) != "HTTP/") return ParseResult::Error;
            const auto sp = line.find(' ');
            if (sp == std::string_view::npos || sp + 4 > line.size()) return ParseResult::Error;
            head.version = std::string(line.substr(0, sp));
            int code = 0;
            for (std::size_t i = sp + 1; i < sp + 4; ++i) {
                if (line[i] < '0' || line[i] > '9') return ParseResult::Error;
                code = code * 10 + (line[i] - '0');
            }
            if (sp + 4 < line.size() && line[sp + 4] != ' ') return ParseResult::Error;
            head.status = code;
            head.reason = sp + 5 <= line.size() ? std::string(line.substr(sp + 5)) : std::string();
            while (!head.reason.empty() && is_ows(head.reason.back())) head.reason.pop_back();
            have_status = true;
            continue;
        }
        if (line.empty()) break;
        if (is_ows(line.front())) {
            // obs-fold: belongs to the previous field line.
            if (!head.fields.empty()) head.fields.back().continuations.emplace_back(line);
            continue;
        }
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) continue;  // not a field line
        Field f;
        f.name = std::string(trim(line.substr(0, colon)));
        f.value = std::string(trim(line.substr(colon + 1)));
        head.fields.push_back(std::move(f));
    }
    out = std::move(head);
    consumed = pos;
    return ParseResult::Done;
}

std::optional<Framing> response_framing(std::string_view method, const ResponseHead& head) {
    Framing f;
    const auto connection = list_tokens(head, "Connection");
    bool close = false, keep = false;
    for (const auto& t : connection) {
        if (t == "close") close = true;
        if (t == "keep-alive") keep = true;
    }
    const bool http10 = head.version == "HTTP/1.0" || head.version == "HTTP/0.9";
    f.keep_alive = !close && (!http10 || keep);

    if (ascii_iequals(method, "HEAD") || (head.status >= 100 && head.status < 200) ||
        head.status == 204 || head.status == 304) {
        f.kind = BodyKind::None;
        return f;
    }
    const auto coding = list_tokens(head, "Transfer-Encoding");
    if (!coding.empty()) {
        if (coding.back() == "chunked") {
            f.kind = BodyKind::Chunked;
        } else {
            f.kind = BodyKind::UntilClose;
            f.keep_alive = false;
        }
        return f;
    }
    bool have_length = false;
    std::uint64_t length = 0;
    for (const auto& field : head.fields) {
        if (!ascii_iequals(field.name, "Content-Length")) continue;
        std::string_view v = field.value;
        while (!v.empty()) {
            const auto comma = v.find(',');
            const auto item = trim(v.substr(0, comma));
            if (item.empty()) return std::nullopt;
            std::uint64_t n = 0;
            for (char c : item) {
                if (c < '0' || c > '9' || n > (UINT64_MAX - 9) / 10) return std::nullopt;
                n = n * 10 + static_cast<std::uint64_t>(c - '0');
            }
            if (have_length && n != length) return std::nullopt;
            have_length = true;
            length = n;
            if (comma == std::string_view::npos) break;
            v.remove_prefix(comma + 1);
        }
    }
    if (have_length) {
        f.kind = length == 0 ? BodyKind::None : BodyKind::Length;
        f.length = length;
        return f;
    }
    f.kind = BodyKind::UntilClose;
    f.keep_alive = false;
    return f;
}

std::string serialize_request_head(std::string_view method, std::string_view target,
                                   const std::vector<std::pair<std::string, std::string>>& headers) {
    std::string out;
    out.reserve(64 + headers.size() * 32);
    out.append(method).append(" ").append(target).append(" HTTP/1.1\r\n");
    for (const auto& [name, value] : headers) out.append(name).append(": ").append(value).append("\r\n");
    out.append("\r\n");
    return out;
}

ChunkedDecoder::Result ChunkedDecoder::feed(const std::uint8_t* data, std::size_t size,
                                            std::size_t& consumed, std::vector<std::uint8_t>& out) {
    constexpr std::size_t kMaxTrailer = 64 * 1024;
    std::size_t i = 0;
    auto end_size_line = [&] {
        if (!m_have_digit) return false;
        m_state = m_remaining == 0 ? State::Trailer : State::Data;
        m_trailer_line = 0;
        return true;
    };
    while (i < size && m_state != State::Done) {
        const char c = static_cast<char>(data[i]);
        switch (m_state) {
        case State::Size: {
            int digit = -1;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            if (digit >= 0) {
                if (m_remaining > (UINT64_MAX >> 4)) { consumed = i; return Result::Error; }
                m_remaining = (m_remaining << 4) | static_cast<std::uint64_t>(digit);
                m_have_digit = true;
            } else if (c == ';' || is_ows(c)) {
                m_state = State::Extension;
            } else if (c == '\r') {
                m_state = State::SizeLf;
            } else if (c == '\n') {
                if (!end_size_line()) { consumed = i; return Result::Error; }
            } else {
                consumed = i;
                return Result::Error;
            }
            ++i;
            break;
        }
        case State::Extension:
            if (c == '\n' && !end_size_line()) { consumed = i; return Result::Error; }
            ++i;
            break;
        case State::SizeLf:
            if (c != '\n' || !end_size_line()) { consumed = i; return Result::Error; }
            ++i;
            break;
        case State::Data: {
            const std::size_t n = static_cast<std::size_t>(
                std::min<std::uint64_t>(m_remaining, static_cast<std::uint64_t>(size - i)));
            out.insert(out.end(), data + i, data + i + n);
            i += n;
            m_remaining -= n;
            if (m_remaining == 0) m_state = State::DataCr;
            break;
        }
        case State::DataCr:
            if (c == '\r') m_state = State::DataLf;
            else if (c == '\n') { m_state = State::Size; m_have_digit = false; }
            else { consumed = i; return Result::Error; }
            ++i;
            break;
        case State::DataLf:
            if (c != '\n') { consumed = i; return Result::Error; }
            m_state = State::Size;
            m_have_digit = false;
            ++i;
            break;
        case State::Trailer:
            if (++m_trailer_total > kMaxTrailer) { consumed = i; return Result::Error; }
            if (c == '\n') {
                if (m_trailer_line == 0) m_state = State::Done;
                m_trailer_line = 0;
            } else if (c != '\r') {
                ++m_trailer_line;
            }
            ++i;
            break;
        case State::Done:
            break;
        }
    }
    consumed = i;
    return m_state == State::Done ? Result::Done : Result::NeedMore;
}

namespace {

struct UrlParts {
    std::string scheme;     // lowercase
    std::string authority;  // as written, userinfo removed
    std::string path;
    std::string query;      // with '?', or empty
};

std::optional<UrlParts> split_absolute(std::string_view url) {
    const auto colon = url.find("://");
    if (colon == std::string_view::npos || colon == 0) return std::nullopt;
    for (char c : url.substr(0, colon))
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '+' && c != '-' && c != '.')
            return std::nullopt;
    UrlParts p;
    p.scheme = ascii_to_lower(url.substr(0, colon));
    std::string_view rest = url.substr(colon + 3);
    if (const auto hash = rest.find('#'); hash != std::string_view::npos) rest = rest.substr(0, hash);
    const auto end = rest.find_first_of("/?");
    std::string_view authority = rest.substr(0, end);
    if (const auto at = authority.rfind('@'); at != std::string_view::npos)
        authority.remove_prefix(at + 1);
    p.authority = std::string(authority);
    rest = end == std::string_view::npos ? std::string_view() : rest.substr(end);
    const auto q = rest.find('?');
    p.path = std::string(rest.substr(0, q));
    if (q != std::string_view::npos) p.query = std::string(rest.substr(q));
    return p;
}

// RFC 3986 section 5.2.4.
std::string remove_dot_segments(std::string_view in) {
    std::string out;
    while (!in.empty()) {
        if (in.substr(0, 3) == "../") in.remove_prefix(3);
        else if (in.substr(0, 2) == "./") in.remove_prefix(2);
        else if (in.substr(0, 3) == "/./") in.remove_prefix(2);
        else if (in == "/.") in = "/";
        else if (in.substr(0, 4) == "/../" || in == "/..") {
            in = in.size() == 3 ? std::string_view("/") : in.substr(3);
            const auto slash = out.rfind('/');
            out.erase(slash == std::string::npos ? 0 : slash);
        } else if (in == "." || in == "..") {
            in = {};
        } else {
            const auto next = in.find('/', in.front() == '/' ? 1 : 0);
            out.append(in.substr(0, next));
            in = next == std::string_view::npos ? std::string_view() : in.substr(next);
        }
    }
    return out;
}

} // namespace

std::optional<Url> parse_url(std::string_view url) {
    const auto parts = split_absolute(url);
    if (!parts || (parts->scheme != "http" && parts->scheme != "https")) return std::nullopt;
    Url u;
    u.tls = parts->scheme == "https";
    std::string_view authority = parts->authority;
    std::string_view port_text;
    if (!authority.empty() && authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos) return std::nullopt;
        u.host = std::string(authority.substr(1, close - 1));
        const auto rest = authority.substr(close + 1);
        if (!rest.empty()) {
            if (rest.front() != ':') return std::nullopt;
            port_text = rest.substr(1);
        }
    } else {
        const auto colon = authority.rfind(':');
        u.host = std::string(authority.substr(0, colon));
        if (colon != std::string_view::npos) port_text = authority.substr(colon + 1);
    }
    if (u.host.empty()) return std::nullopt;
    u.port = u.tls ? 443 : 80;
    if (!port_text.empty()) {
        unsigned v = 0;
        for (char c : port_text) {
            if (c < '0' || c > '9') return std::nullopt;
            v = v * 10 + static_cast<unsigned>(c - '0');
            if (v > 65535) return std::nullopt;
        }
        if (v == 0) return std::nullopt;
        u.port = static_cast<std::uint16_t>(v);
    }
    u.target = (parts->path.empty() ? std::string("/") : parts->path) + parts->query;
    return u;
}

std::optional<std::string> resolve_location(std::string_view base, std::string_view location) {
    location = trim(location);
    if (const auto hash = location.find('#'); hash != std::string_view::npos)
        location = location.substr(0, hash);
    const auto b = split_absolute(base);
    if (!b) return std::nullopt;
    // A reference that starts with "scheme:" is absolute (RFC 3986 section
    // 4.3); only http and https with an authority can be followed.
    const auto scheme_end = location.find(':');
    if (scheme_end != std::string_view::npos && scheme_end > 0 &&
        std::isalpha(static_cast<unsigned char>(location.front())) &&
        location.substr(0, scheme_end).find_first_of("/?#") == std::string_view::npos &&
        location.substr(0, scheme_end).find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-.") == std::string_view::npos &&
        !split_absolute(location))
        return std::nullopt;
    std::string result;
    if (const auto r = split_absolute(location)) {
        result = r->scheme + "://" + r->authority + remove_dot_segments(r->path) + r->query;
    } else if (location.substr(0, 2) == "//") {
        result = b->scheme + ":" + std::string(location);
        const auto again = split_absolute(result);
        if (!again) return std::nullopt;
        result = again->scheme + "://" + again->authority + remove_dot_segments(again->path) + again->query;
    } else {
        std::string_view ref_path = location.substr(0, location.find('?'));
        std::string ref_query = location.find('?') == std::string_view::npos
                                    ? std::string() : std::string(location.substr(location.find('?')));
        std::string path;
        std::string query;
        if (ref_path.empty()) {
            path = b->path;
            query = location.empty() ? b->query : ref_query;
        } else if (ref_path.front() == '/') {
            path = remove_dot_segments(ref_path);
            query = ref_query;
        } else {
            std::string merged = b->path.empty() ? std::string("/") : b->path.substr(0, b->path.rfind('/') + 1);
            merged.append(ref_path);
            path = remove_dot_segments(merged);
            query = ref_query;
        }
        result = b->scheme + "://" + b->authority + path + query;
    }
    if (!parse_url(result)) return std::nullopt;
    return result;
}

std::string field_value(const Field& field, HeaderStyle style) {
    if (style == HeaderStyle::WinInet || field.continuations.empty()) return field.value;
    std::string out = field.value;
    for (const auto& line : field.continuations) out.append("  ").append(line);
    while (!out.empty() && is_ows(out.back())) out.pop_back();
    return out;
}

std::string status_line(const ResponseHead& head) {
    char code[8];
    std::snprintf(code, sizeof(code), "%03d", head.status);
    return head.version + " " + code + " " + head.reason;
}

namespace {

// HTTP_HEADER_ID, Windows SDK 10.0.26100.0 um/http.h: HttpHeaderCacheControl
// = 0 ... HttpHeaderLastModified = 19 (general and entity headers), then
// HttpHeaderAccept = 20 ... HttpHeaderUserAgent = 40 (request) and
// HttpHeaderAcceptRanges = 20 ... HttpHeaderWwwAuthenticate = 29 (response).
// Each entry is the field name the enumerator stands for.
constexpr std::string_view kCommonIds[] = {
    "Cache-Control", "Connection", "Date", "Keep-Alive", "Pragma", "Trailer", "Transfer-Encoding",
    "Upgrade", "Via", "Warning", "Allow", "Content-Length", "Content-Type", "Content-Encoding",
    "Content-Language", "Content-Location", "Content-MD5", "Content-Range", "Expires", "Last-Modified",
};
constexpr std::string_view kRequestIds[] = {
    "Accept", "Accept-Charset", "Accept-Encoding", "Accept-Language", "Authorization", "Cookie",
    "Expect", "From", "Host", "If-Match", "If-Modified-Since", "If-None-Match", "If-Range",
    "If-Unmodified-Since", "Max-Forwards", "Proxy-Authorization", "Referer", "Range", "TE",
    "Translate", "User-Agent",
};
constexpr std::string_view kResponseIds[] = {
    "Accept-Ranges", "Age", "ETag", "Location", "Proxy-Authenticate", "Retry-After", "Server",
    "Set-Cookie", "Vary", "WWW-Authenticate",
};

template <std::size_t N>
int lookup(std::string_view name, const std::string_view (&table)[N], int base) {
    for (std::size_t i = 0; i < N; ++i)
        if (ascii_iequals(name, table[i])) return base + static_cast<int>(i);
    return -1;
}

} // namespace

int request_header_id(std::string_view name) {
    const int common = lookup(name, kCommonIds, 0);
    return common >= 0 ? common : lookup(name, kRequestIds, 20);
}

int response_header_id(std::string_view name) {
    const int common = lookup(name, kCommonIds, 0);
    return common >= 0 ? common : lookup(name, kResponseIds, 20);
}

std::vector<std::string> raw_response_lines(const ResponseHead& head, HeaderStyle style) {
    std::vector<std::string> lines;
    lines.reserve(head.fields.size() + 1);
    lines.push_back(status_line(head));
    std::vector<const Field*> order;
    order.reserve(head.fields.size());
    for (const auto& f : head.fields) order.push_back(&f);
    if (style == HeaderStyle::WinHttp) {
        std::stable_sort(order.begin(), order.end(), [](const Field* a, const Field* b) {
            const int ia = response_header_id(a->name), ib = response_header_id(b->name);
            if (ia < 0 || ib < 0) return ia >= 0 && ib < 0;
            return ia < ib;
        });
    }
    for (const Field* f : order) lines.push_back(f->name + ": " + field_value(*f, style));
    return lines;
}

std::string join_raw(const std::vector<std::string>& lines, bool crlf) {
    std::string out;
    for (const auto& line : lines) {
        out.append(line);
        if (crlf) out.append("\r\n");
        else out.push_back('\0');
    }
    if (crlf) out.append("\r\n");
    return out;
}

} // namespace vitreo::winapi::http_wire
