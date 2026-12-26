/// @file uri_parse.cpp
/// @brief CreateUri parsing and canonicalization (see uri_parse.hpp).
///
/// Rules (measured, tests/oracle_data/urlmon_download_probe{32,64}.expected):
///   - The input is trimmed of leading and trailing spaces and controls;
///     RAW_URI is the trimmed text. The scheme is lower-cased.
///   - Without a scheme the input is E_INVALIDARG unless
///     Uri_CREATE_ALLOW_RELATIVE (a relative reference), a DOS or UNC path
///     with Uri_CREATE_ALLOW_IMPLICIT_FILE_SCHEME (a file: URI) or
///     Uri_CREATE_ALLOW_IMPLICIT_WILDCARD_SCHEME (scheme "*").
///   - Hierarchical URIs (a known hierarchical scheme, or "//" after an
///     unknown one unless Uri_CREATE_NO_CRACK_UNKNOWN_SCHEMES) have an
///     authority: user info before the last '@', a host, an optional port
///     (digits, at most 65535, else E_INVALIDARG).
///   - Percent-escaped unreserved characters are decoded in the host and
///     path; characters a URI may not contain (space, '"', '<', '>', '^',
///     '`', '{', '|', '}') are percent-encoded unless
///     Uri_CREATE_NO_ENCODE_FORBIDDEN_CHARACTERS; non-ASCII stays raw unless
///     Uri_CREATE_CANONICALIZE_ABSOLUTE (UTF-8, upper-case hex).
///   - Canonicalization (off with Uri_CREATE_NO_CANONICALIZE): the host of a
///     known scheme lower-cased, its default port and an empty port dropped,
///     '\' in the path turned into '/', dot segments removed, an empty path
///     after an authority becoming "/".
///   - Opaque URIs (mailto:, about:, javascript:, news:, urn:, unknown
///     schemes without "//") keep the text after the scheme as path, query
///     and fragment, unencoded.
///   - file: drive paths keep the drive ('|' becomes ':') and report no
///     host or port; with Uri_CREATE_FILE_USE_DOS_PATH the path is the DOS
///     path (decoded, backslashes) and the absolute URI "file://" + it.
///   - HOST_TYPE: 0 unknown (no host, res:, opaque), 1 DNS, 2 IPv4,
///     3 IPv6 (HOST without brackets, lower-cased), 4 IDN (non-ASCII; the
///     display URI carries its punycode form).
///   - DOMAIN: the registrable part of a DNS / IDN host with two or more
///     labels (three when the top level has two letters and the second
///     level at most three, as "example.co.uk").

#include "uri_parse.hpp"

#include <algorithm>
#include <cctype>

