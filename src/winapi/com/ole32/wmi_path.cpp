// SPDX-License-Identifier: LGPL-2.1-only
/// @file wmi_path.cpp
/// @brief WbemDefPath's object-path model (see wmi_path.hpp; every rule is a
///        Windows 11 recording in tests/oracle_data/wmi_path_probe.expected).

#include "winapi/com/ole32/wmi_path.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::wmi_path {

namespace {

// WBEMPATH_INFO_* (wmiutils.h tag_WBEM_PATH_STATUS_FLAG).
constexpr u64 kAnonLocalMachine = 0x1, kHasMachineName = 0x2, kIsClassRef = 0x4,
              kIsInstRef = 0x8, kHasSubscopes = 0x10, kIsCompound = 0x20,
              kHasV2RefPaths = 0x40, kHasImpliedKey = 0x80, kContainsSingleton = 0x100,
              kV1Compliant = 0x200, kV2Compliant = 0x400, kCimCompliant = 0x800,
              kIsSingleton = 0x1000, kServerNamespaceOnly = 0x4000, kPathHadServer = 0x20000;

// WBEM_PATH_CREATE_FLAG / WBEM_GET_TEXT_FLAGS / WBEM_GET_KEY_FLAGS.
constexpr u32 kAcceptRelative = 1, kAcceptAbsolute = 2, kAcceptAll = 4, kSingleIdentAsNs = 8;
constexpr i32 kGetRelativeOnly = 2, kGetServerToo = 4, kGetServerAndNamespaceOnly = 8,
              kGetNamespaceOnly = 0x10, kGetOriginal = 0x20;
constexpr i32 kKeyQuotedText = 2;

char16_t fold(char16_t c) noexcept {
    return c >= u'A' && c <= u'Z' ? static_cast<char16_t>(c + 32) : c;
}

bool equal_ci(std::u16string_view a, std::u16string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
        if (fold(a[i]) != fold(b[i])) return false;
    }
    return true;
}

std::u16string_view view_of(const char16_t* s) {
    return s == nullptr ? std::u16string_view{} : std::u16string_view{s};
}

bool is_ident_start(char16_t c) noexcept {
    return c == u'_' || (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z') || c >= 0x80;
}

bool is_ident_char(char16_t c) noexcept {
    return is_ident_start(c) || (c >= u'0' && c <= u'9') || c == u'-';
}

bool is_separator(char16_t c) noexcept { return c == u'\\' || c == u'/'; }

std::u16string ascii(const char* s) { return std::u16string(s, s + std::strlen(s)); }

u64 read_le(const std::vector<u8>& data, usize bytes) {
    u64 v = 0;
    for (usize i = 0; i < bytes && i < data.size(); ++i) v |= static_cast<u64>(data[i]) << (8 * i);
    return v;
}

std::vector<u8> le_bytes(u64 v, usize bytes) {
    std::vector<u8> out(bytes);
    for (usize i = 0; i < bytes; ++i) out[i] = static_cast<u8>(v >> (8 * i));
    return out;
}

std::vector<u8> string_bytes(std::u16string_view text) {
    std::vector<u8> out((text.size() + 1) * 2, 0);
    for (usize i = 0; i < text.size(); ++i) {
        out[i * 2] = static_cast<u8>(text[i]);
        out[i * 2 + 1] = static_cast<u8>(text[i] >> 8);
    }
    return out;
}

std::u16string bytes_string(const std::vector<u8>& data) {
    std::u16string out;
    for (usize i = 0; i + 1 < data.size(); i += 2) {
        const char16_t c = static_cast<char16_t>(data[i] | (data[i + 1] << 8));
        if (c == 0) break;
        out.push_back(c);
    }
    return out;
}

std::u16string escaped(std::u16string_view text) {
    std::u16string out;
    for (char16_t c : text) {
        if (c == u'\\' || c == u'"') out.push_back(u'\\');
        out.push_back(c);
    }
    return out;
}

bool is_string_type(u32 cimtype) noexcept {
    return cimtype == kCimString || cimtype == kCimDatetime || cimtype == kCimReference;
}

}  // namespace

