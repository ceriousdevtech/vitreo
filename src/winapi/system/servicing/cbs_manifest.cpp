// SPDX-License-Identifier: LGPL-2.1-only
/// @file cbs_manifest.cpp
/// @brief CBS component and package manifests (see the header).

#include "winapi/system/servicing/cbs_manifest.hpp"

#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <set>

namespace vitreo::winapi::servicing {

namespace {

void append_utf8(std::string& out, u32 cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::optional<std::string> to_utf8(std::span<const u8> bytes) {
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF)
        return std::string(reinterpret_cast<const char*>(bytes.data() + 3), bytes.size() - 3);
    const bool le = bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE;
    const bool be = bytes.size() >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF;
    if (!le && !be) return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    std::string out;
    for (usize i = 2; i + 1 < bytes.size(); i += 2) {
        const auto unit_at = [&](usize k) {
            return le ? static_cast<u32>(bytes[k] | (bytes[k + 1] << 8))
                      : static_cast<u32>((bytes[k] << 8) | bytes[k + 1]);
        };
        u32 unit = unit_at(i);
        if (unit >= 0xD800 && unit <= 0xDBFF && i + 3 < bytes.size()) {
            const u32 low = unit_at(i + 2);
            if (low < 0xDC00 || low > 0xDFFF) return std::nullopt;
            unit = 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00);
            i += 2;
        }
        append_utf8(out, unit);
    }
    return out;
}

std::string_view local_of(std::string_view qname) {
    const usize colon = qname.find(':');
    return colon == std::string_view::npos ? qname : qname.substr(colon + 1);
}

class Reader {
public:
    explicit Reader(std::string_view text) : text_(text) {}

    std::unique_ptr<XmlElement> document() {
        std::unique_ptr<XmlElement> root;
        std::vector<XmlElement*> stack;
        std::vector<std::string> open;
        while (pos_ < text_.size()) {
            if (text_[pos_] != '<') {
                ++pos_;
                continue;
            }
            if (starts("<!--")) {
                if (!skip_past("-->")) return nullptr;
                continue;
            }
            if (starts("<![CDATA[")) {
                if (!skip_past("]]>")) return nullptr;
                continue;
            }
            if (starts("<?")) {
                if (!skip_past("?>")) return nullptr;
                continue;
            }
            if (starts("<!")) {
                if (!skip_past(">")) return nullptr;
                continue;
            }
            if (starts("</")) {
                pos_ += 2;
                const std::string name = read_name();
                skip_space();
                if (pos_ >= text_.size() || text_[pos_] != '>') return nullptr;
                ++pos_;
                if (open.empty() || open.back() != name) return nullptr;
                open.pop_back();
                stack.pop_back();
                continue;
            }
            ++pos_;
            const std::string qname = read_name();
            if (qname.empty()) return nullptr;
            auto element = std::make_unique<XmlElement>();
            element->local = std::string(local_of(qname));
            bool self_closing = false;
            for (;;) {
                skip_space();
                if (pos_ >= text_.size()) return nullptr;
                if (text_[pos_] == '>') {
                    ++pos_;
                    break;
                }
                if (starts("/>")) {
                    pos_ += 2;
                    self_closing = true;
                    break;
                }
                const std::string name = read_name();
                if (name.empty()) return nullptr;
                skip_space();
                if (pos_ >= text_.size() || text_[pos_] != '=') return nullptr;
                ++pos_;
                skip_space();
                auto value = read_quoted();
                if (!value) return nullptr;
                // Namespace declarations and qualified attributes belong to
                // other schemas.
                if (name == "xmlns" || name.find(':') != std::string::npos) continue;
                element->attributes[name] = std::move(*value);
            }
            XmlElement* raw = element.get();
            if (stack.empty()) {
                if (root) return nullptr;
                root = std::move(element);
            } else {
                stack.back()->children.push_back(std::move(element));
            }
            if (!self_closing) {
                stack.push_back(raw);
                open.push_back(qname);
            }
        }
        if (!stack.empty()) return nullptr;
        return root;
    }

private:
    bool starts(std::string_view s) const { return text_.substr(pos_, s.size()) == s; }
    bool skip_past(std::string_view s) {
        const usize end = text_.find(s, pos_);
        if (end == std::string_view::npos) return false;
        pos_ = end + s.size();
        return true;
    }
    void skip_space() {
        while (pos_ < text_.size() &&
               (text_[pos_] == ' ' || text_[pos_] == '\t' || text_[pos_] == '\r' || text_[pos_] == '\n'))
            ++pos_;
    }
    std::string read_name() {
        const usize start = pos_;
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '>' || c == '/' || c == '=' ||
                c == '<' || c == '"' || c == '\'')
                break;
            ++pos_;
        }
        return std::string(text_.substr(start, pos_ - start));
    }
    std::optional<std::string> read_quoted() {
        if (pos_ >= text_.size() || (text_[pos_] != '"' && text_[pos_] != '\'')) return std::nullopt;
        const char quote = text_[pos_++];
        const usize end = text_.find(quote, pos_);
        if (end == std::string_view::npos) return std::nullopt;
        const std::string_view raw = text_.substr(pos_, end - pos_);
        pos_ = end + 1;
        std::string out;
        for (usize i = 0; i < raw.size(); ++i) {
            if (raw[i] == '<') return std::nullopt;
            if (raw[i] != '&') {
                out.push_back(raw[i]);
                continue;
            }
            const usize semi = raw.find(';', i);
            if (semi == std::string_view::npos) return std::nullopt;
            const std::string_view entity = raw.substr(i + 1, semi - i - 1);
            if (entity == "amp") out.push_back('&');
            else if (entity == "lt") out.push_back('<');
            else if (entity == "gt") out.push_back('>');
            else if (entity == "quot") out.push_back('"');
            else if (entity == "apos") out.push_back('\'');
            else if (entity.size() > 1 && entity[0] == '#') {
                const bool hex = entity[1] == 'x' || entity[1] == 'X';
                u32 cp = 0;
                const auto digits = entity.substr(hex ? 2 : 1);
                const auto [p, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), cp,
                                                     hex ? 16 : 10);
                if (ec != std::errc{} || p != digits.data() + digits.size() || cp > 0x10FFFF)
                    return std::nullopt;
                append_utf8(out, cp);
            } else {
                return std::nullopt;
            }
            i = semi;
        }
        return out;
    }

    std::string_view text_;
    usize pos_ = 0;
};