namespace vitreo::winapi::uri {

namespace {

constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;

// URL_SCHEME (shlwapi.h).
constexpr u32 kSchemeUnknown = 0, kSchemeFtp = 1, kSchemeHttp = 2, kSchemeFile = 9, kSchemeHttps = 11,
              kSchemeRes = 18, kSchemeWildcard = 23;

struct SchemeInfo {
    std::u16string_view name;
    u32 number;
    bool hierarchical;
};
constexpr SchemeInfo kSchemes[] = {
    {u"ftp", 1, true}, {u"http", 2, true}, {u"gopher", 3, true}, {u"mailto", 4, false},
    {u"news", 5, false}, {u"nntp", 6, true}, {u"telnet", 7, true}, {u"wais", 8, true},
    {u"file", 9, true}, {u"mk", 10, false}, {u"https", 11, true}, {u"shell", 12, false},
    {u"snews", 13, false}, {u"local", 14, false}, {u"javascript", 15, false},
    {u"vbscript", 16, false}, {u"about", 17, false}, {u"res", 18, true},
    {u"ms-shell-rooted", 19, false}, {u"ms-shell-idlist", 20, false}, {u"hcp", 21, false},
    {u"ms-shell-device", 22, false}, {u"search-ms", 24, false}, {u"search", 25, false},
    {u"knownfolder", 26, false},
};

const SchemeInfo* find_scheme(const U16& name) {
    for (const auto& s : kSchemes) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

bool is_alpha(char16_t c) { return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z'); }
bool is_digit(char16_t c) { return c >= u'0' && c <= u'9'; }
bool is_hex(char16_t c) { return is_digit(c) || (c >= u'a' && c <= u'f') || (c >= u'A' && c <= u'F'); }
u32 hex_value(char16_t c) { return is_digit(c) ? c - u'0' : (c | 0x20) - u'a' + 10; }
bool is_unreserved(char16_t c) { return is_alpha(c) || is_digit(c) || c == u'-' || c == u'.' || c == u'_' || c == u'~'; }
bool is_forbidden(char16_t c) {
    return c == u' ' || c == u'"' || c == u'<' || c == u'>' || c == u'^' || c == u'`' ||
           c == u'{' || c == u'|' || c == u'}' || (c < 0x20 && c != 0);
}
char16_t lower(char16_t c) { return (c >= u'A' && c <= u'Z') ? static_cast<char16_t>(c + 32) : c; }
U16 lowered(U16 s) { for (auto& c : s) c = lower(c); return s; }

void append_escape(U16& out, u32 byte) {
    static constexpr char16_t hex[] = u"0123456789ABCDEF";
    out.push_back(u'%');
    out.push_back(hex[(byte >> 4) & 15]);
    out.push_back(hex[byte & 15]);
}

/// UTF-8 bytes of one UTF-16 code point at @p i (advancing it).
void append_utf8_escaped(U16& out, const U16& s, usize& i) {
    u32 cp = s[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00u);
        ++i;
    }
    if (cp < 0x800) { append_escape(out, 0xC0 | (cp >> 6)); append_escape(out, 0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { append_escape(out, 0xE0 | (cp >> 12)); append_escape(out, 0x80 | ((cp >> 6) & 0x3F)); append_escape(out, 0x80 | (cp & 0x3F)); }
    else { append_escape(out, 0xF0 | (cp >> 18)); append_escape(out, 0x80 | ((cp >> 12) & 0x3F)); append_escape(out, 0x80 | ((cp >> 6) & 0x3F)); append_escape(out, 0x80 | (cp & 0x3F)); }
}

/// Decode %XX of unreserved characters and encode forbidden ones.
U16 normalize_component(const U16& in, u32 flags, bool decode_unreserved) {
    U16 out;
    for (usize i = 0; i < in.size(); ++i) {
        const char16_t c = in[i];
        if (c == u'%' && i + 2 < in.size() && is_hex(in[i + 1]) && is_hex(in[i + 2])) {
            const char16_t decoded = static_cast<char16_t>(hex_value(in[i + 1]) * 16 + hex_value(in[i + 2]));
            if (decode_unreserved && is_unreserved(decoded)) {
                out.push_back(decoded);
            } else {
                out.append(in, i, 3);
            }
            i += 2;
            continue;
        }
        if (is_forbidden(c) && !(flags & kNoEncodeForbiddenCharacters)) {
            append_escape(out, c);
            continue;
        }
        out.push_back(c);
    }
    return out;
}

/// Uri_CREATE_CANONICALIZE_ABSOLUTE's ABSOLUTE_URI: non-ASCII as UTF-8
/// escapes (the other properties keep the characters).
U16 escape_non_ascii(const U16& in) {
    U16 out;
    for (usize i = 0; i < in.size(); ++i) {
        if (in[i] >= 0x80) append_utf8_escaped(out, in, i);
        else out.push_back(in[i]);
    }
    return out;
}

U16 remove_dot_segments(const U16& path) {
    // RFC 3986 5.2.4.
    U16 input = path;
    U16 output;
    while (!input.empty()) {
        if (input.rfind(u"../", 0) == 0) input.erase(0, 3);
        else if (input.rfind(u"./", 0) == 0) input.erase(0, 2);
        else if (input.rfind(u"/./", 0) == 0) input.erase(0, 2);
        else if (input == u"/.") input = u"/";
        else if (input.rfind(u"/../", 0) == 0 || input == u"/..") {
            input = input == u"/.." ? U16(u"/") : input.substr(3);
            const usize slash = output.rfind(u'/');
            output.erase(slash == U16::npos ? 0 : slash);
        } else if (input == u"." || input == u"..") {
            input.clear();
        } else {
            const usize start = input[0] == u'/' ? 1 : 0;
            const usize next = input.find(u'/', start);
            output += input.substr(0, next);
            input.erase(0, next == U16::npos ? input.size() : next);
        }
    }
    return output;
}

bool is_ipv4(const U16& host) {
    int parts = 0;
    usize i = 0;
    while (i < host.size()) {
        usize j = i;
        u32 value = 0;
        while (j < host.size() && is_digit(host[j])) { value = value * 10 + (host[j] - u'0'); if (value > 255) return false; ++j; }
        if (j == i || j - i > 3) return false;
        ++parts;
        if (j == host.size()) break;
        if (host[j] != u'.') return false;
        i = j + 1;
        if (i == host.size()) return false;
    }
    return parts == 4;
}

/// RFC 3492 punycode of one label (lower-case input).
std::string punycode(const U16& label) {
    std::vector<u32> cps;
    for (usize i = 0; i < label.size(); ++i) {
        u32 cp = label[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < label.size()) { cp = 0x10000 + ((cp - 0xD800) << 10) + (label[i + 1] - 0xDC00u); ++i; }
        cps.push_back(cp);
    }
    std::string out;
    for (u32 cp : cps) if (cp < 0x80) out.push_back(static_cast<char>(cp));
    const usize basic = out.size();
    usize handled = basic;
    if (basic > 0) out.push_back('-');
    u32 n = 128, delta = 0, bias = 72;
    const auto adapt = [](u32 d, u32 numpoints, bool first) {
        d = first ? d / 700 : d / 2;
        d += d / numpoints;
        u32 k = 0;
        while (d > 455) { d /= 35; k += 36; }
        return k + (36 * d) / (d + 38);
    };
    const auto digit = [](u32 d) { return static_cast<char>(d < 26 ? 'a' + d : '0' + (d - 26)); };
    while (handled < cps.size()) {
        u32 m = 0xFFFFFFFFu;
        for (u32 cp : cps) if (cp >= n && cp < m) m = cp;
        delta += (m - n) * static_cast<u32>(handled + 1);
        n = m;
        for (u32 cp : cps) {
            if (cp < n) ++delta;
            if (cp == n) {
                u32 q = delta;
                for (u32 k = 36;; k += 36) {
                    const u32 t = k <= bias ? 1 : (k >= bias + 26 ? 26 : k - bias);
                    if (q < t) break;
                    out.push_back(digit(t + (q - t) % (36 - t)));
                    q = (q - t) / (36 - t);
                }
                out.push_back(digit(q));
                bias = adapt(delta, static_cast<u32>(handled + 1), handled == basic);
                delta = 0;
                ++handled;
            }
        }
        ++delta;
        ++n;
    }
    return out;
}

U16 idn_display(const U16& host) {
    U16 out;
    usize start = 0;
    while (start <= host.size()) {
        usize dot = host.find(u'.', start);
        if (dot == U16::npos) dot = host.size();
        const U16 label = host.substr(start, dot - start);
        const bool ascii = std::all_of(label.begin(), label.end(), [](char16_t c) { return c < 0x80; });
        if (ascii) {
            out += label;
        } else {
            const std::string p = "xn--" + punycode(label);
            out.append(p.begin(), p.end());
        }
        if (dot == host.size()) break;
        out.push_back(u'.');
        start = dot + 1;
    }
    return out;
}

std::optional<U16> domain_of(const U16& host) {
    std::vector<U16> labels;
    usize start = 0;
    while (start <= host.size()) {
        usize dot = host.find(u'.', start);
        if (dot == U16::npos) dot = host.size();
        labels.push_back(host.substr(start, dot - start));
        if (dot == host.size()) break;
        start = dot + 1;
    }
    if (labels.size() < 2) return std::nullopt;
    usize take = 2;
    if (labels.size() >= 3 && labels.back().size() == 2 && labels[labels.size() - 2].size() <= 3) take = 3;
    U16 out;
    for (usize i = labels.size() - take; i < labels.size(); ++i) {
        if (!out.empty()) out.push_back(u'.');
        out += labels[i];
    }
    return out;
}

std::optional<U16> extension_of(const U16& path) {
    const usize slash = path.find_last_of(u"/\\");
    const usize dot = path.rfind(u'.');
    if (dot == U16::npos || (slash != U16::npos && dot < slash) || dot + 1 >= path.size()) return std::nullopt;
    return path.substr(dot);
}

u32 default_port(u32 scheme) {
    switch (scheme) {
    case kSchemeHttp: return 80;
    case kSchemeHttps: return 443;
    case kSchemeFtp: return 21;
    default: return 0;
    }
}

}  // namespace

u32 validate_flags(u32 flags) {
    const auto both = [&](u32 a, u32 b) { return (flags & a) && (flags & b); };
    if (flags & 0x80000000u) return E_OUTOFMEMORY_;
    if (flags & ~0x3FFFFu) return E_INVALIDARG_;
    if (both(kCanonicalize, kNoCanonicalize) || both(kDecodeExtraInfo, kNoDecodeExtraInfo) ||
        both(kCrackUnknownSchemes, kNoCrackUnknownSchemes) || both(kPreProcessHtmlUri, kNoPreProcessHtmlUri) ||
        both(kIeSettings, kNoIeSettings)) {
        return E_INVALIDARG_;
    }
    return 0;
}

std::optional<Uri> parse(const U16& input, u32 flags) {
    usize b = 0, e = input.size();
    while (b < e && input[b] <= u' ') ++b;
    while (e > b && input[e - 1] <= u' ') --e;
    const U16 raw = input.substr(b, e - b);
    const bool canon = !(flags & kNoCanonicalize);
    Uri u;
    u.create_flags = flags;
    u.strings[kRawUri] = raw;

    // The scheme.
    usize colon = 0;
    bool has_scheme = false;
    if (!raw.empty() && is_alpha(raw[0])) {
        usize i = 1;
        while (i < raw.size() && (is_alpha(raw[i]) || is_digit(raw[i]) || raw[i] == u'+' || raw[i] == u'-' || raw[i] == u'.')) ++i;
        if (i < raw.size() && raw[i] == u':' && i >= 2) { has_scheme = true; colon = i; }
    }
    const bool dos_drive = raw.size() >= 3 && is_alpha(raw[0]) && raw[1] == u':' && (raw[2] == u'\\' || raw[2] == u'/');
    const bool unc = raw.size() >= 3 && raw[0] == u'\\' && raw[1] == u'\\';
    U16 scheme_name;
    U16 rest;
    bool implicit_file = false;
    bool wildcard = false;
    bool relative = false;
    if (has_scheme) {
        scheme_name = lowered(raw.substr(0, colon));
        rest = raw.substr(colon + 1);
    } else if ((dos_drive || unc) && (flags & kAllowImplicitFileScheme)) {
        implicit_file = true;
        scheme_name = u"file";
    } else if (dos_drive || unc || raw.empty()) {
        // A DOS or UNC path is never a relative reference; the empty string
        // is one only under Uri_CREATE_ALLOW_RELATIVE.
        if (!(flags & kAllowRelative) || dos_drive || unc || (flags & kAllowImplicitWildcardScheme)) return std::nullopt;
        relative = true;
    } else if (flags & kAllowImplicitWildcardScheme) {
        wildcard = true;
        scheme_name = u"*";
        rest = raw;
    } else if (flags & kAllowRelative) {
        relative = true;
        rest = raw;
    } else {
        return std::nullopt;
    }
    const SchemeInfo* known = has_scheme || implicit_file ? find_scheme(scheme_name) : nullptr;
    u.scheme = wildcard ? kSchemeWildcard : known ? known->number : kSchemeUnknown;
    if (!relative) u.strings[kSchemeName] = scheme_name;

    U16 authority_text;
    bool has_authority = false;
    U16 path, query, fragment;
    bool has_query = false, has_fragment = false;
    const auto split_tail = [&](const U16& s, bool allow_query) {
        // path [? query] [# fragment]
        usize hash = s.find(u'#');
        U16 head = s.substr(0, hash);
        if (hash != U16::npos) { has_fragment = true; fragment = s.substr(hash); }
        usize q = allow_query ? head.find(u'?') : U16::npos;
        if (q != U16::npos) { has_query = true; query = head.substr(q); head.resize(q); }
        path = head;
    };

    const bool file = u.scheme == kSchemeFile;
    if (implicit_file) {
        if (unc) {
            const usize end = raw.find_first_of(u"\\/", 2);
            authority_text = raw.substr(2, end == U16::npos ? U16::npos : end - 2);
            has_authority = true;
            path = end == U16::npos ? U16{} : raw.substr(end);
        } else {
            path = u"/" + raw;
        }
        for (auto& c : path) if (c == u'\\') c = u'/';
    } else if (wildcard) {
        if (!rest.empty() && rest[0] == u'/') {
            has_authority = true;
            split_tail(rest, true);
        } else {
            const usize end = rest.find_first_of(u"/?#");
            authority_text = rest.substr(0, end);
            has_authority = true;
            split_tail(end == U16::npos ? U16{} : rest.substr(end), true);
        }
    } else {
        const bool slashes = rest.size() >= 2 && rest[0] == u'/' && rest[1] == u'/';
        const bool hierarchical_known = known != nullptr && known->hierarchical;
        const bool crack = slashes && (hierarchical_known || relative || !(flags & kNoCrackUnknownSchemes));
        if (crack) {
            const usize start = 2;
            const usize end = rest.find_first_of(hierarchical_known ? u"/\\?#" : u"/?#", start);
            authority_text = rest.substr(start, end == U16::npos ? U16::npos : end - start);
            has_authority = true;
            split_tail(end == U16::npos ? U16{} : rest.substr(end), true);
        } else if (!has_scheme || hierarchical_known) {
            split_tail(rest, true);
        } else {
            // Opaque, or an unknown scheme left uncracked: everything up to
            // the fragment is path, a leading "//" guarded by "/.".
            if (slashes) {
                usize hash = rest.find(u'#');
                path = u"/." + rest.substr(0, hash);
                if (hash != U16::npos) { has_fragment = true; fragment = rest.substr(hash); }
            } else {
                split_tail(rest, true);
            }
        }
    }

    // Authority: user info, host, port.
    U16 user, password, host, port_text;
    bool has_userinfo = false, has_password_sep = false, has_port_sep = false, bracketed = false;
    if (has_authority) {
        U16 hostport = authority_text;
        if (const usize at = authority_text.rfind(u'@'); at != U16::npos) {
            has_userinfo = true;
            const U16 info = authority_text.substr(0, at);
            hostport = authority_text.substr(at + 1);
            if (const usize c = info.find(u':'); c != U16::npos) {
                has_password_sep = true;
                user = info.substr(0, c);
                password = info.substr(c + 1);
            } else {
                user = info;
            }
        }
        if (!hostport.empty() && hostport[0] == u'[') {
            const usize close = hostport.find(u']');
            if (close == U16::npos) return std::nullopt;
            bracketed = true;
            host = hostport.substr(1, close - 1);
            if (close + 1 < hostport.size()) {
                if (hostport[close + 1] != u':') return std::nullopt;
                has_port_sep = true;
                port_text = hostport.substr(close + 2);
            }
        } else if (const usize c = hostport.rfind(u':'); c != U16::npos && !file) {
            has_port_sep = true;
            host = hostport.substr(0, c);
            port_text = hostport.substr(c + 1);
        } else {
            host = hostport;
        }
    }
    std::optional<u32> port;
    if (has_port_sep && !port_text.empty()) {
        u32 value = 0;
        for (char16_t c : port_text) {
            if (!is_digit(c)) return std::nullopt;
            value = value * 10 + (c - u'0');
            if (value > 65535) return std::nullopt;
        }
        port = value;
    }

    // Host.
    if (has_authority) {
        host = normalize_component(host, flags, true);
        const bool known_host = known != nullptr && (u.scheme == kSchemeHttp || u.scheme == kSchemeHttps ||
                                                     u.scheme == kSchemeFtp || file);
        if ((canon && known_host) || bracketed) host = lowered(host);
        if (bracketed) u.host_type = 3;
        else if (host.empty() || u.scheme == kSchemeRes) u.host_type = 0;
        else if (is_ipv4(host)) u.host_type = 2;
        else if (std::any_of(host.begin(), host.end(), [](char16_t c) { return c >= 0x80; })) u.host_type = 4;
        else u.host_type = 1;
    }
    const u32 dport = default_port(u.scheme);
    const bool show_port = has_port_sep && (!canon || (port && *port != dport));
    if (port) u.port = *port;
    else if (dport != 0) u.port = dport;

    // Path, query, fragment.
    const bool opaque = !has_authority && has_scheme && !(known && known->hierarchical) && !implicit_file;
    if (!opaque) {
        if (canon && (known != nullptr) && known->hierarchical) {
            for (auto& c : path) if (c == u'\\') c = u'/';
        }
        if (file && path.size() >= 3 && path[0] == u'/' && is_alpha(path[1]) && path[2] == u'|') path[2] = u':';
        path = normalize_component(path, flags, true);
        query = normalize_component(query, flags, false);
        fragment = normalize_component(fragment, flags, false);
        if (file && path.size() >= 3 && path[0] == u'/' && is_alpha(path[1]) && path[2] == u'|') path[2] = u':';
        if (canon && !relative) path = remove_dot_segments(path);
        if (canon && has_authority && path.empty() && !wildcard) path = u"/";
    }
    // file: with FILE_USE_DOS_PATH.
    const bool dos_form = file && (flags & kFileUseDosPath);
    U16 shown_path = path;
    if (dos_form) {
        U16 decoded;
        for (usize i = 0; i < path.size(); ++i) {
            if (path[i] == u'%' && i + 2 < path.size() && is_hex(path[i + 1]) && is_hex(path[i + 2])) {
                decoded.push_back(static_cast<char16_t>(hex_value(path[i + 1]) * 16 + hex_value(path[i + 2])));
                i += 2;
            } else {
                decoded.push_back(path[i] == u'/' ? u'\\' : path[i]);
            }
        }
        if (host.empty() && decoded.size() >= 3 && decoded[0] == u'\\' && is_alpha(decoded[1]) && decoded[2] == u':') decoded.erase(0, 1);
        shown_path = decoded;
    }

    // Properties.
    const auto host_repr = [&](const U16& h) { return bracketed ? u"[" + h + u"]" : h; };
    U16 userinfo;
    if (has_userinfo) userinfo = has_password_sep ? user + u":" + password : user;
    U16 authority;
    const bool file_without_host = file && host.empty();
    if (has_authority && !file_without_host) {
        if (has_userinfo) authority = userinfo + u"@";
        authority += host_repr(host);
        if (show_port) authority += u":" + port_text;
        u.strings[kAuthority] = authority;
        u.strings[kHost] = host;
    }
    if (has_userinfo) {
        u.strings[kUserInfo] = userinfo;
        if (!user.empty()) u.strings[kUserName] = user;
        if (!password.empty()) u.strings[kPassword] = password;
    }
    if (!shown_path.empty() || relative) u.strings[kPath] = shown_path;
    if (has_query) u.strings[kQuery] = query;
    if (has_fragment) u.strings[kFragment] = fragment;
    if (!shown_path.empty() || has_query || relative) u.strings[kPathAndQuery] = shown_path + (has_query ? query : U16{});
    if ((u.host_type == 1 || u.host_type == 4) && !host.empty()) {
        if (auto d = domain_of(host)) u.strings[kDomain] = *d;
    }
    if (auto ext = extension_of(shown_path)) u.strings[kExtension] = *ext;

    const auto build = [&](bool display) {
        U16 out;
        if (!relative) out = scheme_name + u":";
        if (dos_form) {
            out += u"//";
            if (!host.empty()) out += u"\\\\" + host;
            out += shown_path;
        } else {
            if (wildcard) {
                out += host;
            } else if (has_authority || file) {
                out += u"//";
                if (has_userinfo && !display) out += userinfo + u"@";
                U16 h = host_repr(host);
                if (display && u.host_type == 4) h = idn_display(host);
                out += h;
                if (show_port) out += u":" + port_text;
            }
            out += path;
        }
        if (has_query) out += query;
        if (has_fragment) out += fragment;
        return out;
    };
    u.strings[kAbsoluteUri] = (flags & kCanonicalizeAbsolute) ? escape_non_ascii(build(false)) : build(false);
    u.strings[kDisplayUri] = build(true);
    return u;
}

u32 property_mask(const Uri& uri) {
    u32 mask = 0;
    for (u32 p = 0; p <= kStringLast; ++p) if (uri.strings[p]) mask |= 1u << p;
    mask |= 1u << kHostType;
    if (uri.port) mask |= 1u << kPort;
    mask |= 1u << kScheme;
    return mask;
}

bool equal(const Uri& a, const Uri& b) {
    return a.strings[kAbsoluteUri] == b.strings[kAbsoluteUri];
}

}  // namespace vitreo::winapi::uri
