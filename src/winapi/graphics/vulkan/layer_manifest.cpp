// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/layer_manifest.hpp"

#include "capsule/registry/registry.hpp"
#include "vitreo/case_fold.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <set>

namespace vitreo::winapi::vulkan_layers {
namespace {

// -----------------------------------------------------------------------------
// JSON (RFC 8259)
// -----------------------------------------------------------------------------

class JsonParser {
public:
    explicit JsonParser(std::string_view text) : m_text(text) {}

    std::optional<JsonValue> document() {
        if (m_text.substr(0, 3) == "\xEF\xBB\xBF") m_pos = 3;
        JsonValue value;
        if (!parse_value(value, 0)) return std::nullopt;
        skip_space();
        if (m_pos != m_text.size()) return std::nullopt;
        return value;
    }

private:
    static constexpr int kMaxDepth = 128;

    void skip_space() {
        while (m_pos < m_text.size() &&
               (m_text[m_pos] == ' ' || m_text[m_pos] == '\t' || m_text[m_pos] == '\n' || m_text[m_pos] == '\r')) {
            ++m_pos;
        }
    }

    bool literal(std::string_view word) {
        if (m_text.substr(m_pos, word.size()) != word) return false;
        m_pos += word.size();
        return true;
    }

    bool parse_value(JsonValue& out, int depth) {
        if (depth > kMaxDepth) return false;
        skip_space();
        if (m_pos >= m_text.size()) return false;
        const char c = m_text[m_pos];
        if (c == '{') return parse_object(out, depth);
        if (c == '[') return parse_array(out, depth);
        if (c == '"') {
            out.kind = JsonValue::Kind::String;
            return parse_string(out.string);
        }
        if (c == 't') { out.kind = JsonValue::Kind::Bool; out.boolean = true; return literal("true"); }
        if (c == 'f') { out.kind = JsonValue::Kind::Bool; out.boolean = false; return literal("false"); }
        if (c == 'n') { out.kind = JsonValue::Kind::Null; return literal("null"); }
        return parse_number(out);
    }

    bool parse_number(JsonValue& out) {
        const usize start = m_pos;
        if (m_pos < m_text.size() && m_text[m_pos] == '-') ++m_pos;
        if (m_pos >= m_text.size()) return false;
        if (m_text[m_pos] == '0') {
            ++m_pos;
        } else if (m_text[m_pos] >= '1' && m_text[m_pos] <= '9') {
            while (m_pos < m_text.size() && std::isdigit(static_cast<unsigned char>(m_text[m_pos]))) ++m_pos;
        } else {
            return false;
        }
        if (m_pos < m_text.size() && m_text[m_pos] == '.') {
            ++m_pos;
            const usize digits = m_pos;
            while (m_pos < m_text.size() && std::isdigit(static_cast<unsigned char>(m_text[m_pos]))) ++m_pos;
            if (m_pos == digits) return false;
        }
        if (m_pos < m_text.size() && (m_text[m_pos] == 'e' || m_text[m_pos] == 'E')) {
            ++m_pos;
            if (m_pos < m_text.size() && (m_text[m_pos] == '+' || m_text[m_pos] == '-')) ++m_pos;
            const usize digits = m_pos;
            while (m_pos < m_text.size() && std::isdigit(static_cast<unsigned char>(m_text[m_pos]))) ++m_pos;
            if (m_pos == digits) return false;
        }
        out.kind = JsonValue::Kind::Number;
        out.number = std::strtod(std::string(m_text.substr(start, m_pos - start)).c_str(), nullptr);
        return true;
    }

    static void append_utf8(std::string& out, u32 code) {
        if (code < 0x80) {
            out.push_back(static_cast<char>(code));
        } else if (code < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else if (code < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (code >> 18)));
            out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        }
    }