std::string attr_or_empty(const XmlElement& e, std::string_view name) {
    const std::string* v = e.attr(name);
    return v ? *v : std::string{};
}

Identity read_identity(const XmlElement& e) {
    Identity id;
    id.name = attr_or_empty(e, "name");
    id.version = attr_or_empty(e, "version");
    id.architecture = attr_or_empty(e, "processorArchitecture");
    id.language = attr_or_empty(e, "language");
    id.public_key_token = ascii_to_lower(attr_or_empty(e, "publicKeyToken"));
    id.build_type = attr_or_empty(e, "buildType");
    id.version_scope = attr_or_empty(e, "versionScope");
    return id;
}

void note_unhandled(ComponentManifest& m, std::string what) {
    if (std::find(m.unhandled.begin(), m.unhandled.end(), what) == m.unhandled.end())
        m.unhandled.push_back(std::move(what));
}

PackageParent read_parent(const XmlElement& e) {
    PackageParent p;
    p.build_compare = attr_or_empty(e, "buildCompare");
    for (const auto& c : e.children) {
        if (c->local == "assemblyIdentity") p.any_of.push_back(read_identity(*c));
        else if (c->local == "parent") p.nested.push_back(read_parent(*c));
    }
    return p;
}

bool parse_u64(std::string_view text, u64& out) {
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        const auto digits = text.substr(2);
        const auto [p, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), out, 16);
        return ec == std::errc{} && p == digits.data() + digits.size();
    }
    const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), out, 10);
    return !text.empty() && ec == std::errc{} && p == text.data() + text.size();
}

std::wstring widen(std::string_view utf8) {
    std::wstring out;
    for (usize i = 0; i < utf8.size();) {
        const u8 c = static_cast<u8>(utf8[i]);
        u32 cp;
        usize n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
        else { cp = c & 0x07; n = 4; }
        for (usize k = 1; k < n && i + k < utf8.size(); ++k)
            cp = (cp << 6) | (static_cast<u8>(utf8[i + k]) & 0x3F);
        i += n;
        // The capsule's wstrings hold UTF-16 code units.
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<wchar_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<wchar_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<wchar_t>(cp));
        }
    }
    return out;
}

}  // namespace