bool key_type_supported(u32 cimtype) noexcept {
    switch (cimtype) {
    case kCimSint8: case kCimUint8: case kCimSint16: case kCimUint16: case kCimSint32:
    case kCimUint32: case kCimSint64: case kCimUint64: case kCimBoolean: case kCimChar16:
    case kCimString: case kCimDatetime: case kCimReference:
        return true;
    default:
        return false;
    }
}

usize key_value_size(u32 cimtype) noexcept {
    switch (cimtype) {
    case kCimSint8: case kCimUint8: return 1;
    case kCimSint16: case kCimUint16: case kCimChar16: return 2;
    case kCimSint32: case kCimUint32: case kCimBoolean: return 4;
    case kCimSint64: case kCimUint64: return 8;
    default: return 0;
    }
}

std::u16string key_value_text(const Key& key, bool quoted) {
    const u64 v = read_le(key.data, key_value_size(key.cimtype));
    switch (key.cimtype) {
    case kCimString: {
        const std::u16string text = escaped(bytes_string(key.data));
        return quoted ? u"\"" + text + u"\"" : text;
    }
    case kCimReference: return escaped(bytes_string(key.data));
    case kCimDatetime: return {};  // Windows renders a datetime key as nothing
    case kCimBoolean: return static_cast<u32>(v) != 0 ? u"true" : u"false";
    case kCimChar16: {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "'\\x%X'", static_cast<unsigned>(v & 0xFFFF));
        return ascii(buf);
    }
    case kCimSint8: return ascii(std::to_string(static_cast<i8>(v)).c_str());
    case kCimUint8: return ascii(std::to_string(static_cast<u8>(v)).c_str());
    case kCimSint16: return ascii(std::to_string(static_cast<i16>(v)).c_str());
    case kCimUint16: return ascii(std::to_string(static_cast<u16>(v)).c_str());
    case kCimSint32: return ascii(std::to_string(static_cast<i32>(v)).c_str());
    case kCimUint32: return ascii(std::to_string(static_cast<u32>(v)).c_str());
    case kCimSint64: return ascii(std::to_string(static_cast<i64>(v)).c_str());
    case kCimUint64: return ascii(std::to_string(v).c_str());
    default: return {};
    }
}

u32 scope_set_key(Scope& scope, const char16_t* name, u32 flags, u32 cimtype,
                  std::vector<u8> data) {
    if (flags != 0 || !key_type_supported(cimtype)) return kInvalidParameter;
    scope.singleton = false;
    const std::u16string_view n = view_of(name);
    if (n.empty()) {
        // An implied key is the only key.
        scope.keys.clear();
        scope.keys.push_back(Key{u"", cimtype, std::move(data)});
        return kOk;
    }
    std::erase_if(scope.keys, [](const Key& k) { return k.name.empty(); });
    for (Key& k : scope.keys) {
        if (equal_ci(k.name, n)) {  // replaced in place, the first spelling kept
            k.cimtype = cimtype;
            k.data = std::move(data);
            return kOk;
        }
    }
    scope.keys.push_back(Key{std::u16string(n), cimtype, std::move(data)});
    return kOk;
}

u32 scope_remove_key(Scope& scope, const char16_t* name, u32 flags) {
    if (flags != 0) return kInvalidParameter;
    const std::u16string_view n = view_of(name);
    for (auto it = scope.keys.begin(); it != scope.keys.end(); ++it) {
        if (equal_ci(it->name, n)) {
            scope.keys.erase(it);
            return kOk;
        }
    }
    return kInvalidParameter;
}

u32 scope_remove_all_keys(Scope& scope, u32 flags) {
    if (flags != 0) return kInvalidParameter;
    scope.keys.clear();
    return kOk;
}

void scope_make_singleton(Scope& scope, bool set) {
    if (set) scope.keys.clear();
    scope.singleton = set;
}

u64 scope_key_info(const Scope& scope) {
    u64 info = 0;
    if (scope.singleton) info |= kContainsSingleton;
    if (scope.keys.size() >= 2) info |= kIsCompound;
    for (const Key& k : scope.keys) {
        if (k.name.empty()) info |= kHasImpliedKey;
        if (k.cimtype == kCimReference) info |= kHasV2RefPaths;
    }
    return info;
}