    bool hex4(u32& out) {
        if (m_pos + 4 > m_text.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char h = m_text[m_pos++];
            out <<= 4;
            if (h >= '0' && h <= '9') out |= static_cast<u32>(h - '0');
            else if (h >= 'a' && h <= 'f') out |= static_cast<u32>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') out |= static_cast<u32>(h - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool parse_string(std::string& out) {
        ++m_pos;  // opening quote
        while (m_pos < m_text.size()) {
            const char c = m_text[m_pos++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (m_pos >= m_text.size()) return false;
            const char e = m_text[m_pos++];
            switch (e) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                u32 code = 0;
                if (!hex4(code)) return false;
                if (code >= 0xD800 && code <= 0xDBFF) {
                    u32 low = 0;
                    if (m_text.substr(m_pos, 2) != "\\u") return false;
                    m_pos += 2;
                    if (!hex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                } else if (code >= 0xDC00 && code <= 0xDFFF) {
                    return false;
                }
                append_utf8(out, code);
                break;
            }
            default: return false;
            }
        }
        return false;
    }

    bool parse_array(JsonValue& out, int depth) {
        ++m_pos;
        out.kind = JsonValue::Kind::Array;
        skip_space();
        if (m_pos < m_text.size() && m_text[m_pos] == ']') { ++m_pos; return true; }
        while (true) {
            JsonValue element;
            if (!parse_value(element, depth + 1)) return false;
            out.array.push_back(std::move(element));
            skip_space();
            if (m_pos >= m_text.size()) return false;
            if (m_text[m_pos] == ',') { ++m_pos; continue; }
            if (m_text[m_pos] == ']') { ++m_pos; return true; }
            return false;
        }
    }

    bool parse_object(JsonValue& out, int depth) {
        ++m_pos;
        out.kind = JsonValue::Kind::Object;
        skip_space();
        if (m_pos < m_text.size() && m_text[m_pos] == '}') { ++m_pos; return true; }
        while (true) {
            skip_space();
            if (m_pos >= m_text.size() || m_text[m_pos] != '"') return false;
            std::string key;
            if (!parse_string(key)) return false;
            skip_space();
            if (m_pos >= m_text.size() || m_text[m_pos] != ':') return false;
            ++m_pos;
            JsonValue member;
            if (!parse_value(member, depth + 1)) return false;
            out.object.emplace_back(std::move(key), std::move(member));
            skip_space();
            if (m_pos >= m_text.size()) return false;
            if (m_text[m_pos] == ',') { ++m_pos; continue; }
            if (m_text[m_pos] == '}') { ++m_pos; return true; }
            return false;
        }
    }

    std::string_view m_text;
    usize m_pos{0};
};

// -----------------------------------------------------------------------------
// Paths and strings
// -----------------------------------------------------------------------------

bool is_absolute(std::string_view path) {
    return (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' &&
            (path[2] == '\\' || path[2] == '/')) ||
           (!path.empty() && (path[0] == '\\' || path[0] == '/'));
}

std::string backslashes(std::string_view path) {
    std::string out(path);
    std::replace(out.begin(), out.end(), '/', '\\');
    return out;
}

std::string join(std::string_view dir, std::string_view name) {
    std::string out = backslashes(dir);
    if (!out.empty() && out.back() != '\\') out.push_back('\\');
    out += backslashes(name);
    return out;
}

std::string directory_of(std::string_view path) {
    const auto slash = path.find_last_of("\\/");
    return slash == std::string_view::npos ? std::string{} : std::string(path.substr(0, slash));
}

/// The decimal number at the start of a manifest string ("7" -> 7), as the
/// loader reads implementation_version and spec_version; numbers accepted too.
std::optional<u32> number_member(const JsonValue& object, std::string_view key) {
    const JsonValue* value = object.find(key);
    if (!value) return std::nullopt;
    if (value->kind == JsonValue::Kind::Number) return static_cast<u32>(value->number);
    if (value->kind != JsonValue::Kind::String) return std::nullopt;
    return static_cast<u32>(std::strtoul(value->string.c_str(), nullptr, 10));
}

std::vector<std::string> string_array(const JsonValue& object, std::string_view key) {
    std::vector<std::string> out;
    const JsonValue* value = object.find(key);
    if (!value || value->kind != JsonValue::Kind::Array) return out;
    for (const auto& element : value->array) {
        if (element.kind == JsonValue::Kind::String) out.push_back(element.string);
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> string_pairs(const JsonValue& object) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& [key, value] : object.object) {
        if (value.kind == JsonValue::Kind::String) out.emplace_back(key, value.string);
    }
    return out;
}

std::vector<LayerExtension> extensions(const JsonValue& layer, std::string_view key) {
    std::vector<LayerExtension> out;
    const JsonValue* list = layer.find(key);
    if (!list || list->kind != JsonValue::Kind::Array) return out;
    for (const auto& element : list->array) {
        if (element.kind != JsonValue::Kind::Object) continue;
        const std::string* name = element.find_string("name");
        if (!name) continue;
        LayerExtension extension;
        extension.name = *name;
        extension.spec_version = number_member(element, "spec_version").value_or(0);
        extension.entrypoints = string_array(element, "entrypoints");
        out.push_back(std::move(extension));
    }
    return out;
}

std::optional<LayerManifest> parse_layer(const JsonValue& object, std::string_view manifest_path, bool implicit,
                                         u32 file_version, u32 process_bits) {
    if (object.kind != JsonValue::Kind::Object) return std::nullopt;
    LayerManifest layer;
    layer.manifest_path = std::string(manifest_path);
    layer.file_format_version = file_version;
    layer.implicit = implicit;
    const std::string* name = object.find_string("name");
    if (!name) return std::nullopt;
    layer.name = *name;
    // "DEVICE" layers are skipped as if not found (manifest "type").
    if (const std::string* type = object.find_string("type")) {
        if (*type != "INSTANCE" && *type != "GLOBAL") return std::nullopt;
    }
    layer.component_layers = string_array(object, "component_layers");
    const std::string* library = object.find_string("library_path");
    if (layer.is_meta() == (library != nullptr)) return std::nullopt;
    if (library) {
        const std::string path = *library;
        if (is_absolute(path)) layer.library_path = backslashes(path);
        else if (path.find_first_of("\\/") != std::string::npos) layer.library_path = join(directory_of(manifest_path), path);
        else layer.library_path = path;
    }
    // Measured: api_version, implementation_version and description are
    // required (a layer without one is skipped).
    const std::string* api = object.find_string("api_version");
    const auto implementation = number_member(object, "implementation_version");
    const std::string* description = object.find_string("description");
    if (!api || !implementation || !description) return std::nullopt;
    layer.api_version = parse_version(*api);
    layer.implementation_version = *implementation;
    layer.description = *description;
    if (const std::string* arch = object.find_string("library_arch")) {
        if ((*arch == "32" && process_bits != 32) || (*arch == "64" && process_bits != 64)) return std::nullopt;
    }
    if (const JsonValue* functions = object.find("functions"); functions && functions->kind == JsonValue::Kind::Object) {
        for (auto& [key, value] : string_pairs(*functions)) layer.functions[key] = value;
    }
    layer.instance_extensions = extensions(object, "instance_extensions");
    layer.device_extensions = extensions(object, "device_extensions");
    if (const JsonValue* enable = object.find("enable_environment"); enable && enable->kind == JsonValue::Kind::Object) {
        layer.enable_environment = string_pairs(*enable);
    }
    const JsonValue* disable = object.find("disable_environment");
    if (disable && disable->kind == JsonValue::Kind::Object) layer.disable_environment = string_pairs(*disable);
    // Implicit layers must name a disable_environment (measured: skipped).
    if (implicit && (!disable || disable->kind != JsonValue::Kind::Object)) return std::nullopt;
    if (implicit && file_version >= parse_version("1.1.2")) {
        if (const JsonValue* pre = object.find("pre_instance_functions"); pre && pre->kind == JsonValue::Kind::Object) {
            for (auto& [key, value] : string_pairs(*pre)) layer.pre_instance_functions[key] = value;
        }
    }
    layer.app_keys = string_array(object, "app_keys");
    layer.blacklisted_layers = string_array(object, "blacklisted_layers");
    layer.override_paths = string_array(object, "override_paths");
    return layer;
}

// -----------------------------------------------------------------------------
// Discovery
// -----------------------------------------------------------------------------

constexpr std::string_view kKhronosKey = "SOFTWARE\\Khronos\\Vulkan\\";
// devguid.h GUID_DEVCLASS_DISPLAY and GUID_DEVCLASS_SOFTWARECOMPONENT.
constexpr std::string_view kClassKeys[] = {
    "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}",
    "SYSTEM\\CurrentControlSet\\Control\\Class\\{5c4c3332-344d-483c-8739-259e934c9cc8}",
};
constexpr std::string_view kOverrideLayer = "VK_LAYER_LUNARG_override";

std::vector<std::string> split(std::string_view text, char separator) {
    std::vector<std::string> out;
    usize start = 0;
    while (start <= text.size()) {
        const usize end = std::min(text.find(separator, start), text.size());
        std::string item(text.substr(start, end - start));
        while (!item.empty() && std::isspace(static_cast<unsigned char>(item.front()))) item.erase(item.begin());
        while (!item.empty() && std::isspace(static_cast<unsigned char>(item.back()))) item.pop_back();
        if (!item.empty()) out.push_back(std::move(item));
        start = end + 1;
    }
    return out;
}

void read_manifest(const DiscoverySources& sources, const std::string& path, bool implicit,
                   std::vector<LayerManifest>& out) {
    if (!sources.read_file) return;
    const auto text = sources.read_file(path);
    if (!text) return;
    for (auto& layer : parse_manifest(*text, path, implicit, sources.process_bits)) out.push_back(std::move(layer));
}

/// One search-path entry: a directory (its *.json files, NTFS name order) or
/// a manifest file.
void scan_path(const DiscoverySources& sources, const std::string& entry, bool implicit,
               std::vector<LayerManifest>& out) {
    const auto names = sources.list_directory ? sources.list_directory(entry) : std::nullopt;
    if (!names) {
        read_manifest(sources, backslashes(entry), implicit, out);
        return;
    }
    std::vector<std::string> json;
    for (const auto& name : *names) {
        if (name.size() > 5 && ascii_iequals(std::string_view(name).substr(name.size() - 5), ".json")) json.push_back(name);
    }
    std::sort(json.begin(), json.end(), [](const std::string& a, const std::string& b) { return ascii_to_lower(a) < ascii_to_lower(b); });
    for (const auto& name : json) read_manifest(sources, join(entry, name), implicit, out);
}

void scan_env_paths(const DiscoverySources& sources, std::string_view variable, bool implicit,
                    std::vector<LayerManifest>& out) {
    if (!sources.env) return;
    const auto value = sources.env(variable);
    if (!value) return;
    for (const auto& entry : split(*value, ';')) scan_path(sources, entry, implicit, out);
}

void scan_registry(const DiscoverySources& sources, bool machine, std::string_view key, bool implicit,
                   std::vector<LayerManifest>& out) {
    if (!sources.registry_values) return;
    for (const auto& value : sources.registry_values(machine, key)) {
        // A DWORD of 0 enables the manifest the value names.
        if (value.is_dword && value.dword == 0) read_manifest(sources, value.name, implicit, out);
    }
}

/// The display-adapter and software-component device keys
/// (Vulkan{Implicit,Explicit}Layers, and their Wow form in a 32-bit process).
void scan_device_keys(const DiscoverySources& sources, bool implicit, std::vector<LayerManifest>& out) {
    if (!sources.registry_values || !sources.machine_subkeys) return;
    std::string value_name = implicit ? "VulkanImplicitLayers" : "VulkanExplicitLayers";
    if (sources.process_bits == 32) value_name += "Wow";
    for (const auto class_key : kClassKeys) {
        for (const auto& device : sources.machine_subkeys(class_key)) {
            const std::string key = std::string(class_key) + "\\" + device;
            for (const auto& value : sources.registry_values(true, key)) {
                if (!ascii_iequals(value.name, value_name)) continue;
                for (const auto& path : value.strings) read_manifest(sources, path, implicit, out);
            }
        }
    }
}

bool glob_matches(std::string_view glob, std::string_view name) {
    const bool head = !glob.empty() && glob.front() == '*';
    const bool tail = glob.size() > 1 && glob.back() == '*';
    std::string_view core = glob.substr(head ? 1 : 0);
    if (tail && !core.empty()) core.remove_suffix(1);
    const std::string n = ascii_to_lower(name), c = ascii_to_lower(core);
    if (head && tail) return n.find(c) != std::string::npos;
    if (head) return n.size() >= c.size() && n.compare(n.size() - c.size(), c.size(), c) == 0;
    if (tail) return n.compare(0, c.size(), c) == 0;
    return n == c;
}

bool override_applies(const LayerManifest& layer, const DiscoverySources& sources) {
    if (!layer.implicit || layer.name != kOverrideLayer || !implicit_layer_active(layer, sources)) return false;
    if (layer.app_keys.empty()) return true;
    return std::ranges::any_of(layer.app_keys, [&](const std::string& key) {
        return ascii_iequals(backslashes(key), backslashes(sources.executable_path));
    });
}

} // namespace

const JsonValue* JsonValue::find(std::string_view key) const {
    for (const auto& [name, value] : object) {
        if (name == key) return &value;
    }
    return nullptr;
}

const std::string* JsonValue::find_string(std::string_view key) const {
    const JsonValue* value = find(key);
    return value && value->kind == Kind::String ? &value->string : nullptr;
}

std::optional<JsonValue> parse_json(std::string_view text) { return JsonParser(text).document(); }

u32 parse_version(std::string_view text) {
    u32 parts[3]{};
    usize index = 0;
    for (const auto& part : split(text, '.')) {
        if (index >= 3) break;
        parts[index++] = static_cast<u32>(std::strtoul(part.c_str(), nullptr, 10));
    }
    // VK_MAKE_API_VERSION(0, major, minor, patch).
    return (parts[0] << 22) | ((parts[1] & 0x3FFu) << 12) | (parts[2] & 0xFFFu);
}

std::vector<LayerManifest> parse_manifest(std::string_view text, std::string_view manifest_path, bool implicit,
                                          u32 process_bits) {
    std::vector<LayerManifest> out;
    const auto document = parse_json(text);
    if (!document || document->kind != JsonValue::Kind::Object) return out;
    const std::string* version = document->find_string("file_format_version");
    if (!version) return out;
    const u32 file_version = parse_version(*version);
    if (const JsonValue* layers = document->find("layers"); layers && layers->kind == JsonValue::Kind::Array) {
        for (const auto& element : layers->array) {
            if (auto layer = parse_layer(element, manifest_path, implicit, file_version, process_bits)) {
                out.push_back(std::move(*layer));
            }
        }
    } else if (const JsonValue* layer = document->find("layer")) {
        if (auto parsed = parse_layer(*layer, manifest_path, implicit, file_version, process_bits)) {
            out.push_back(std::move(*parsed));
        }
    }
    return out;
}

bool filter_matches(std::string_view filter_list, std::string_view name) {
    return std::ranges::any_of(split(filter_list, ','), [&](const std::string& glob) { return glob_matches(glob, name); });
}

bool implicit_layer_active(const LayerManifest& layer, const DiscoverySources& sources) {
    for (const auto& [variable, value] : layer.enable_environment) {
        const auto set = sources.env ? sources.env(variable) : std::nullopt;
        if (!set || *set != value) return false;
    }
    for (const auto& [variable, value] : layer.disable_environment) {
        (void)value;
        const auto set = sources.env ? sources.env(variable) : std::nullopt;
        if (set && !set->empty()) return false;
    }
    return true;
}

std::vector<LayerManifest> discover_layers(const DiscoverySources& sources) {
    // LoaderInterfaceArchitecture.md "Elevated Privilege Caveats": an elevated
    // process uses neither the path variables nor the HKCU locations.
    const bool user = !sources.elevated;
    std::vector<LayerManifest> implicit;
    if (user) scan_env_paths(sources, "VK_ADD_IMPLICIT_LAYER_PATH", true, implicit);
    if (user && sources.env && sources.env("VK_IMPLICIT_LAYER_PATH")) {
        scan_env_paths(sources, "VK_IMPLICIT_LAYER_PATH", true, implicit);
    } else {
        scan_registry(sources, true, std::string(kKhronosKey) + "ImplicitLayers", true, implicit);
        scan_device_keys(sources, true, implicit);
        if (user) scan_registry(sources, false, std::string(kKhronosKey) + "ImplicitLayers", true, implicit);
    }

    std::vector<LayerManifest> explicit_layers;
    const LayerManifest* override_layer = nullptr;
    for (const auto& layer : implicit) {
        if (override_applies(layer, sources)) {
            override_layer = &layer;
            break;
        }
    }
    if (override_layer && !override_layer->override_paths.empty()) {
        // "Override Meta-Layer": its paths replace every explicit search location.
        for (const auto& path : override_layer->override_paths) scan_path(sources, path, false, explicit_layers);
    } else {
        if (user) scan_env_paths(sources, "VK_ADD_LAYER_PATH", false, explicit_layers);
        if (user && sources.env && sources.env("VK_LAYER_PATH")) {
            scan_env_paths(sources, "VK_LAYER_PATH", false, explicit_layers);
        } else {
            scan_registry(sources, true, std::string(kKhronosKey) + "ExplicitLayers", false, explicit_layers);
            scan_device_keys(sources, false, explicit_layers);
            if (user) scan_registry(sources, false, std::string(kKhronosKey) + "ExplicitLayers", false, explicit_layers);
        }
    }

    std::vector<LayerManifest> layers = std::move(implicit);
    for (auto& layer : explicit_layers) layers.push_back(std::move(layer));

    // A meta layer is usable only when every component layer was found.
    std::vector<LayerManifest> usable;
    for (const auto& layer : layers) {
        if (layer.is_meta() && !std::ranges::all_of(layer.component_layers, [&](const std::string& component) {
                return std::ranges::any_of(layers, [&](const LayerManifest& other) {
                    return !other.is_meta() && other.name == component;
                });
            })) {
            continue;
        }
        usable.push_back(layer);
    }

    const auto disable = sources.env ? sources.env("VK_LOADER_LAYERS_DISABLE") : std::nullopt;
    const auto allow = sources.env ? sources.env("VK_LOADER_LAYERS_ALLOW") : std::nullopt;
    if (disable) {
        const auto globs = split(*disable, ',');
        for (auto& layer : usable) {
            const bool matched = std::ranges::any_of(globs, [&](const std::string& glob) {
                if (ascii_iequals(glob, "~all~")) return true;
                if (ascii_iequals(glob, "~implicit~")) return layer.implicit;
                if (ascii_iequals(glob, "~explicit~")) return !layer.implicit;
                return glob_matches(glob, layer.name);
            });
            layer.filter_disabled = matched && !(allow && filter_matches(*allow, layer.name));
        }
    }
    return usable;
}

const LayerManifest* find_layer(const std::vector<LayerManifest>& layers, std::string_view name,
                                bool include_disabled) {
    for (const auto& layer : layers) {
        if (layer.name == name && (include_disabled || !layer.filter_disabled)) return &layer;
    }
    return nullptr;
}

std::vector<LayerManifest> activate_layers(const std::vector<LayerManifest>& layers,
                                           const std::vector<std::string>& application,
                                           const DiscoverySources& sources, std::optional<std::string>& missing) {
    missing.reset();
    std::vector<LayerManifest> out;
    std::set<std::string> blacklist;
    for (const auto& layer : layers) {
        if (override_applies(layer, sources) && !layer.filter_disabled) {
            blacklist.insert(layer.blacklisted_layers.begin(), layer.blacklisted_layers.end());
        }
    }
    const auto add = [&](const LayerManifest& layer, const auto& self, int depth) -> void {
        if (depth > 16) return;
        if (layer.is_meta()) {
            for (const auto& component : layer.component_layers) {
                if (const LayerManifest* found = find_layer(layers, component, true); found && !found->is_meta()) {
                    self(*found, self, depth + 1);
                }
            }
            return;
        }
        if (blacklist.contains(layer.name)) return;
        if (std::ranges::any_of(out, [&](const LayerManifest& seen) { return seen.name == layer.name; })) return;
        out.push_back(layer);
    };
    // Application names are checked first: an unavailable one fails the call.
    for (const auto& name : application) {
        if (!find_layer(layers, name)) {
            missing = name;
            return {};
        }
    }
    for (const auto& layer : layers) {
        if (layer.implicit && !layer.filter_disabled && implicit_layer_active(layer, sources)) add(layer, add, 0);
    }
    if (sources.env) {
        if (const auto names = sources.env("VK_INSTANCE_LAYERS")) {
            for (const auto& name : split(*names, ';')) {
                if (const LayerManifest* layer = find_layer(layers, name, true)) add(*layer, add, 0);
            }
        }
        if (const auto enable = sources.env("VK_LOADER_LAYERS_ENABLE")) {
            for (const auto& layer : layers) {
                if (filter_matches(*enable, layer.name)) add(layer, add, 0);
            }
        }
    }
    for (const auto& name : application) add(*find_layer(layers, name), add, 0);
    return out;
}

std::vector<LayerExtension> layer_extensions(const std::vector<LayerManifest>& layers, const LayerManifest& layer,
                                             bool device) {
    std::vector<LayerExtension> out;
    const auto append = [&](const LayerManifest& source) {
        for (const auto& extension : device ? source.device_extensions : source.instance_extensions) {
            if (std::ranges::none_of(out, [&](const LayerExtension& e) { return e.name == extension.name; })) {
                out.push_back(extension);
            }
        }
    };
    if (!layer.is_meta()) {
        append(layer);
        return out;
    }
    for (const auto& component : layer.component_layers) {
        if (const LayerManifest* found = find_layer(layers, component, true)) append(*found);
    }
    return out;
}

namespace {

std::wstring widen(std::string_view text) {
    std::wstring out;
    for (usize i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        const usize extra = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
        u32 code = extra == 0 ? c : c & (0x3Fu >> extra);
        for (usize k = 1; k <= extra && i + k < text.size(); ++k) {
            code = (code << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3Fu);
        }
        out.push_back(static_cast<wchar_t>(code));
        i += extra + 1;
    }
    return out;
}

std::string narrow(std::wstring_view text) {
    std::string out;
    for (const wchar_t wc : text) {
        const auto code = static_cast<u32>(wc);
        if (code < 0x80) {
            out.push_back(static_cast<char>(code));
        } else if (code < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else if (code < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (code >> 18)));
            out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        }
    }
    return out;
}

} // namespace

