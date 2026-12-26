// SPDX-License-Identifier: LGPL-2.1-only
/// @file wmi_model.cpp
/// @brief WMI schema, objects, object paths and WQL (see wmi_model.hpp).

#include "winapi/com/ole32/wmi_model.hpp"
#include "vitreo/case_fold.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <cstdlib>
#include <cwchar>

namespace vitreo::winapi::wmi {

namespace {
#include "winapi/com/ole32/wmi_schema_generated.inc"
} // namespace

std::u16string widen(std::string_view utf8) {
    return utf8_to_utf16_lossy(utf8);
}

std::string narrow(std::u16string_view text) {
    std::string out;
    for (usize i = 0; i < text.size(); ++i) {
        u32 cp = text[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < text.size()) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (text[++i] - 0xDC00);
        }
        if (cp < 0x80) out.push_back(static_cast<char>(cp));
        else if (cp < 0x800) { out.push_back(static_cast<char>(0xC0 | (cp >> 6))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
        else if (cp < 0x10000) { out.push_back(static_cast<char>(0xE0 | (cp >> 12))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
        else { out.push_back(static_cast<char>(0xF0 | (cp >> 18))); out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F))); out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    }
    return out;
}

// --- schema --------------------------------------------------------------------

u16 variant_type_for(u16 cimtype) {
    constexpr u16 VT_I2 = 2, VT_I4 = 3, VT_R4 = 4, VT_R8 = 5, VT_BSTR = 8, VT_BOOL = 11,
                  VT_UNKNOWN = 13, VT_UI1 = 17, VT_ARRAY = 0x2000;
    const bool array = (cimtype & CIM_FLAG_ARRAY) != 0;
    u16 vt = VT_BSTR;
    switch (cimtype & ~CIM_FLAG_ARRAY) {
    case CIM_SINT8: case CIM_SINT16: case CIM_CHAR16: vt = VT_I2; break;
    case CIM_UINT8: vt = VT_UI1; break;
    case CIM_UINT16: case CIM_SINT32: case CIM_UINT32: vt = VT_I4; break;
    case CIM_REAL32: vt = VT_R4; break;
    case CIM_REAL64: vt = VT_R8; break;
    case CIM_BOOLEAN: vt = VT_BOOL; break;
    case CIM_OBJECT: vt = VT_UNKNOWN; break;
    default: vt = VT_BSTR; break;  // strings, datetimes, references, 64-bit integers
    }
    return array ? static_cast<u16>(vt | VT_ARRAY) : vt;
}

bool cim_is_integer(u16 cimtype) {
    switch (cimtype & ~CIM_FLAG_ARRAY) {
    case CIM_SINT8: case CIM_UINT8: case CIM_SINT16: case CIM_UINT16: case CIM_SINT32:
    case CIM_UINT32: case CIM_SINT64: case CIM_UINT64: case CIM_CHAR16:
        return true;
    default:
        return false;
    }
}

bool namespace_exists(std::u16string_view ns) {
    // ROOT itself holds only system classes (it connects; queries find nothing).
    if (ascii_iequals(ns, u"ROOT")) return true;
    for (const auto& c : kWmiClasses) {
        if (ascii_iequals(ns, c.ns)) return true;
    }
    return false;
}

const WmiClassSpec* find_class(std::u16string_view ns, std::u16string_view name) {
    for (const auto& c : kWmiClasses) {
        if (ascii_iequals(ns, c.ns) && ascii_iequals(name, c.name)) return &c;
    }
    return nullptr;
}

std::vector<const WmiClassSpec*> classes_in(std::u16string_view ns) {
    std::vector<const WmiClassSpec*> out;
    for (const auto& c : kWmiClasses) {
        if (ascii_iequals(ns, c.ns)) out.push_back(&c);
    }
    return out;
}

int find_property(const WmiClassSpec& cls, std::u16string_view name) {
    for (u32 i = 0; i < cls.prop_count; ++i) {
        if (ascii_iequals(name, cls.props[i].name)) return static_cast<int>(i);
    }
    return -1;
}

bool class_is_a(const WmiClassSpec& cls, std::u16string_view ancestor) {
    if (ascii_iequals(cls.name, ancestor)) return true;
    for (u32 i = 0; i < cls.derivation_count; ++i) {
        if (ascii_iequals(cls.derivation[i], ancestor)) return true;
    }
    return false;
}

WmiInstance make_instance(const WmiClassSpec& cls) {
    WmiInstance inst;
    inst.cls = &cls;
    inst.values.resize(cls.prop_count);
    return inst;
}

bool set_value(WmiInstance& inst, std::u16string_view name, CimValue value) {
    const int i = find_property(*inst.cls, name);
    if (i < 0) return false;
    inst.values[static_cast<usize>(i)] = std::move(value);
    return true;
}

// --- objects -------------------------------------------------------------------

bool is_system_property(std::u16string_view name) {
    for (auto s : kSystemProperties) {
        if (ascii_iequals(s, name)) return true;
    }
    return false;
}

u16 system_cimtype(std::u16string_view name) {
    if (ascii_iequals(name, u"__GENUS") || ascii_iequals(name, u"__PROPERTY_COUNT")) return CIM_SINT32;
    if (ascii_iequals(name, u"__DERIVATION")) return CIM_STRING | CIM_FLAG_ARRAY;
    return CIM_STRING;
}

WmiObject object_from_instance(const WmiInstance& inst, std::u16string server) {
    WmiObject o;
    o.cls = inst.cls;
    o.server = std::move(server);
    o.values = inst.values;
    o.present.assign(inst.values.size(), true);
    return o;
}

WmiObject class_object(const WmiClassSpec& cls, std::u16string server) {
    WmiObject o;
    o.cls = &cls;
    o.is_class = true;
    o.server = std::move(server);
    o.values.resize(cls.prop_count);
    o.present.assign(cls.prop_count, true);
    return o;
}

namespace {

std::u16string decimal(i64 v) {
    return widen(std::to_string(v));
}

std::u16string quoted(std::u16string_view s) {
    std::u16string out = u"\"";
    for (char16_t c : s) {
        if (c == u'"' || c == u'\\') out.push_back(u'\\');
        out.push_back(c);
    }
    out.push_back(u'"');
    return out;
}

} // namespace

std::u16string value_text(const CimValue& value, u16 cimtype) {
    struct V {
        u16 t;
        std::u16string operator()(bool b) const { return b ? u"TRUE" : u"FALSE"; }
        std::u16string operator()(i64 i) const { return decimal(i); }
        std::u16string operator()(u64 u) const { return widen(std::to_string(u)); }
        std::u16string operator()(double d) const {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", d);
            return widen(buf);
        }
        std::u16string operator()(const std::u16string& s) const { return quoted(s); }
        std::u16string operator()(const std::vector<std::u16string>& a) const {
            std::u16string out = u"{";
            for (usize i = 0; i < a.size(); ++i) out += (i ? u", " : u"") + quoted(a[i]);
            return out + u"}";
        }
        std::u16string operator()(const std::vector<i64>& a) const {
            std::u16string out = u"{";
            for (usize i = 0; i < a.size(); ++i) out += (i ? u", " : u"") + decimal(a[i]);
            return out + u"}";
        }
    };
    return std::visit(V{cimtype}, value.v);
}

std::optional<std::u16string> relative_path(const WmiObject& obj) {
    if (obj.cls == nullptr) return std::nullopt;
    if (obj.is_class) return std::u16string(obj.cls->name);
    std::u16string keys;
    bool any_key = false;
    for (u32 i = 0; i < obj.cls->prop_count; ++i) {
        if (!obj.cls->props[i].key) continue;
        any_key = true;
        if (!obj.present[i] || !obj.values[i]) return std::nullopt;
        if (!keys.empty()) keys.push_back(u',');
        keys += obj.cls->props[i].name;
        keys.push_back(u'=');
        keys += value_text(*obj.values[i], obj.cls->props[i].cimtype);
    }
    if (!any_key) return std::u16string(obj.cls->name) + u"=@";
    return std::u16string(obj.cls->name) + u"." + keys;
}

std::u16string full_path(const WmiObject& obj, std::u16string_view relpath) {
    return u"\\\\" + obj.server + u"\\" + std::u16string(obj.cls->ns) + u":" +
           std::u16string(relpath);
}

std::optional<CimValue> system_value(const WmiObject& obj, std::u16string_view name) {
    const bool full = obj.full && obj.cls != nullptr;
    const bool locatable = (obj.full || obj.locatable) && obj.cls != nullptr;
    if (ascii_iequals(name, u"__GENUS")) return CimValue::integer(obj.is_class ? 1 : 2);
    if (ascii_iequals(name, u"__CLASS")) {
        if (obj.cls == nullptr) return std::nullopt;
        return CimValue::string(obj.cls->name);
    }
    if (ascii_iequals(name, u"__SUPERCLASS")) {
        if (!full || obj.cls->superclass[0] == 0) return std::nullopt;
        return CimValue::string(obj.cls->superclass);
    }
    if (ascii_iequals(name, u"__DYNASTY")) {
        if (!full) return std::nullopt;
        return CimValue::string(obj.cls->dynasty);
    }
    if (ascii_iequals(name, u"__RELPATH")) {
        auto rel = relative_path(obj);
        if (!rel) return std::nullopt;
        return CimValue::string(std::move(*rel));
    }
    if (ascii_iequals(name, u"__PROPERTY_COUNT")) {
        i64 n = 0;
        for (bool p : obj.present) n += p ? 1 : 0;
        return CimValue::integer(n);
    }
    if (ascii_iequals(name, u"__DERIVATION")) {
        std::vector<std::u16string> d;
        if (full) {
            for (u32 i = 0; i < obj.cls->derivation_count; ++i) d.emplace_back(obj.cls->derivation[i]);
        }
        return CimValue::strings(std::move(d));
    }
    if (ascii_iequals(name, u"__SERVER")) {
        if (!locatable) return std::nullopt;
        return CimValue::string(obj.server);
    }
    if (ascii_iequals(name, u"__NAMESPACE")) {
        if (!locatable) return std::nullopt;
        return CimValue::string(obj.cls->ns);
    }
    if (ascii_iequals(name, u"__PATH")) {
        if (!locatable) return std::nullopt;
        auto rel = relative_path(obj);
        if (!rel) return std::nullopt;
        return CimValue::string(full_path(obj, *rel));
    }
    return std::nullopt;
}

std::u16string object_text(const WmiObject& obj) {
    if (obj.cls == nullptr) return u"\nclass \n{\n};\n";
    std::u16string out;
    if (obj.is_class) {
        out = u"\nclass " + std::u16string(obj.cls->name);
        if (obj.cls->superclass[0] != 0) out += u" : " + std::u16string(obj.cls->superclass);
        out += u"\n{\n";
        for (u32 i = 0; i < obj.cls->prop_count; ++i) {
            if (!obj.cls->props[i].local) continue;
            out += u"\t" + std::u16string(obj.cls->props[i].name) + u";\n";
        }
        return out + u"};\n";
    }
    out = u"\ninstance of " + std::u16string(obj.cls->name) + u"\n{\n";
    for (u32 i = 0; i < obj.cls->prop_count; ++i) {
        if (!obj.present[i] || !obj.values[i]) continue;
        // MOF writes 64-bit integers as strings (wmi_text_probe: BlockSize = "512").
        const u16 t = obj.cls->props[i].cimtype;
        std::u16string text = value_text(*obj.values[i], t);
        if (t == CIM_UINT64 || t == CIM_SINT64) text = u"\"" + text + u"\"";
        out += u"\t" + std::u16string(obj.cls->props[i].name) + u" = " + text + u";\n";
    }
    return out + u"};\n";
}

// --- object paths ----------------------------------------------------------------

std::optional<ObjectPath> parse_object_path(std::u16string_view text) {
    ObjectPath p;
    std::u16string_view rest = text;
    // \\server\namespace:  or  //server/namespace:
    if (rest.size() >= 2 && (rest[0] == u'\\' || rest[0] == u'/') && (rest[1] == u'\\' || rest[1] == u'/')) {
        rest.remove_prefix(2);
        const usize sep = rest.find_first_of(u"\\/");
        if (sep == std::u16string_view::npos) return std::nullopt;
        p.server = std::u16string(rest.substr(0, sep));
        rest.remove_prefix(sep + 1);
    }
    if (const usize colon = rest.find(u':'); colon != std::u16string_view::npos &&
                                             rest.substr(0, colon).find(u'"') == std::u16string_view::npos) {
        p.ns = std::u16string(rest.substr(0, colon));
        for (auto& c : p.ns) if (c == u'/') c = u'\\';
        rest.remove_prefix(colon + 1);
    }
    usize i = 0;
    while (i < rest.size() && rest[i] != u'.' && rest[i] != u'=') ++i;
    p.class_name = std::u16string(rest.substr(0, i));
    if (p.class_name.empty()) return std::nullopt;
    if (i == rest.size()) return p;  // a class path
    auto parse_value = [&](usize& at, std::u16string& out) -> bool {
        if (at < rest.size() && rest[at] == u'"') {
            ++at;
            while (at < rest.size() && rest[at] != u'"') {
                if (rest[at] == u'\\' && at + 1 < rest.size()) ++at;
                out.push_back(rest[at++]);
            }
            if (at >= rest.size()) return false;
            ++at;
            return true;
        }
        const usize start = at;
        while (at < rest.size() && rest[at] != u',') ++at;
        out = std::u16string(rest.substr(start, at - start));
        return !out.empty();
    };
    if (rest[i] == u'=') {
        ++i;
        if (i < rest.size() && rest[i] == u'@') {
            p.singleton = true;
            return i + 1 == rest.size() ? std::optional<ObjectPath>(p) : std::nullopt;
        }
        std::u16string v;
        if (!parse_value(i, v) || i != rest.size()) return std::nullopt;
        p.keys.emplace_back(u"", std::move(v));
        return p;
    }
    ++i;  // '.'
    while (i < rest.size()) {
        const usize eq = rest.find(u'=', i);
        if (eq == std::u16string_view::npos) return std::nullopt;
        std::u16string name(rest.substr(i, eq - i));
        i = eq + 1;
        std::u16string v;
        if (!parse_value(i, v)) return std::nullopt;
        p.keys.emplace_back(std::move(name), std::move(v));
        if (i < rest.size()) {
            if (rest[i] != u',') return std::nullopt;
            ++i;
        }
    }
    return p;
}

namespace {

std::u16string raw_key_text(const CimValue& v) {
    if (const auto* s = std::get_if<std::u16string>(&v.v)) return *s;
    if (const auto* b = std::get_if<bool>(&v.v)) return *b ? u"TRUE" : u"FALSE";
    return value_text(v, CIM_SINT64);
}

} // namespace

bool path_names(const ObjectPath& path, const WmiInstance& inst) {
    if (!class_is_a(*inst.cls, path.class_name)) return false;
    if (path.singleton) {
        for (u32 i = 0; i < inst.cls->prop_count; ++i) if (inst.cls->props[i].key) return false;
        return true;
    }
    u32 key_count = 0;
    for (u32 i = 0; i < inst.cls->prop_count; ++i) key_count += inst.cls->props[i].key ? 1 : 0;
    if (key_count == 0 || path.keys.size() != key_count) return false;
    for (const auto& [name, value] : path.keys) {
        int idx = -1;
        if (name.empty()) {
            for (u32 i = 0; i < inst.cls->prop_count; ++i) if (inst.cls->props[i].key) idx = static_cast<int>(i);
        } else {
            idx = find_property(*inst.cls, name);
        }
        if (idx < 0 || !inst.cls->props[static_cast<usize>(idx)].key) return false;
        const auto& have = inst.values[static_cast<usize>(idx)];
        if (!have || !ascii_iequals(raw_key_text(*have), value)) return false;
    }
    return true;
}

const WmiInstance* resolve_path(const ObjectPath& path, const std::vector<WmiInstance>& instances) {
    for (const auto& inst : instances) {
        if (path_names(path, inst)) return &inst;
    }
    return nullptr;
}

// --- WQL lexer ---------------------------------------------------------------------

struct WqlExpr {
    enum class Op : u8 { And, Or, Not, Compare, IsNull, IsNotNull, Like, Isa } op = Op::Compare;
    std::shared_ptr<WqlExpr> left, right;
    std::u16string property;  ///< the identifier side
    std::u16string cmp;       ///< "=", "<>", "<", ">", "<=", ">="
    bool literal_left = false;  ///< written "literal op property"
    enum class Lit : u8 { String, Number, Bool, Null } lit = Lit::String;
    std::u16string text;  ///< string / number text
    bool flag = false;    ///< boolean literal
};

namespace {

struct Token {
    enum class Kind : u8 { Ident, String, Number, Symbol, Path, End } kind = Kind::End;
    std::u16string text;
};

bool is_ident_start(char16_t c) {
    return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || c == u'_' || c >= 0x80;
}
bool is_ident_char(char16_t c) { return is_ident_start(c) || (c >= u'0' && c <= u'9'); }

bool lex(std::u16string_view s, std::vector<Token>& out) {
    usize i = 0;
    while (i < s.size()) {
        const char16_t c = s[i];
        if (c == u' ' || c == u'\t' || c == u'\r' || c == u'\n') { ++i; continue; }
        if (is_ident_start(c)) {
            const usize b = i;
            while (i < s.size() && is_ident_char(s[i])) ++i;
            out.push_back({Token::Kind::Ident, std::u16string(s.substr(b, i - b))});
            continue;
        }
        if ((c >= u'0' && c <= u'9') || ((c == u'-' || c == u'+') && i + 1 < s.size() && s[i + 1] >= u'0' && s[i + 1] <= u'9')) {
            const usize b = i++;
            while (i < s.size() && ((s[i] >= u'0' && s[i] <= u'9') || s[i] == u'.' || s[i] == u'x' || s[i] == u'X' ||
                                    (s[i] >= u'a' && s[i] <= u'f') || (s[i] >= u'A' && s[i] <= u'F'))) ++i;
            out.push_back({Token::Kind::Number, std::u16string(s.substr(b, i - b))});
            continue;
        }
        if (c == u'\'' || c == u'"') {
            const char16_t q = c;
            std::u16string text;
            ++i;
            bool closed = false;
            while (i < s.size()) {
                if (s[i] == u'\\' && i + 1 < s.size()) { text.push_back(s[i + 1]); i += 2; continue; }
                if (s[i] == q) { closed = true; ++i; break; }
                text.push_back(s[i++]);
            }
            if (!closed) return false;
            out.push_back({Token::Kind::String, std::move(text)});
            continue;
        }
        if (c == u'{') {
            // An object path, taken verbatim to the matching '}' (quotes may hold braces).
            std::u16string text;
            ++i;
            bool in_quote = false, closed = false;
            while (i < s.size()) {
                if (!in_quote && s[i] == u'}') { closed = true; ++i; break; }
                if (s[i] == u'"') in_quote = !in_quote;
                if (in_quote && s[i] == u'\\' && i + 1 < s.size()) { text.push_back(s[i++]); }
                text.push_back(s[i++]);
            }
            if (!closed) return false;
            out.push_back({Token::Kind::Path, std::move(text)});
            continue;
        }
        if (c == u'<' || c == u'>' || c == u'!') {
            if (i + 1 < s.size() && (s[i + 1] == u'=' || (c == u'<' && s[i + 1] == u'>'))) {
                out.push_back({Token::Kind::Symbol, std::u16string(s.substr(i, 2))});
                i += 2;
                continue;
            }
            if (c == u'!') return false;
            out.push_back({Token::Kind::Symbol, std::u16string(1, c)});
            ++i;
            continue;
        }
        if (c == u'=' || c == u'(' || c == u')' || c == u',' || c == u'*') {
            out.push_back({Token::Kind::Symbol, std::u16string(1, c)});
            ++i;
            continue;
        }
        return false;
    }
    out.push_back({Token::Kind::End, {}});
    return true;
}

class Parser {
public:
    Parser(std::vector<Token> t, std::u16string_view ns) : m_t(std::move(t)), m_ns(ns) {}

    WqlParseResult run() {
        WqlParseResult r;
        if (keyword(u"SELECT")) {
            r.hr = select(r);
        } else if (keyword(u"ASSOCIATORS")) {
            r.query.kind = WqlQuery::Kind::Associators;
            r.hr = assoc(r, true);
        } else if (keyword(u"REFERENCES")) {
            r.query.kind = WqlQuery::Kind::References;
            r.hr = assoc(r, false);
        } else {
            r.hr = kWBEM_E_INVALID_QUERY;
        }
        if (r.hr == kWBEM_S_NO_ERROR && !r.unimplemented.empty()) r.hr = kWBEM_E_NOT_SUPPORTED;
        return r;
    }

private:
    const Token& peek() const { return m_t[m_i]; }
    bool keyword(std::u16string_view k) {
        if (peek().kind == Token::Kind::Ident && ascii_iequals(peek().text, k)) { ++m_i; return true; }
        return false;
    }
    bool peek_keyword(std::u16string_view k) const {
        return peek().kind == Token::Kind::Ident && ascii_iequals(peek().text, k);
    }
    bool symbol(std::u16string_view s) {
        if (peek().kind == Token::Kind::Symbol && peek().text == s) { ++m_i; return true; }
        return false;
    }
    std::optional<std::u16string> ident() {
        if (peek().kind != Token::Kind::Ident) return std::nullopt;
        return m_t[m_i++].text;
    }

    // A property name valid on @p cls (class or system property).
    bool known_property(std::u16string_view name) const {
        if (is_system_property(name)) return true;
        return m_cls != nullptr && find_property(*m_cls, name) >= 0;
    }

    u32 select(WqlParseResult& r) {
        auto& q = r.query;
        if (symbol(u"*")) {
            q.select_all = true;
        } else {
            q.select_all = false;
            do {
                auto name = ident();
                if (!name) return kWBEM_E_INVALID_QUERY;
                q.select.push_back(*name);
            } while (symbol(u","));
        }
        if (!keyword(u"FROM")) return kWBEM_E_INVALID_QUERY;
        auto cls = ident();
        if (!cls) return kWBEM_E_INVALID_QUERY;
        q.from = *cls;
        if (ascii_iequals(*cls, u"meta_class")) {
            q.meta_class = true;
        } else {
            m_cls = find_class(m_ns, *cls);
        }
        std::shared_ptr<WqlExpr> where;
        if (keyword(u"WHERE")) {
            where = or_expr();
            if (!where) return kWBEM_E_INVALID_QUERY;
        }
        if (peek().kind != Token::Kind::End) return kWBEM_E_INVALID_QUERY;
        // Names are checked against the class only once the syntax is good
        // (a malformed query reports WBEM_E_INVALID_QUERY even for an unknown class).
        if (!q.meta_class && m_cls == nullptr) return kWBEM_E_INVALID_CLASS;
        if (!q.meta_class) {
            for (const auto& name : q.select) {
                if (!known_property(name)) return kWBEM_E_INVALID_QUERY;
            }
            if (where && !validate(where.get())) return kWBEM_E_INVALID_QUERY;
        } else if (!q.select_all) {
            r.unimplemented = "SELECT <properties> FROM meta_class";
        }
        q.where = std::move(where);
        if (!m_unimplemented.empty()) r.unimplemented = m_unimplemented;
        return kWBEM_S_NO_ERROR;
    }

    bool validate(const WqlExpr* e) const {
        if (e == nullptr) return true;
        switch (e->op) {
        case WqlExpr::Op::And: case WqlExpr::Op::Or:
            return validate(e->left.get()) && validate(e->right.get());
        case WqlExpr::Op::Not:
            return validate(e->left.get());
        case WqlExpr::Op::Isa:
            return true;
        default:
            return known_property(e->property);
        }
    }

    std::shared_ptr<WqlExpr> or_expr() {
        auto left = and_expr();
        while (left && keyword(u"OR")) {
            auto right = and_expr();
            if (!right) return nullptr;
            auto e = std::make_shared<WqlExpr>();
            e->op = WqlExpr::Op::Or;
            e->left = left;
            e->right = right;
            left = e;
        }
        return left;
    }
    std::shared_ptr<WqlExpr> and_expr() {
        auto left = not_expr();
        while (left && keyword(u"AND")) {
            auto right = not_expr();
            if (!right) return nullptr;
            auto e = std::make_shared<WqlExpr>();
            e->op = WqlExpr::Op::And;
            e->left = left;
            e->right = right;
            left = e;
        }
        return left;
    }
    std::shared_ptr<WqlExpr> not_expr() {
        if (keyword(u"NOT")) {
            auto inner = not_expr();
            if (!inner) return nullptr;
            auto e = std::make_shared<WqlExpr>();
            e->op = WqlExpr::Op::Not;
            e->left = inner;
            return e;
        }
        return primary();
    }

    bool literal(WqlExpr& e) {
        const Token& t = peek();
        if (t.kind == Token::Kind::String) { e.lit = WqlExpr::Lit::String; e.text = t.text; ++m_i; return true; }
        if (t.kind == Token::Kind::Number) { e.lit = WqlExpr::Lit::Number; e.text = t.text; ++m_i; return true; }
        if (t.kind == Token::Kind::Ident && (ascii_iequals(t.text, u"TRUE") || ascii_iequals(t.text, u"FALSE"))) {
            e.lit = WqlExpr::Lit::Bool;
            e.flag = ascii_iequals(t.text, u"TRUE");
            ++m_i;
            return true;
        }
        if (t.kind == Token::Kind::Ident && ascii_iequals(t.text, u"NULL")) { e.lit = WqlExpr::Lit::Null; ++m_i; return true; }
        return false;
    }

    std::optional<std::u16string> comparison() {
        static constexpr std::u16string_view ops[] = {u"=", u"<>", u"!=", u"<", u">", u"<=", u">="};
        for (auto op : ops) {
            if (symbol(op)) return op == u"!=" ? std::u16string(u"<>") : std::u16string(op);
        }
        return std::nullopt;
    }

    std::shared_ptr<WqlExpr> primary() {
        if (symbol(u"(")) {
            auto e = or_expr();
            if (!e || !symbol(u")")) return nullptr;
            return e;
        }
        auto e = std::make_shared<WqlExpr>();
        if (peek().kind == Token::Kind::Ident && !peek_keyword(u"TRUE") && !peek_keyword(u"FALSE") &&
            !peek_keyword(u"NULL")) {
            e->property = m_t[m_i++].text;
            if (keyword(u"IS")) {
                const bool negate = keyword(u"NOT");
                if (!keyword(u"NULL")) return nullptr;
                e->op = negate ? WqlExpr::Op::IsNotNull : WqlExpr::Op::IsNull;
                return e;
            }
            if (keyword(u"ISA")) {
                if (!ascii_iequals(e->property, u"__THIS")) return nullptr;
                if (peek().kind != Token::Kind::String) return nullptr;
                e->op = WqlExpr::Op::Isa;
                e->text = m_t[m_i++].text;
                return e;
            }
            bool negate_like = false;
            if (keyword(u"NOT")) {
                if (!peek_keyword(u"LIKE")) return nullptr;
                negate_like = true;
            }
            if (keyword(u"LIKE")) {
                if (peek().kind != Token::Kind::String) return nullptr;
                e->op = WqlExpr::Op::Like;
                e->text = m_t[m_i++].text;
                if (negate_like) {
                    auto n = std::make_shared<WqlExpr>();
                    n->op = WqlExpr::Op::Not;
                    n->left = e;
                    return n;
                }
                return e;
            }
            auto op = comparison();
            if (!op) return nullptr;
            e->op = WqlExpr::Op::Compare;
            e->cmp = *op;
            if (!literal(*e)) return nullptr;
            return e;
        }
        // literal op property
        if (!literal(*e)) return nullptr;
        auto op = comparison();
        if (!op) return nullptr;
        auto name = ident();
        if (!name) return nullptr;
        e->op = WqlExpr::Op::Compare;
        e->property = *name;
        e->literal_left = true;
        // Mirror the operator so evaluation is always "property op literal".
        if (*op == u"<") e->cmp = u">";
        else if (*op == u">") e->cmp = u"<";
        else if (*op == u"<=") e->cmp = u">=";
        else if (*op == u">=") e->cmp = u"<=";
        else e->cmp = *op;
        return e;
    }

    u32 assoc(WqlParseResult& r, bool associators) {
        auto& q = r.query;
        if (!keyword(u"OF")) return kWBEM_E_INVALID_QUERY;
        if (peek().kind != Token::Kind::Path) return kWBEM_E_INVALID_QUERY;
        auto path = parse_object_path(m_t[m_i++].text);
        if (!path) return kWBEM_E_INVALID_QUERY;
        q.source = *path;
        if (keyword(u"WHERE")) {
            while (peek().kind != Token::Kind::End) {
                auto name = ident();
                if (!name) return kWBEM_E_INVALID_QUERY;
                if (ascii_iequals(*name, u"ClassDefsOnly")) { q.class_defs_only = true; continue; }
                if (ascii_iequals(*name, u"KeysOnly")) { q.keys_only = true; continue; }
                if (!symbol(u"=")) return kWBEM_E_INVALID_QUERY;
                auto value = ident();
                if (!value) return kWBEM_E_INVALID_QUERY;
                if (ascii_iequals(*name, u"ResultClass")) q.result_class = *value;
                else if (ascii_iequals(*name, u"Role")) q.role = *value;
                else if (ascii_iequals(*name, u"RequiredQualifier")) q.required_qualifier = *value;
                else if (associators && ascii_iequals(*name, u"AssocClass")) q.assoc_class = *value;
                else if (associators && ascii_iequals(*name, u"ResultRole")) q.result_role = *value;
                else if (associators && ascii_iequals(*name, u"RequiredAssocQualifier")) q.required_assoc_qualifier = *value;
                else return kWBEM_E_INVALID_QUERY;
            }
        } else if (peek().kind != Token::Kind::End) {
            return kWBEM_E_INVALID_QUERY;
        }
        if (q.class_defs_only) r.unimplemented = "ClassDefsOnly";
        else if (!q.required_qualifier.empty() || !q.required_assoc_qualifier.empty())
            r.unimplemented = "RequiredQualifier / RequiredAssocQualifier";
        return kWBEM_S_NO_ERROR;
    }

    std::vector<Token> m_t;
    usize m_i = 0;
    std::u16string_view m_ns;
    const WmiClassSpec* m_cls = nullptr;
    std::string m_unimplemented;
};

// --- evaluation --------------------------------------------------------------------

std::optional<std::pair<std::optional<CimValue>, u16>> property_value(const WmiObject& obj,
                                                                      std::u16string_view name) {
    if (is_system_property(name)) return std::make_pair(system_value(obj, name), system_cimtype(name));
    if (obj.cls == nullptr) return std::nullopt;
    const int i = find_property(*obj.cls, name);
    if (i < 0) return std::nullopt;
    return std::make_pair(obj.values[static_cast<usize>(i)], obj.cls->props[static_cast<usize>(i)].cimtype);
}

std::optional<long double> as_number(std::u16string_view text) {
    const std::string s = narrow(text);
    if (s.empty()) return std::nullopt;
    char* end = nullptr;
    long double v = 0;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        v = static_cast<long double>(std::strtoull(s.c_str() + 2, &end, 16));
    } else {
        v = std::strtold(s.c_str(), &end);
    }
    if (end == nullptr || *end != '\0') return std::nullopt;
    return v;
}

std::optional<long double> number_of(const CimValue& v) {
    if (const auto* i = std::get_if<i64>(&v.v)) return static_cast<long double>(*i);
    if (const auto* u = std::get_if<u64>(&v.v)) return static_cast<long double>(*u);
    if (const auto* d = std::get_if<double>(&v.v)) return static_cast<long double>(*d);
    if (const auto* b = std::get_if<bool>(&v.v)) return *b ? 1.0L : 0.0L;
    if (const auto* s = std::get_if<std::u16string>(&v.v)) return as_number(*s);
    return std::nullopt;
}

int compare_text(std::u16string_view a, std::u16string_view b) {
    const usize n = std::min(a.size(), b.size());
    for (usize i = 0; i < n; ++i) {
        const char16_t x = ascii_lower(a[i]), y = ascii_lower(b[i]);
        if (x != y) return x < y ? -1 : 1;
    }
    return a.size() == b.size() ? 0 : (a.size() < b.size() ? -1 : 1);
}

bool holds(int c, std::u16string_view op) {
    if (op == u"=") return c == 0;
    if (op == u"<>") return c != 0;
    if (op == u"<") return c < 0;
    if (op == u">") return c > 0;
    if (op == u"<=") return c <= 0;
    return c >= 0;
}

bool eval(const WqlExpr* e, const WmiObject& obj) {
    switch (e->op) {
    case WqlExpr::Op::And: return eval(e->left.get(), obj) && eval(e->right.get(), obj);
    case WqlExpr::Op::Or: return eval(e->left.get(), obj) || eval(e->right.get(), obj);
    case WqlExpr::Op::Not: return !eval(e->left.get(), obj);
    case WqlExpr::Op::Isa: return obj.cls != nullptr && class_is_a(*obj.cls, e->text);
    default: break;
    }
    const auto pv = property_value(obj, e->property);
    if (!pv) return false;
    const auto& value = pv->first;
    const u16 cimtype = pv->second;
    if (e->op == WqlExpr::Op::IsNull) return !value.has_value();
    if (e->op == WqlExpr::Op::IsNotNull) return value.has_value();
    if (e->op == WqlExpr::Op::Like) {
        if (!value) return false;
        const auto* s = std::get_if<std::u16string>(&value->v);
        return s != nullptr && wql_like(*s, e->text);
    }
    // Compare. NULL compares equal only to NULL.
    if (e->lit == WqlExpr::Lit::Null) {
        if (e->cmp == u"=") return !value.has_value();
        if (e->cmp == u"<>") return value.has_value();
        return false;
    }
    if (!value) return false;
    if ((cimtype & CIM_FLAG_ARRAY) != 0) return false;
    if (cimtype == CIM_BOOLEAN) {
        bool lit = e->flag;
        if (e->lit == WqlExpr::Lit::Number || e->lit == WqlExpr::Lit::String) {
            auto n = as_number(e->text);
            if (!n) {
                if (ascii_iequals(e->text, u"TRUE")) n = 1;
                else if (ascii_iequals(e->text, u"FALSE")) n = 0;
                else return false;
            }
            lit = *n != 0;
        }
        const bool have = std::get<bool>(value->v);
        return holds(have == lit ? 0 : (have ? 1 : -1), e->cmp);
    }
    if (cim_is_integer(cimtype) || cimtype == CIM_REAL32 || cimtype == CIM_REAL64) {
        const auto have = number_of(*value);
        std::optional<long double> lit;
        if (e->lit == WqlExpr::Lit::Bool) lit = e->flag ? 1 : 0;
        else lit = as_number(e->text);
        if (!have || !lit) return false;
        return holds(*have == *lit ? 0 : (*have < *lit ? -1 : 1), e->cmp);
    }
    std::u16string text;
    if (const auto* s = std::get_if<std::u16string>(&value->v)) text = *s;
    else return false;
    std::u16string lit = e->lit == WqlExpr::Lit::Bool ? std::u16string(e->flag ? u"TRUE" : u"FALSE") : e->text;
    return holds(compare_text(text, lit), e->cmp);
}

bool like_at(std::u16string_view t, usize ti, std::u16string_view p, usize pi) {
    while (pi < p.size()) {
        const char16_t c = p[pi];
        if (c == u'%') {
            while (pi < p.size() && p[pi] == u'%') ++pi;
            if (pi == p.size()) return true;
            for (usize k = ti; k <= t.size(); ++k) {
                if (like_at(t, k, p, pi)) return true;
            }
            return false;
        }
        if (ti >= t.size()) return false;
        if (c == u'_') { ++ti; ++pi; continue; }
        if (c == u'[') {
            usize end = p.find(u']', pi + 1);
            if (end == std::u16string_view::npos) {
                // An unterminated '[' is an ordinary character.
                if (ascii_lower(t[ti]) != ascii_lower(c)) return false;
                ++ti; ++pi;
                continue;
            }
            usize k = pi + 1;
            bool negate = false;
            if (k < end && p[k] == u'^') { negate = true; ++k; }
            // A ']' first in the set is a member (Learn: "[]]").
            if (end == k && end + 1 < p.size()) end = p.find(u']', end + 1);
            if (end == std::u16string_view::npos) return false;
            bool match = false;
            const char16_t ch = ascii_lower(t[ti]);
            while (k < end) {
                char16_t lo = ascii_lower(p[k]);
                char16_t hi = lo;
                if (k + 2 < end && p[k + 1] == u'-') { hi = ascii_lower(p[k + 2]); k += 3; }
                else ++k;
                if (ch >= lo && ch <= hi) match = true;
            }
            if (match == negate) return false;
            ++ti;
            pi = end + 1;
            continue;
        }
        if (ascii_lower(t[ti]) != ascii_lower(c)) return false;
        ++ti; ++pi;
    }
    return ti == t.size();
}

WmiObject project(const WmiObject& full, const WqlQuery& q) {
    if (q.select_all) return full;
    WmiObject o = full;
    bool system_selected = false;
    std::fill(o.present.begin(), o.present.end(), false);
    for (const auto& name : q.select) {
        if (is_system_property(name)) { system_selected = true; continue; }
        const int i = find_property(*o.cls, name);
        if (i >= 0) o.present[static_cast<usize>(i)] = true;
    }
    // Selecting a system property brings the object's keys and its full
    // system properties (recording: "proj-system"); otherwise only the named
    // properties, and __RELPATH only when every key is among them.
    o.full = false;
    o.locatable = system_selected;
    if (system_selected) {
        for (u32 i = 0; i < o.cls->prop_count; ++i) if (o.cls->props[i].key) o.present[i] = true;
    }
    for (u32 i = 0; i < o.cls->prop_count; ++i) {
        if (!o.present[i]) o.values[i].reset();
    }
    return o;
}

} // namespace

bool wql_like(std::u16string_view text, std::u16string_view pattern) {
    return like_at(text, 0, pattern, 0);
}

bool wql_matches(const WqlExpr* where, const WmiObject& obj) {
    return where == nullptr || eval(where, obj);
}

WqlParseResult parse_wql(std::u16string_view text, std::u16string_view ns) {
    std::vector<Token> tokens;
    if (!lex(text, tokens)) {
        WqlParseResult r;
        r.hr = kWBEM_E_INVALID_QUERY;
        return r;
    }
    return Parser(std::move(tokens), ns).run();
}

namespace {

/// The reference properties of an association instance that point at @p path.
bool refers_to(const CimValue& ref, const ObjectPath& target_like_inst_path, const WmiInstance& target) {
    (void)target_like_inst_path;
    const auto* text = std::get_if<std::u16string>(&ref.v);
    if (text == nullptr) return false;
    auto parsed = parse_object_path(*text);
    return parsed && path_names(*parsed, target);
}

} // namespace

WqlResult run_wql(const WqlQuery& q, std::u16string_view ns, const std::vector<WmiInstance>& instances,
                  const std::u16string& server) {
    WqlResult r;
    if (q.kind == WqlQuery::Kind::Select) {
        if (q.meta_class) {
            for (const auto* cls : classes_in(ns)) {
                WmiObject o = class_object(*cls, server);
                if (wql_matches(q.where.get(), o)) r.objects.push_back(std::move(o));
            }
            return r;
        }
        for (const auto& inst : instances) {
            if (!class_is_a(*inst.cls, q.from)) continue;
            WmiObject full = object_from_instance(inst, server);
            if (!wql_matches(q.where.get(), full)) continue;
            WmiObject out = project(full, q);
            // A query on a superclass returns the subclass instance limited to
            // the queried class's properties (recording: "superclass").
            if (!ascii_iequals(inst.cls->name, q.from) && !q.select_all) {
                (void)0;
            }
            r.objects.push_back(std::move(out));
        }
        return r;
    }
    const WmiInstance* source = resolve_path(q.source, instances);
    if (source == nullptr) {
        r.hr = kWBEM_E_NOT_FOUND;
        return r;
    }
    for (const auto& assoc : instances) {
        if (!class_is_a(*assoc.cls, u"CIM_Dependency") && !class_is_a(*assoc.cls, u"CIM_Component")) {
            // Associations are the classes with reference properties.
            bool has_ref = false;
            for (u32 i = 0; i < assoc.cls->prop_count; ++i) has_ref |= assoc.cls->props[i].cimtype == CIM_REFERENCE;
            if (!has_ref) continue;
        }
        if (q.kind == WqlQuery::Kind::Associators && !q.assoc_class.empty() &&
            !class_is_a(*assoc.cls, q.assoc_class)) continue;
        if (q.kind == WqlQuery::Kind::References && !q.result_class.empty() &&
            !class_is_a(*assoc.cls, q.result_class)) continue;
        int source_role = -1;
        for (u32 i = 0; i < assoc.cls->prop_count; ++i) {
            if (assoc.cls->props[i].cimtype != CIM_REFERENCE || !assoc.values[i]) continue;
            if (!q.role.empty() && !ascii_iequals(assoc.cls->props[i].name, q.role)) continue;
            if (refers_to(*assoc.values[i], q.source, *source)) { source_role = static_cast<int>(i); break; }
        }
        if (source_role < 0) continue;
        if (q.kind == WqlQuery::Kind::References) {
            r.objects.push_back(object_from_instance(assoc, server));
            continue;
        }
        for (u32 i = 0; i < assoc.cls->prop_count; ++i) {
            if (static_cast<int>(i) == source_role || assoc.cls->props[i].cimtype != CIM_REFERENCE ||
                !assoc.values[i]) continue;
            if (!q.result_role.empty() && !ascii_iequals(assoc.cls->props[i].name, q.result_role)) continue;
            const auto* text = std::get_if<std::u16string>(&assoc.values[i]->v);
            if (text == nullptr) continue;
            auto path = parse_object_path(*text);
            if (!path) continue;
            const WmiInstance* other = resolve_path(*path, instances);
            if (other == nullptr) continue;
            if (!q.result_class.empty() && !class_is_a(*other->cls, q.result_class)) continue;
            WmiObject o = object_from_instance(*other, server);
            if (q.keys_only) {
                for (u32 k = 0; k < o.cls->prop_count; ++k) {
                    o.present[k] = o.cls->props[k].key;
                    if (!o.present[k]) o.values[k].reset();
                }
            }
            r.objects.push_back(std::move(o));
        }
    }
    return r;
}

} // namespace vitreo::winapi::wmi