u32 scope_keys_text(const Scope& scope, i32 flags, std::u16string& out) {
    if (flags < 0 || flags > kKeyQuotedText) return kInvalidParameter;
    const bool quoted = flags == kKeyQuotedText;
    out.clear();
    if (scope.singleton) {
        out = u"@";
        return kOk;
    }
    for (usize i = 0; i < scope.keys.size(); ++i) {
        const Key& k = scope.keys[i];
        if (i != 0) out.push_back(u',');
        if (!k.name.empty()) out += k.name + u"=";
        out += key_value_text(k, quoted);
    }
    return kOk;
}

std::u16string scope_text(const Scope& scope) {
    if (scope.singleton) return scope.class_name + u"=@";
    if (scope.keys.empty()) return scope.class_name;
    if (scope.keys.size() == 1 && scope.keys[0].name.empty())
        return scope.class_name + u"=" + key_value_text(scope.keys[0], true);
    std::u16string out = scope.class_name + u".";
    for (usize i = 0; i < scope.keys.size(); ++i) {
        if (i != 0) out.push_back(u',');
        out += scope.keys[i].name + u"=" + key_value_text(scope.keys[i], true);
    }
    return out;
}

// --- parser ----------------------------------------------------------------------

struct Parser {
    Path& path;
    std::u16string_view s;
    bool single_ident_as_namespace;
    usize i = 0;
    bool unterminated_server = false;

    [[nodiscard]] bool at_end() const { return i >= s.size(); }

    bool read_ident(std::u16string& out) {
        if (at_end() || !is_ident_start(s[i])) return false;
        const usize start = i;
        while (!at_end() && is_ident_char(s[i])) ++i;
        out.assign(s.substr(start, i - start));
        return true;
    }

    bool parse() {
        if (s.size() >= 2 && is_separator(s[0]) && s[1] == s[0]) {
            i = 2;
            const usize start = i;
            while (!at_end() && !is_separator(s[i])) ++i;
            path.server_ = std::u16string(s.substr(start, i - start));
            path.server_explicit_ = true;
            if (at_end()) {
                unterminated_server = true;
                return true;
            }
            ++i;
            if (at_end()) return true;
            return parse_namespaces(true);
        }
        return parse_namespaces(false);
    }

    bool parse_namespaces(bool after_server) {
        bool committed = false;
        for (;;) {
            const usize start = i;
            std::u16string id;
            if (!read_ident(id)) {
                // ":" alone is an empty path.
                if (!after_server && !committed && start == 0 && s == u":") {
                    i = s.size();
                    return true;
                }
                return false;
            }
            if (!at_end() && is_separator(s[i])) {
                path.namespaces_.push_back(std::move(id));
                committed = true;
                ++i;
                continue;
            }
            if (!at_end() && s[i] == u':') {
                path.namespaces_.push_back(std::move(id));
                ++i;
                return parse_scopes();
            }
            if (at_end() && (after_server || committed || single_ident_as_namespace)) {
                path.namespaces_.push_back(std::move(id));
                return true;
            }
            if (after_server || committed) return false;
            i = start;  // a class, not a namespace
            return parse_scopes();
        }
    }

    bool parse_scopes() {
        for (;;) {
            if (!parse_scope()) return false;
            if (at_end()) return true;
            if (s[i] != u':') return false;
            ++i;
        }
    }

    bool parse_scope() {
        std::u16string cls;
        if (!read_ident(cls)) return false;
        if (!at_end() && s[i] != u':' && s[i] != u'.' && s[i] != u'=') return false;
        auto scope = std::make_shared<Scope>();
        scope->class_name = std::move(cls);
        path.scopes_.push_back(scope);
        if (at_end() || s[i] == u':') return true;
        if (s[i] == u'=') {
            ++i;
            if (!at_end() && s[i] == u'@') {
                ++i;
                scope->singleton = true;
                return true;
            }
            Key key;
            if (!parse_value(key)) return false;
            scope->keys.push_back(std::move(key));
            return true;
        }
        ++i;  // '.'
        for (;;) {
            std::u16string name;
            if (!read_ident(name)) return false;
            if (at_end() || s[i] != u'=') return false;
            ++i;
            Key key;
            if (!parse_value(key)) return false;
            key.name = std::move(name);
            scope->keys.push_back(std::move(key));
            if (!at_end() && s[i] == u',') {
                ++i;
                continue;
            }
            return true;
        }
    }

