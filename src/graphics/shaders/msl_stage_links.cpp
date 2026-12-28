// SPDX-License-Identifier: LGPL-2.1-only
#include "graphics/shaders/msl_stage_links.hpp"

#include <vitreo/common.hpp>

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

namespace vitreo::graphics {

namespace {

constexpr std::string_view kLocation = "user(locn";
constexpr usize kNone = std::string_view::npos;

bool is_word(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
bool is_digit(char c) { return c >= '0' && c <= '9'; }

std::string_view trimmed(std::string_view s) {
    while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
    return s;
}

/// The next whole word @p word at or after @p from.
usize find_word(std::string_view s, std::string_view word, usize from) {
    for (usize at = s.find(word, from); at != kNone; at = s.find(word, at + 1)) {
        const usize end = at + word.size();
        if ((at == 0 || !is_word(s[at - 1])) && (end == s.size() || !is_word(s[end]))) return at;
    }
    return kNone;
}

usize skip_space(std::string_view s, usize at) {
    while (at < s.size() && is_space(s[at])) ++at;
    return at;
}

std::string_view word_at(std::string_view s, usize at) {
    usize end = at;
    while (end < s.size() && is_word(s[end])) ++end;
    return s.substr(at, end - at);
}

/// The position of the bracket closing the one at @p open.
usize closing(std::string_view s, usize open) {
    const char up = s[open];
    const char down = up == '(' ? ')' : up == '{' ? '}' : up == '[' ? ']' : '>';
    usize depth = 0;
    for (usize at = open; at < s.size(); ++at) {
        if (s[at] == up) ++depth;
        if (s[at] == down && --depth == 0) return at;
    }
    return kNone;
}

struct Member {
    std::string_view text;       ///< The declaration, without its `;`.
    std::string_view name;
    std::string_view scalar;     ///< Component type, for a linked member.
    std::string_view attributes; ///< Between `[[` and `]]`.
    std::string_view mode;       ///< `interpolation::...` of an interpolant.
    u32 components = 0;          ///< 0: no location, passed on as it is.
    u32 first = 0;               ///< First component within the location.
    usize location_end = 0;      ///< In attributes: past the location's digits.
    usize location_close = 0;    ///< In attributes: the `)` of user(...).
    u32 elements = 0;            ///< Array length of an unlinked member.
};

struct Interface {
    std::string_view name;
    usize name_at = 0;
    usize body_begin = 0;
    usize body_end = 0;          ///< At the closing brace.
    std::vector<Member> members;
};

/// Component type and count of `float`, `int4`, ...; nothing for other types.
std::optional<std::pair<std::string_view, u32>> component_type(std::string_view type) {
    type = trimmed(type);
    if (type.starts_with("metal::")) type.remove_prefix(7);
    u32 count = 1;
    if (!type.empty() && type.back() >= '2' && type.back() <= '4') {
        count = static_cast<u32>(type.back() - '0');
        type.remove_suffix(1);
    }
    for (const std::string_view known : {"float", "int", "uint", "half", "short", "ushort"}) {
        if (type == known) return std::pair{type, count};
    }
    return std::nullopt;
}

std::optional<Member> parse_member(std::string_view text) {
    Member m;
    m.text = text;
    const usize open = text.find("[[");
    std::string_view declared = trimmed(text.substr(0, open));
    std::string_view after;
    if (open != kNone) {
        const usize close = text.find("]]", open);
        if (close == kNone) return std::nullopt;
        m.attributes = text.substr(open + 2, close - open - 2);
        after = trimmed(text.substr(close + 2));
    }
    // `name[N] [[...]]` or `name [[...]] [N]`.
    if (!declared.empty() && declared.back() == ']') {
        const usize bracket = declared.rfind('[');
        if (bracket == kNone || !after.empty()) return std::nullopt;
        after = declared.substr(bracket);
        declared = trimmed(declared.substr(0, bracket));
    }
    if (!after.empty()) {
        if (after.front() != '[' || after.back() != ']') return std::nullopt;
        const std::string_view length = trimmed(after.substr(1, after.size() - 2));
        if (length.empty()) return std::nullopt;
        for (const char c : length) {
            if (!is_digit(c)) return std::nullopt;
            m.elements = m.elements * 10 + static_cast<u32>(c - '0');
        }
    }
    usize name = declared.size();
    while (name > 0 && is_word(declared[name - 1])) --name;
    m.name = declared.substr(name);
    std::string_view type = trimmed(declared.substr(0, name));
    if (m.name.empty() || type.empty()) return std::nullopt;
    const usize location = m.attributes.find(kLocation);
    if (location == kNone) return m;
    if (m.elements != 0) return std::nullopt;

    usize at = location + kLocation.size();
    const usize digits = at;
    while (at < m.attributes.size() && is_digit(m.attributes[at])) ++at;
    if (at == digits) return std::nullopt;
    m.location_end = at;
    if (at < m.attributes.size() && m.attributes[at] == '_') {
        ++at;
        if (at >= m.attributes.size() || m.attributes[at] < '0' || m.attributes[at] > '3') return std::nullopt;
        m.first = static_cast<u32>(m.attributes[at++] - '0');
    }
    if (at >= m.attributes.size() || m.attributes[at] != ')') return std::nullopt;
    m.location_close = at;
    if (type.starts_with("interpolant<") && type.back() == '>') {
        const std::string_view inner = type.substr(12, type.size() - 13);
        const usize comma = inner.find(',');
        if (comma == kNone) return std::nullopt;
        m.mode = trimmed(inner.substr(comma + 1));
        type = inner.substr(0, comma);
    }
    const auto components = component_type(type);
    if (!components.has_value()) return std::nullopt;
    m.scalar = components->first;
    m.components = components->second;
    return m;
}

/// The struct around @p at, a position within one of its members.
std::optional<Interface> parse_interface(std::string_view msl, usize at) {
    Interface s;
    const usize open = msl.rfind('{', at);
    if (open == kNone) return std::nullopt;
    usize name_end = open;
    while (name_end > 0 && is_space(msl[name_end - 1])) --name_end;
    usize name = name_end;
    while (name > 0 && is_word(msl[name - 1])) --name;
    s.name = msl.substr(name, name_end - name);
    s.name_at = name;
    usize keyword = name;
    while (keyword > 0 && is_space(msl[keyword - 1])) --keyword;
    if (s.name.empty() || keyword < 6 || msl.substr(keyword - 6, 6) != "struct") return std::nullopt;
    s.body_begin = open + 1;
    s.body_end = closing(msl, open);
    if (s.body_end == kNone) return std::nullopt;
    usize from = s.body_begin;
    while (from < s.body_end) {
        from = skip_space(msl, from);
        if (from >= s.body_end) break;
        if (msl.substr(from, 2) == "//") {
            from = msl.find('\n', from);
            if (from == kNone) return std::nullopt;
            continue;
        }
        const usize end = msl.find(';', from);
        if (end == kNone || end > s.body_end) return std::nullopt;
        auto member = parse_member(msl.substr(from, end - from));
        if (!member.has_value()) return std::nullopt;
        s.members.push_back(*member);
        from = end + 1;
    }
    return s;
}

std::string link_type(const Interface& s) { return "vitreo_link_" + std::string(s.name); }
std::string link_function(const Interface& s) { return "vitreo_to_link_" + std::string(s.name); }

/// Member @p index of the link struct: its name, or one component's.
std::string link_member(usize index, u32 component) {
    return "m" + std::to_string(index) + "_" + std::to_string(component);
}

void append_link_struct(std::string& out, const Interface& s) {
    out += "\nstruct " + link_type(s) + "\n{\n";
    for (usize i = 0; i < s.members.size(); ++i) {
        const Member& m = s.members[i];
        if (m.components == 0) {
            out.append("    ").append(m.text).append(";\n");
            continue;
        }
        for (u32 c = 0; c < m.components; ++c) {
            out += "    ";
            if (m.mode.empty()) out += m.scalar;
            else out.append("interpolant<").append(m.scalar).append(", ").append(m.mode).append(">");
            out += " " + link_member(i, c) + " [[";
            out.append(m.attributes.substr(0, m.location_end));
            out += "_" + std::to_string(m.first + c);
            out.append(m.attributes.substr(m.location_close));
            out += "]];\n";
        }
    }
    out += "};\n";
}

/// Every element of an unlinked member of @p object, as an initializer.
void append_plain_value(std::string& out, const Member& m, std::string_view object) {
    if (m.elements == 0) {
        out.append(object).append(".").append(m.name);
        return;
    }
    out += "{ ";
    for (u32 e = 0; e < m.elements; ++e) {
        if (e != 0) out += ", ";
        out.append(object).append(".").append(m.name) += "[" + std::to_string(e) + "]";
    }
    out += " }";
}

/// The function turning @p s into its link struct (vertex and mesh outputs).
void append_to_link(std::string& out, const Interface& s) {
    const std::string type = link_type(s);
    out += "static inline __attribute__((always_inline)) " + type + " " + link_function(s) + "(";
    out.append(s.name).append(" v)\n{\n    ") += type + " l = { ";
    for (usize i = 0; i < s.members.size(); ++i) {
        const Member& m = s.members[i];
        if (i != 0) out += ", ";
        if (m.components == 0) append_plain_value(out, m, "v");
        for (u32 c = 0; c < m.components; ++c) {
            if (c != 0) out += ", ";
            out.append("v.").append(m.name);
            if (m.components != 1) (out += ".") += "xyzw"[c];
        }
    }
    out += " };\n    return l;\n}\n";
}

/// The initializer of @p s from the link struct @p object (pixel inputs).
std::string from_link(const Interface& s, std::string_view object) {
    std::string out = "{ ";
    for (usize i = 0; i < s.members.size(); ++i) {
        const Member& m = s.members[i];
        if (i != 0) out += ", ";
        if (m.components == 0) {
            append_plain_value(out, m, object);
            continue;
        }
        // An interpolant's components are bound in place, by reference.
        if (!m.mode.empty()) out += "{ ";
        else if (m.components != 1) out.append(m.scalar) += std::to_string(m.components) + "(";
        for (u32 c = 0; c < m.components; ++c) {
            if (c != 0) out += ", ";
            out.append(object) += "." + link_member(i, c);
        }
        if (!m.mode.empty()) out += " }";
        else if (m.components != 1) out += ")";
    }
    return out + " }";
}

/// `interpolant<float4, P>` over four `interpolant<float, P>`: a pixel shader
/// evaluates it where it asks for (EvaluateAttribute*), component by component.
std::string interpolants_type(u32 components) { return "vitreo_interpolants" + std::to_string(components); }

void append_interpolants(std::string& out, u32 components) {
    out += "\ntemplate <typename T, typename P> struct " + interpolants_type(components) + "\n{\n";
    for (u32 c = 0; c < components; ++c) {
        out += "    thread const metal::interpolant<T, P>& i" + std::to_string(c) + ";\n";
    }
    const std::string result = components == 1 ? "T" : "metal::vec<T, " + std::to_string(components) + ">";
    for (const auto& [name, type] : {std::pair{"center", ""}, std::pair{"centroid", ""},
                                     std::pair{"sample", "uint"}, std::pair{"offset", "float2"}}) {
        const bool argument = *type != '\0';
        out += "    " + result + " interpolate_at_" + name + "(" + (argument ? std::string(type) + " at" : "") +
               ") const { return " + result + "(";
        for (u32 c = 0; c < components; ++c) {
            out += (c != 0 ? ", i" : "i") + std::to_string(c) + ".interpolate_at_" + name +
                   (argument ? "(at)" : "()");
        }
        out += "); }\n";
    }
    out += "};\n";
}

/// Where the value a `return` at @p at gives ends: at its `;`, or with the
/// line when a macro of the body is what returns.
usize statement_end(std::string_view msl, usize at) {
    const usize line = msl.rfind('\n', at) + 1;  // npos + 1 is 0
    if (msl.substr(skip_space(msl, line), 7) != "#define") return msl.find(';', at);
    return std::min(msl.find('\n', at), msl.find(';', at));
}

struct Edit {
    usize at;
    usize length;
    std::string text;
};

/// `vertex NAME entry(...) { ... return x; }`: returns the link struct.
bool edit_vertex_functions(std::string_view msl, const Interface& s, std::vector<Edit>& edits) {
    bool used = false;
    for (usize at = find_word(msl, "vertex", 0); at != kNone; at = find_word(msl, "vertex", at + 1)) {
        const usize type = skip_space(msl, at + 6);
        if (word_at(msl, type) != s.name) continue;
        const usize parameters = msl.find('(', type);
        if (parameters == kNone) continue;
        const usize parameters_end = closing(msl, parameters);
        if (parameters_end == kNone) continue;
        const usize body = skip_space(msl, parameters_end + 1);
        if (body >= msl.size() || msl[body] != '{') continue;
        const usize body_end = closing(msl, body);
        if (body_end == kNone) continue;
        edits.push_back({type, s.name.size(), link_type(s)});
        for (usize r = find_word(msl, "return", body); r < body_end; r = find_word(msl, "return", r + 1)) {
            const usize value = skip_space(msl, r + 6);
            const usize end = statement_end(msl, r);
            edits.push_back({value, 0, link_function(s) + "("});
            edits.push_back({end, 0, ")"});
        }
        used = true;
    }
    return used;
}

/// `metal::mesh<VERTEX, PRIMITIVE, ...>` and its set_vertex / set_primitive.
bool edit_mesh(std::string_view msl, const Interface& s, std::vector<Edit>& edits) {
    bool used = false;
    for (usize at = find_word(msl, "mesh", 0); at != kNone; at = find_word(msl, "mesh", at + 1)) {
        if (at + 4 >= msl.size() || msl[at + 4] != '<') continue;
        usize argument = at + 5;
        for (const std::string_view setter : {".set_vertex(", ".set_primitive("}) {
            argument = skip_space(msl, argument);
            const std::string_view type = word_at(msl, argument);
            if (type == s.name) {
                edits.push_back({argument, type.size(), link_type(s)});
                for (usize call = msl.find(setter); call != kNone; call = msl.find(setter, call + 1)) {
                    const usize open = call + setter.size() - 1;
                    const usize comma = msl.find(',', open);
                    const usize close = closing(msl, open);
                    if (comma == kNone || close == kNone || comma > close) continue;
                    edits.push_back({skip_space(msl, comma + 1), 0, link_function(s) + "("});
                    edits.push_back({close, 0, ")"});
                }
                used = true;
            }
            argument += type.size() + 1;
        }
    }
    return used;
}

/// `fragment T entry(NAME in [[stage_in]], ...) {`: takes the link struct and
/// builds NAME from it first.
bool edit_fragment_functions(std::string_view msl, const Interface& s, std::vector<Edit>& edits) {
    bool used = false;
    for (usize at = msl.find("[[stage_in]]"); at != kNone; at = msl.find("[[stage_in]]", at + 1)) {
        usize name_end = at;
        while (name_end > 0 && is_space(msl[name_end - 1])) --name_end;
        usize name = name_end;
        while (name > 0 && is_word(msl[name - 1])) --name;
        usize type_end = name;
        while (type_end > 0 && is_space(msl[type_end - 1])) --type_end;
        usize type = type_end;
        while (type > 0 && is_word(msl[type - 1])) --type;
        if (msl.substr(type, type_end - type) != s.name) continue;
        const usize body = msl.find('{', at);
        if (body == kNone) continue;
        edits.push_back({type, s.name.size(), link_type(s)});
        edits.push_back({name, name_end - name, "vitreo_link_in"});
        std::string first = "\n    ";
        first.append(s.name).append(" ").append(msl.substr(name, name_end - name));
        edits.push_back({body + 1, 0, first + " = " + from_link(s, "vitreo_link_in") + ";"});
        used = true;
    }
    return used;
}

}  // namespace

bool msl_has_stage_links(std::string_view msl) noexcept { return msl.find(kLocation) != kNone; }

std::string msl_with_scalar_stage_links(std::string_view msl) {
    std::vector<Edit> edits;
    u32 interpolants = 0;  // bit n: a type of n components is needed
    usize first_struct = kNone;
    for (usize at = msl.find(kLocation); at != kNone;) {
        const auto s = parse_interface(msl, at);
        if (!s.has_value()) {
            at = msl.find(kLocation, at + 1);
            continue;
        }
        const bool output = edit_vertex_functions(msl, *s, edits) | edit_mesh(msl, *s, edits);
        const bool input = edit_fragment_functions(msl, *s, edits);
        if (output || input) {
            std::string link;
            append_link_struct(link, *s);
            if (output) append_to_link(link, *s);
            const usize struct_end = msl.find(';', s->body_end);
            edits.push_back({struct_end + 1, 0, std::move(link)});
            const usize keyword = msl.rfind("struct", s->name_at);
            first_struct = std::min(first_struct, keyword);
        }
        if (input) {
            for (const Member& m : s->members) {
                if (m.mode.empty()) continue;
                interpolants |= 1u << m.components;
                std::string text = interpolants_type(m.components) + "<";
                text.append(m.scalar).append(", ").append(m.mode).append("> ").append(m.name);
                edits.push_back({static_cast<usize>(m.text.data() - msl.data()), m.text.size(), std::move(text)});
            }
        }
        at = msl.find(kLocation, s->body_end);
    }
    if (edits.empty()) return std::string(msl);
    if (interpolants != 0) {
        std::string types;
        for (u32 n = 1; n <= 4; ++n) {
            if ((interpolants & (1u << n)) != 0) append_interpolants(types, n);
        }
        edits.push_back({first_struct, 0, types + "\n"});
    }
    std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.at < b.at; });
    std::string out;
    usize grown = msl.size();
    for (const Edit& e : edits) grown += e.text.size();
    out.reserve(grown);
    usize copied = 0;
    for (const Edit& e : edits) {
        out.append(msl.substr(copied, e.at - copied));
        out += e.text;
        copied = e.at + e.length;
    }
    out.append(msl.substr(copied));
    return out;
}

}  // namespace vitreo::graphics