const std::string* XmlElement::attr(std::string_view name) const {
    const auto it = attributes.find(std::string(name));
    return it == attributes.end() ? nullptr : &it->second;
}

const XmlElement* XmlElement::child(std::string_view name) const {
    for (const auto& c : children)
        if (c->local == name) return c.get();
    return nullptr;
}

std::unique_ptr<XmlElement> parse_xml(std::span<const u8> bytes) {
    const auto text = to_utf8(bytes);
    if (!text) return nullptr;
    return Reader(*text).document();
}

bool Identity::same_component(const Identity& o) const {
    return ascii_iequals(name, o.name) && ascii_iequals(version, o.version) &&
           ascii_iequals(architecture, o.architecture) && ascii_iequals(language, o.language) &&
           ascii_iequals(public_key_token, o.public_key_token);
}

std::optional<ComponentManifest> parse_component_manifest(std::span<const u8> bytes) {
    const auto root = parse_xml(bytes);
    if (!root || root->local != "assembly") return std::nullopt;
    ComponentManifest m;
    bool have_identity = false;
    for (const auto& e : root->children) {
        const std::string& tag = e->local;
        if (tag == "assemblyIdentity") {
            m.identity = read_identity(*e);
            have_identity = true;
        } else if (tag == "deployment") {
            m.deployment = true;
        } else if (tag == "dependency") {
            for (const auto& d : e->children) {
                if (d->local != "dependentAssembly") continue;
                const std::string* type = d->attr("dependencyType");
                if (type == nullptr || *type != "install") continue;
                if (const XmlElement* id = d->child("assemblyIdentity"))
                    m.install_dependencies.push_back(read_identity(*id));
            }
        } else if (tag == "file") {
            FileEntry f;
            f.name = attr_or_empty(*e, "name");
            f.destination = attr_or_empty(*e, "destinationPath");
            for (const auto& c : e->children) {
                if (c->local == "gac") {
                    f.gac = true;
                    f.gac_version = attr_or_empty(*c, "managedversion");
                } else if (c->local == "ngen") {
                    f.ngen = true;
                    note_unhandled(m, "file/ngen");
                } else if (c->local == "lodctr") {
                    f.lodctr = true;
                    note_unhandled(m, "file/lodctr");
                } else if (c->local == "signatureInfo") {
                    note_unhandled(m, "file/signatureInfo");
                }
            }
            if (f.name.empty()) return std::nullopt;
            m.files.push_back(std::move(f));
        } else if (tag == "directories") {
            for (const auto& d : e->children)
                if (d->local == "directory") m.directories.push_back(attr_or_empty(*d, "destinationPath"));
        } else if (tag == "registryKeys") {
            for (const auto& k : e->children) {
                if (k->local != "registryKey") continue;
                RegistryKeyEntry key;
                key.key_name = attr_or_empty(*k, "keyName");
                if (key.key_name.empty()) return std::nullopt;
                if (k->attr("perUserVirtualization") != nullptr)
                    note_unhandled(m, "registryKey@perUserVirtualization");
                for (const auto& v : k->children) {
                    if (v->local == "securityDescriptor") {
                        note_unhandled(m, "registryKey/securityDescriptor");
                        continue;
                    }
                    if (v->local != "registryValue") continue;
                    RegistryValueEntry value;
                    value.name = attr_or_empty(*v, "name");
                    value.type = attr_or_empty(*v, "valueType");
                    if (const std::string* raw = v->attr("value")) {
                        value.value = *raw;
                        value.has_value = true;
                    }
                    key.values.push_back(std::move(value));
                }
                m.registry_keys.push_back(std::move(key));
            }
        } else if (tag == "instrumentation" || tag == "mof" || tag == "taskScheduler" ||
                   tag == "memberships" || tag == "categoryMembership" || tag == "migration" ||
                   tag == "rescache" || tag == "configuration" || tag == "localization" ||
                   tag == "trustInfo" || tag == "genericCommands") {
            // localization only feeds instrumentation's $(string.*) text;
            // trustInfo holds the security descriptors of files and keys.
            note_unhandled(m, tag);
        }
        // runtime, debuggingInfo, description-only elements carry no install
        // step.
    }
    if (!have_identity || m.identity.name.empty()) return std::nullopt;
    return m;
}