    bool parse_value(Key& key) {
        if (at_end()) return false;
        const char16_t c = s[i];
        if (c == u'"') {
            ++i;
            std::u16string text;
            for (;;) {
                if (at_end()) return false;
                const char16_t ch = s[i];
                if (ch == u'"') {
                    ++i;
                    break;
                }
                if (ch == u'\\') {
                    if (i + 1 < s.size() && (s[i + 1] == u'\\' || s[i + 1] == u'"')) {
                        text.push_back(s[i + 1]);
                        i += 2;
                        continue;
                    }
                    return false;
                }
                text.push_back(ch);
                ++i;
            }
            key.cimtype = kCimString;
            key.data = string_bytes(text);
            return true;
        }
        if (c == u'\'') {
            const usize close = s.find(u'\'', i + 1);
            if (close == std::u16string_view::npos) return false;
            key.cimtype = kCimString;
            key.data = string_bytes(s.substr(i + 1, close - i - 1));
            i = close + 1;
            return true;
        }
        if (c == u'{') {
            const usize close = s.find(u'}', i);
            if (close == std::u16string_view::npos) return false;
            key.cimtype = kCimReference;
            key.data = string_bytes(s.substr(i, close - i + 1));
            i = close + 1;
            return true;
        }
        if (c == u'-' || (c >= u'0' && c <= u'9')) return parse_number(key);
        if ((c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z')) {
            const usize start = i;
            while (!at_end() && ((s[i] >= u'A' && s[i] <= u'Z') || (s[i] >= u'a' && s[i] <= u'z'))) ++i;
            const std::u16string_view word = s.substr(start, i - start);
            if (equal_ci(word, u"true") || equal_ci(word, u"false")) {
                key.cimtype = kCimBoolean;
                key.data = le_bytes(equal_ci(word, u"true") ? 1 : 0, 4);
                return true;
            }
            return false;
        }
        return false;
    }

    static int hex_digit(char16_t c) {
        if (c >= u'0' && c <= u'9') return c - u'0';
        if (c >= u'a' && c <= u'f') return c - u'a' + 10;
        if (c >= u'A' && c <= u'F') return c - u'A' + 10;
        return -1;
    }

    bool parse_number(Key& key) {
        const bool negative = s[i] == u'-';
        if (negative) ++i;
        if (at_end() || s[i] < u'0' || s[i] > u'9') return false;
        if (!negative && s[i] == u'0' && i + 1 < s.size() && (s[i + 1] == u'x' || s[i + 1] == u'X')) {
            i += 2;
            if (at_end() || hex_digit(s[i]) < 0) return false;
            u64 v = 0;
            while (!at_end() && hex_digit(s[i]) >= 0) v = v * 16 + static_cast<u64>(hex_digit(s[i++]));
            key.cimtype = kCimUint64;
            key.data = le_bytes(v, 8);
            return true;
        }
        u64 v = 0;  // wraps past 2^64, as Windows does
        while (!at_end() && s[i] >= u'0' && s[i] <= u'9') v = v * 10 + static_cast<u64>(s[i++] - u'0');
        if (!negative) {
            if (v <= 0x7FFFFFFFu) {
                key.cimtype = kCimSint32;
                key.data = le_bytes(v, 4);
            } else if (v <= 0xFFFFFFFFu) {
                key.cimtype = kCimUint32;
                key.data = le_bytes(v, 4);
            } else {
                key.cimtype = kCimUint64;
                key.data = le_bytes(v, 8);
            }
        } else if (v <= 0x80000000u) {
            key.cimtype = kCimSint32;
            key.data = le_bytes(static_cast<u64>(0) - v, 4);
        } else {
            key.cimtype = kCimSint64;
            key.data = le_bytes(static_cast<u64>(0) - v, 8);
        }
        return true;
    }
};

// --- Path ------------------------------------------------------------------------

u32 Path::set_text(u32 mode, const char16_t* text) {
    if (text == nullptr) return kInvalidParameter;
    if (text[0] == 0) {
        // An empty path is accepted by every mode with WBEMPATH_CREATE_ACCEPT_ALL,
        // whatever else is set, and by no other.
        if ((mode & kAcceptAll) == 0) return kInvalidParameter;
        server_.reset();
        server_explicit_ = false;
        namespaces_.clear();
        scopes_.clear();
        original_ = std::u16string();
        valid_ = true;
        return kOk;
    }
    const u32 accept = mode & ~kSingleIdentAsNs;
    if (accept != kAcceptRelative && accept != kAcceptAbsolute && accept != kAcceptAll)
        return kInvalidParameter;
    server_.reset();
    server_explicit_ = false;
    namespaces_.clear();
    scopes_.clear();
    original_ = std::u16string(text);
    Parser parser{*this, *original_, (mode & kSingleIdentAsNs) != 0};
    bool ok = parser.parse();
    if (ok && accept != kAcceptAll) {
        // The relative and absolute parsers want something, and a server
        // name ended by a separator.
        if (original_->empty() || parser.unterminated_server) ok = false;
        if (accept == kAcceptAbsolute && !server_explicit_ &&
            (!namespaces_.empty() || !scopes_.empty()))
            ok = false;
    }
    if (!ok) {
        valid_ = false;
        return kInvalidParameter;
    }
    if (!server_ && (!namespaces_.empty() || !scopes_.empty())) server_ = u".";
    valid_ = true;
    return kOk;
}

std::u16string Path::namespace_text() const {
    std::u16string out;
    for (usize k = 0; k < namespaces_.size(); ++k) {
        if (k != 0) out.push_back(u'\\');
        out += namespaces_[k];
    }
    return out;
}

std::u16string Path::relative_text() const {
    std::u16string out;
    for (usize k = 0; k < scopes_.size(); ++k) {
        if (k != 0) out.push_back(u':');
        out += scope_text(*scopes_[k]);
    }
    return out;
}

std::u16string Path::server_prefix() const {
    if (!server_ || (!server_explicit_ && namespaces_.empty())) return {};
    return u"\\\\" + *server_ + u"\\";
}

u32 Path::get_text(i32 flags, std::u16string& out) const {
    const std::u16string ns = namespace_text();
    const std::u16string rel = relative_text();
    const std::u16string full = ns.empty() ? rel : (scopes_.empty() ? ns : ns + u":" + rel);
    switch (flags) {
    case 0: out = full; return kOk;
    case kGetRelativeOnly: out = rel; return kOk;
    case kGetServerToo: out = server_prefix() + full; return kOk;
    case kGetServerAndNamespaceOnly: out = server_prefix() + ns; return kOk;
    case kGetNamespaceOnly: out = ns; return kOk;
    case kGetOriginal: out = original_ && !original_->empty() ? *original_ : full; return kOk;
    default: return kInvalidParameter;
    }
}

bool Path::is_local_server() const { return !server_ || *server_ == u"."; }

u32 Path::get_info(u32 requested, u64& out) const {
    u64 info = is_local_server() ? kAnonLocalMachine : kHasMachineName;
    if (server_explicit_) info |= kPathHadServer;
    if (scopes_.empty()) {
        info |= kServerNamespaceOnly;
    } else {
        info |= kHasSubscopes;
        const Scope& last = *scopes_.back();
        if (last.singleton) info |= kIsSingleton | kIsInstRef;
        else info |= last.keys.empty() ? kIsClassRef : kIsInstRef;
        info |= scope_key_info(last);
    }
    const bool empty = !server_ && namespaces_.empty() && scopes_.empty();
    if (valid_ && !empty) {
        info |= kV2Compliant | kCimCompliant;
        if (scopes_.empty()) info |= kV1Compliant;
    }
    out = info;
    return requested == 0 ? kOk : kInvalidParameter;
}

u32 Path::set_server(const char16_t* name) {
    if (name == nullptr) {
        server_.reset();
        server_explicit_ = false;
    } else {
        server_ = std::u16string(name);
        server_explicit_ = true;
    }
    touch();
    return kOk;
}

u32 Path::get_server(std::u16string& out) const {
    if (!server_) return kNotAvailable;
    out = *server_;
    return kOk;
}

u32 Path::set_namespace_at(u32 index, const char16_t* name) {
    if (name == nullptr || index > namespaces_.size()) return kInvalidParameter;
    // Windows stores the name with each '\' doubled.
    std::u16string stored;
    for (char16_t c : std::u16string_view(name)) {
        stored.push_back(c);
        if (c == u'\\') stored.push_back(c);
    }
    namespaces_.insert(namespaces_.begin() + index, std::move(stored));
    touch();
    return kOk;
}

u32 Path::get_namespace_at(u32 index, std::u16string& out) const {
    if (index >= namespaces_.size()) return kInvalidParameter;
    out = namespaces_[index];
    return kOk;
}

u32 Path::remove_namespace_at(u32 index) {
    if (index >= namespaces_.size()) return kInvalidParameter;
    namespaces_.erase(namespaces_.begin() + index);
    touch();
    return kOk;
}

void Path::remove_all_namespaces() {
    namespaces_.clear();
    touch();
}

u32 Path::set_scope(u32 index, const char16_t* class_name) {
    if (class_name == nullptr || index > scopes_.size()) return kInvalidParameter;
    auto scope = std::make_shared<Scope>();
    scope->class_name = class_name;
    scopes_.insert(scopes_.begin() + index, std::move(scope));
    touch();
    return kOk;
}

std::shared_ptr<Scope> Path::scope_at(u32 index) const {
    return index < scopes_.size() ? scopes_[index] : nullptr;
}

u32 Path::remove_scope(u32 index) {
    if (index >= scopes_.size()) return kInvalidParameter;
    scopes_.erase(scopes_.begin() + index);
    touch();
    return kOk;
}

void Path::remove_all_scopes() {
    // Windows' loop re-reads the shrinking count, so it removes the first
    // half (rounded up) of the scopes, not all of them.
    for (usize k = 0; k < scopes_.size(); ++k) scopes_.erase(scopes_.begin());
    touch();
}

u32 Path::set_class_name(const char16_t* name) {
    if (name == nullptr) return kInvalidParameter;
    if (scopes_.empty()) scopes_.push_back(std::make_shared<Scope>());
    scopes_.back()->class_name = name;
    touch();
    return kOk;
}

u32 Path::get_class_name(std::u16string& out) const {
    if (scopes_.empty()) return kInvalidClass;
    out = scopes_.back()->class_name;
    return kOk;
}

std::shared_ptr<Scope> Path::last_scope() const {
    return scopes_.empty() ? nullptr : scopes_.back();
}

u32 Path::create_class_part(i32 flags, const char16_t* name) {
    if (flags != 0 || name == nullptr) return kInvalidParameter;
    auto scope = std::make_shared<Scope>();
    scope->class_name = name;
    scopes_.push_back(std::move(scope));
    touch();
    return kOk;
}

u32 Path::delete_class_part(i32 flags) {
    if (flags != 0) return kInvalidParameter;
    if (!scopes_.empty()) scopes_.pop_back();
    touch();
    return kOk;
}

bool Path::server_matches(const char16_t* machine) const {
    if (is_local_server()) return true;
    return machine != nullptr && equal_ci(*server_, machine);
}

bool Path::is_relative(const char16_t* machine, const char16_t* ns) const {
    if (!server_matches(machine)) return false;
    if (namespaces_.empty()) return true;
    return ns != nullptr && equal_ci(namespace_text(), ns);
}

bool Path::is_relative_or_child(const char16_t* machine, const char16_t* ns, i32 flags) const {
    if (flags != 0 || !server_matches(machine)) return false;
    if (namespaces_.empty()) return true;
    if (ns == nullptr) return false;
    const std::u16string mine = namespace_text();
    const std::u16string_view parent(ns);
    if (equal_ci(mine, parent)) return true;
    return mine.size() > parent.size() && mine[parent.size()] == u'\\' &&
           equal_ci(std::u16string_view(mine).substr(0, parent.size()), parent);
}

bool Path::is_local(const char16_t* machine) const {
    if (is_local_server()) return true;
    return machine != nullptr && equal_ci(*server_, machine);
}

bool Path::is_same_class_name(const char16_t* name) const {
    if (name == nullptr || scopes_.empty()) return false;
    return equal_ci(scopes_.back()->class_name, name);
}

}  // namespace vitreo::winapi::wmi_path