void use_registry(DiscoverySources& sources, capsule::Registry& registry) {
    sources.registry_values = [&registry](bool machine, std::string_view key) {
        std::vector<RegistryEntry> out;
        const auto handle = registry.open_key(machine ? capsule::HKEY_LOCAL_MACHINE : capsule::HKEY_CURRENT_USER,
                                              widen(key), false);
        if (handle.is_err()) return out;
        if (const auto names = registry.enum_values(handle.value()); names.is_ok()) {
            for (const auto& name : names.value()) {
                const auto value = registry.query_value(handle.value(), name);
                if (value.is_err()) continue;
                RegistryEntry entry;
                entry.name = narrow(name);
                const capsule::RegValue& data = value.value();
                if (data.type == capsule::RegType::Dword) {
                    entry.is_dword = true;
                    entry.dword = std::get<u32>(data.data);
                } else if (data.type == capsule::RegType::Sz || data.type == capsule::RegType::ExpandSz) {
                    entry.strings.push_back(narrow(std::get<std::wstring>(data.data)));
                } else if (data.type == capsule::RegType::MultiSz) {
                    for (const auto& item : std::get<std::vector<std::wstring>>(data.data)) {
                        entry.strings.push_back(narrow(item));
                    }
                }
                out.push_back(std::move(entry));
            }
        }
        registry.close_key(handle.value());
        return out;
    };
    sources.machine_subkeys = [&registry](std::string_view key) {
        std::vector<std::string> out;
        const auto handle = registry.open_key(capsule::HKEY_LOCAL_MACHINE, widen(key), false);
        if (handle.is_err()) return out;
        if (const auto names = registry.enum_keys(handle.value()); names.is_ok()) {
            for (const auto& name : names.value()) out.push_back(narrow(name));
        }
        registry.close_key(handle.value());
        return out;
    };
}

bool known_instance_extension(std::string_view name) {
    static const std::set<std::string_view> names = {
#define VULKAN_INSTANCE_EXTENSION(n) #n,
#include "winapi/graphics/vulkan/command_dispatch.inc"
#undef VULKAN_INSTANCE_EXTENSION
    };
    return names.contains(name);
}

} // namespace vitreo::winapi::vulkan_layers