std::optional<PackageManifest> parse_package_manifest(std::span<const u8> bytes) {
    const auto root = parse_xml(bytes);
    if (!root || root->local != "assembly") return std::nullopt;
    const XmlElement* id = root->child("assemblyIdentity");
    const XmlElement* package = root->child("package");
    if (id == nullptr || package == nullptr) return std::nullopt;
    PackageManifest p;
    p.identity = read_identity(*id);
    p.identifier = attr_or_empty(*package, "identifier");
    p.release_type = attr_or_empty(*package, "releaseType");
    for (const auto& e : package->children) {
        if (e->local == "parent") {
            p.parent = read_parent(*e);
        } else if (e->local == "update") {
            PackageUpdate u;
            u.name = attr_or_empty(*e, "name");
            for (const auto& c : e->children) {
                const XmlElement* cid = c->child("assemblyIdentity");
                if (cid == nullptr) continue;
                if (c->local == "component") u.components.push_back(read_identity(*cid));
                else if (c->local == "package") u.packages.push_back(read_identity(*cid));
            }
            p.updates.push_back(std::move(u));
        }
    }
    return p;
}

int compare_versions(std::string_view a, std::string_view b) {
    const auto parts = [](std::string_view v) {
        std::array<u64, 4> out{};
        for (usize i = 0; i < 4 && !v.empty(); ++i) {
            const usize dot = v.find('.');
            const std::string_view part = v.substr(0, dot);
            u64 n = 0;
            (void)std::from_chars(part.data(), part.data() + part.size(), n);
            out[i] = n;
            v = dot == std::string_view::npos ? std::string_view{} : v.substr(dot + 1);
        }
        return out;
    };
    const auto pa = parts(a), pb = parts(b);
    for (usize i = 0; i < 4; ++i) {
        if (pa[i] != pb[i]) return pa[i] < pb[i] ? -1 : 1;
    }
    return 0;
}

bool parent_applies(const PackageParent& parent, std::span<const OsPackage> installed) {
    bool any = parent.any_of.empty();
    for (const Identity& want : parent.any_of) {
        for (const OsPackage& have : installed) {
            if (!ascii_iequals(have.name, want.name)) continue;
            const int c = compare_versions(have.version, want.version);
            const std::string& op = parent.build_compare;
            const bool ok = op.empty() || (op == "GE" && c >= 0) || (op == "EQ" && c == 0) ||
                            (op == "LE" && c <= 0) || (op == "GT" && c > 0) || (op == "LT" && c < 0);
            if (ok) any = true;
        }
    }
    if (!any) return false;
    for (const PackageParent& nested : parent.nested)
        if (!parent_applies(nested, installed)) return false;
    return true;
}

std::optional<std::string> Variables::lookup(std::string_view name) const {
    const std::string system32 = wow64_component ? "C:\\Windows\\SysWOW64" : "C:\\Windows\\System32";
    if (name == "runtime.windows") return std::string("C:\\Windows");
    if (name == "runtime.system32") return system32;
    if (name == "runtime.wbem") return system32 + "\\wbem";
    if (name == "runtime.inf") return std::string("C:\\Windows\\INF");
    if (name == "runtime.programFiles")
        return std::string(wow64_component ? "C:\\Program Files (x86)" : "C:\\Program Files");
    if (name == "runtime.programData") return std::string("C:\\ProgramData");
    if (name == "assembly.empty") return std::string();
    return std::nullopt;
}

std::optional<std::string> expand(std::string_view text, const Variables& vars, std::string* unknown) {
    std::string out;
    for (usize i = 0; i < text.size(); ++i) {
        if (text[i] == '$' && i + 1 < text.size() && text[i + 1] == '(') {
            const usize close = text.find(')', i + 2);
            if (close == std::string_view::npos) {
                out.append(text.substr(i));
                break;
            }
            const std::string_view name = text.substr(i + 2, close - i - 2);
            const auto value = vars.lookup(name);
            if (!value) {
                if (unknown) *unknown = std::string(name);
                return std::nullopt;
            }
            out += *value;
            i = close;
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

std::optional<capsule::RegValue> registry_value(const RegistryValueEntry& entry, const Variables& vars,
                                                std::string& why) {
    using capsule::RegType;
    using capsule::RegValue;
    std::string unknown;
    const auto expanded = expand(entry.value, vars, &unknown);
    if (!expanded) {
        why = "unknown manifest variable $(" + unknown + ")";
        return std::nullopt;
    }
    const std::string& t = entry.type;
    if (t == "REG_SZ" || t == "REG_EXPAND_SZ") {
        RegValue v;
        v.type = t == "REG_SZ" ? RegType::Sz : RegType::ExpandSz;
        v.data = widen(*expanded);
        return v;
    }
    if (t == "REG_DWORD" || t == "REG_QWORD") {
        u64 n = 0;
        if (!parse_u64(*expanded, n) || (t == "REG_DWORD" && n > 0xFFFFFFFFull)) {
            why = "the number \"" + *expanded + "\" does not parse";
            return std::nullopt;
        }
        RegValue v;
        if (t == "REG_DWORD") {
            v.type = RegType::Dword;
            v.data = static_cast<u32>(n);
        } else {
            v.type = RegType::Qword;
            v.data = n;
        }
        return v;
    }
    if (t == "REG_BINARY" || t == "REG_NONE") {
        const std::string& h = *expanded;
        if (h.size() % 2 != 0) {
            why = "odd-length binary data";
            return std::nullopt;
        }
        std::vector<u8> bytes;
        for (usize i = 0; i < h.size(); i += 2) {
            u8 b = 0;
            const auto [p, ec] = std::from_chars(h.data() + i, h.data() + i + 2, b, 16);
            if (ec != std::errc{} || p != h.data() + i + 2) {
                why = "binary data is not hex";
                return std::nullopt;
            }
            bytes.push_back(b);
        }
        RegValue v;
        if (t == "REG_BINARY") {
            v.type = RegType::Binary;
        } else {
            v.type = RegType::Raw;
            v.raw_type = 0;
        }
        v.data = std::move(bytes);
        return v;
    }
    if (t == "REG_MULTI_SZ") {
        // "a","b",...: each string quoted, separated by commas.
        std::vector<std::wstring> items;
        const std::string& s = *expanded;
        usize i = 0;
        while (i < s.size()) {
            while (i < s.size() && (s[i] == ' ' || s[i] == ',')) ++i;
            if (i >= s.size()) break;
            if (s[i] != '"') {
                why = "REG_MULTI_SZ item is not quoted";
                return std::nullopt;
            }
            const usize end = s.find('"', i + 1);
            if (end == std::string::npos) {
                why = "REG_MULTI_SZ item is not terminated";
                return std::nullopt;
            }
            items.push_back(widen(std::string_view(s).substr(i + 1, end - i - 1)));
            i = end + 1;
        }
        const bool well_formed =
            std::none_of(items.begin(), items.end(), [](const std::wstring& w) { return w.empty(); });
        RegValue v;
        if (well_formed) {
            v.type = RegType::MultiSz;
            v.data = std::move(items);
            return v;
        }
        // An empty item cannot be held as a list: store the exact bytes
        // (each item and its terminator, then the list terminator).
        std::vector<u8> bytes;
        for (const std::wstring& w : items) {
            for (wchar_t c : w) {
                bytes.push_back(static_cast<u8>(c & 0xFF));
                bytes.push_back(static_cast<u8>((c >> 8) & 0xFF));
            }
            bytes.push_back(0);
            bytes.push_back(0);
        }
        bytes.push_back(0);
        bytes.push_back(0);
        v.type = RegType::Raw;
        v.raw_type = 7;
        v.data = std::move(bytes);
        return v;
    }
    why = "unsupported value type " + t;
    return std::nullopt;
}

std::optional<std::string> gac_directory(const ComponentManifest& component, const FileEntry& file) {
    const std::string arch = ascii_to_lower(component.identity.architecture);
    std::string gac;
    if (arch == "msil") gac = "GAC_MSIL";
    else if (arch == "x86") gac = "GAC_32";
    else if (arch == "amd64") gac = "GAC_64";
    else return std::nullopt;
    const usize dot = file.name.rfind('.');
    const std::string assembly = dot == std::string::npos ? file.name : file.name.substr(0, dot);
    const std::string& lang = component.identity.language;
    const std::string culture = (lang.empty() || ascii_iequals(lang, "neutral")) ? std::string{} : lang;
    return gac + "\\" + assembly + "\\v4.0_" + file.gac_version + "_" + culture + "_" +
           component.identity.public_key_token;
}

}  // namespace vitreo::winapi::servicing
