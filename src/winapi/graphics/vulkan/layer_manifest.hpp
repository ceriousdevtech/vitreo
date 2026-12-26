// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file layer_manifest.hpp
/// @brief Vulkan layer discovery: JSON manifests, the Windows search locations,
/// the implicit-layer environment rules and the loader filter variables.
///
/// Contract: Khronos Vulkan-Loader docs LoaderLayerInterface.md ("Layer
/// Discovery", "Windows Layer Discovery", "Layer Filtering", "Layer Manifest
/// File Format", "Meta-layers", "Override Meta-Layer", "Pre-Instance
/// Functions"), LoaderApplicationInterface.md ("Implicit vs Explicit Layers",
/// "Forcing Layer Source Folders", "Forcing Layers to be Enabled",
/// "Overall Layer Ordering") and LoaderInterfaceArchitecture.md ("Filter
/// Environment Variable Behaviors", "Elevated Privilege Caveats"). What the
/// documents leave open was measured on Windows with the 1.3.280 loader by
/// tools/oracle_probe/vulkan_layer_probe.c (tests/oracle_data/
/// vulkan_layer_probe{32,64}.expected):
///   - a layer missing api_version, implementation_version or description,
///     an implicit layer without disable_environment, a "DEVICE" layer and a
///     file that is not JSON are skipped; an unknown file_format_version
///     (2.0.0) is accepted;
///   - enumeration lists implicit layers first, then explicit layers, each in
///     discovery order, every manifest's layers (duplicate names included);
///     an implicit layer is listed whether or not its enable_environment is
///     set; a layer disabled by VK_LOADER_LAYERS_DISABLE is not listed;
///   - a directory search lists its *.json files in NTFS (case-insensitive
///     name) order;
///   - api_version "1.3.5" reports specVersion VK_MAKE_API_VERSION(0,1,3,5).
/// The parser is Vitreo's own; no loader code is used.

#include <vitreo/common.hpp>

#include <functional>

namespace vitreo::capsule { class Registry; }
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::vulkan_layers {

// -----------------------------------------------------------------------------
// JSON
// -----------------------------------------------------------------------------

/// A parsed JSON value (RFC 8259). Object members keep their file order; a
/// lookup finds the first member of a name.
struct JsonValue {
    enum class Kind : u8 { Null, Bool, Number, String, Array, Object };
    Kind kind{Kind::Null};
    bool boolean{false};
    double number{0};
    std::string string;
    std::vector<JsonValue> array;
    std::vector<std::pair<std::string, JsonValue>> object;

    [[nodiscard]] const JsonValue* find(std::string_view key) const;
    [[nodiscard]] const std::string* find_string(std::string_view key) const;
};

/// Parses a whole JSON document (a leading UTF-8 byte-order mark is allowed);
/// nullopt when the text is not exactly one valid JSON value.
[[nodiscard]] std::optional<JsonValue> parse_json(std::string_view text);

// -----------------------------------------------------------------------------
// Manifests
// -----------------------------------------------------------------------------

struct LayerExtension {
    std::string name;
    u32 spec_version{0};
    /// Device extensions: the commands the extension adds ("entrypoints").
    std::vector<std::string> entrypoints;
};

struct LayerManifest {
    std::string name;
    /// The manifest file this layer came from (a guest path).
    std::string manifest_path;
    /// library_path resolved the way the loader opens it: an absolute path
    /// as written, a relative path joined to the manifest's directory, a bare
    /// file name as written. Empty for a meta layer.
    std::string library_path;
    u32 file_format_version{0};
    u32 api_version{0};
    u32 implementation_version{0};
    std::string description;
    bool implicit{false};
    std::vector<std::string> component_layers;  ///< meta layer when non-empty
    std::vector<LayerExtension> instance_extensions;
    std::vector<LayerExtension> device_extensions;
    std::vector<std::pair<std::string, std::string>> enable_environment;
    std::vector<std::pair<std::string, std::string>> disable_environment;
    /// "functions": Vulkan name -> exported name (interface-version renames).
    std::map<std::string, std::string> functions;
    /// "pre_instance_functions" (implicit layers, manifest 1.1.2+).
    std::map<std::string, std::string> pre_instance_functions;
    /// Override meta-layer members (VK_LAYER_LUNARG_override).
    std::vector<std::string> app_keys;
    std::vector<std::string> blacklisted_layers;
    std::vector<std::string> override_paths;
    /// Set by filtering: VK_LOADER_LAYERS_DISABLE matched it (and
    /// VK_LOADER_LAYERS_ALLOW did not).
    bool filter_disabled{false};

    [[nodiscard]] bool is_meta() const noexcept { return !component_layers.empty(); }
};

/// VK_MAKE_API_VERSION(0, major, minor, patch) of a "major.minor.patch"
/// string; missing parts read as 0.
[[nodiscard]] u32 parse_version(std::string_view text);

/// The layers one manifest file defines. A file that is not valid JSON, has no
/// file_format_version, or neither "layer" nor "layers" yields none; a layer
/// missing a required member is skipped. `process_bits` (32 or 64) drops a
/// layer whose library_arch names the other architecture.
[[nodiscard]] std::vector<LayerManifest> parse_manifest(std::string_view text, std::string_view manifest_path,
                                                        bool implicit, u32 process_bits);

// -----------------------------------------------------------------------------
// Discovery
// -----------------------------------------------------------------------------

/// One registry value as the discovery reads it.
struct RegistryEntry {
    std::string name;
    bool is_dword{false};
    u32 dword{0};
    /// REG_SZ (one) or REG_MULTI_SZ (several) data.
    std::vector<std::string> strings;
};

/// What discovery reads from the process, injected so tests can supply it.
struct DiscoverySources {
    /// Values of HKLM (`machine`) or HKCU `key`, in the process's registry
    /// view (a 32-bit process sees the WOW64 view), in enumeration order.
    std::function<std::vector<RegistryEntry>(bool machine, std::string_view key)> registry_values;
    /// Subkey names of an HKLM key.
    std::function<std::vector<std::string>(std::string_view key)> machine_subkeys;
    /// The process environment.
    std::function<std::optional<std::string>(std::string_view name)> env;
    std::function<std::optional<std::string>(std::string_view guest_path)> read_file;
    /// File names in a directory; nullopt when it is not a directory.
    std::function<std::optional<std::vector<std::string>>(std::string_view guest_dir)> list_directory;
    /// The process runs elevated (high integrity): the path variables and the
    /// HKCU locations are not used.
    bool elevated{false};
    u32 process_bits{64};
    /// GetModuleFileName(NULL): the override layer's app_keys compare with it.
    std::string executable_path;
};

/// Sets `registry_values` and `machine_subkeys` to read `registry` (the
/// capsule registry) in the process's view: a WOW64 process reads
/// HKLM\SOFTWARE\WOW6432Node\Khronos, and HKCU\Software is shared.
void use_registry(DiscoverySources& sources, capsule::Registry& registry);

/// Every layer the loader knows about: implicit layers, then explicit layers,
/// in discovery order, with VK_LOADER_LAYERS_DISABLE / _ALLOW applied
/// (filter_disabled). Meta layers whose components are not all present are
/// dropped. Reads the sources afresh on every call, as the loader does.
[[nodiscard]] std::vector<LayerManifest> discover_layers(const DiscoverySources& sources);

/// The first layer called `name` that the application may see (not
/// filter-disabled), or nullptr.
[[nodiscard]] const LayerManifest* find_layer(const std::vector<LayerManifest>& layers, std::string_view name,
                                              bool include_disabled = false);

/// An implicit layer's environment rules: enabled when every
/// enable_environment variable has its value (or there is none) and no
/// disable_environment variable is set to a non-empty value.
[[nodiscard]] bool implicit_layer_active(const LayerManifest& layer, const DiscoverySources& sources);

/// A comma-separated filter glob list (LoaderInterfaceArchitecture.md
/// "Filter Environment Variable Behaviors") matches `name`: "x*", "*x",
/// "*x*" or "x", compared case-insensitively.
[[nodiscard]] bool filter_matches(std::string_view filter_list, std::string_view name);

/// The layers vkCreateInstance activates, top (application side) first:
/// active implicit layers, then the environment-enabled ones
/// (VK_INSTANCE_LAYERS, VK_LOADER_LAYERS_ENABLE), then the application's,
/// each meta layer expanded to its components and every name after its
/// first occurrence dropped. `missing` receives the first application name
/// that names no available layer (VK_ERROR_LAYER_NOT_PRESENT).
[[nodiscard]] std::vector<LayerManifest> activate_layers(const std::vector<LayerManifest>& layers,
                                                         const std::vector<std::string>& application,
                                                         const DiscoverySources& sources,
                                                         std::optional<std::string>& missing);

/// A layer's instance (or device) extensions; a meta layer reports its
/// components' in component order, each name once.
[[nodiscard]] std::vector<LayerExtension> layer_extensions(const std::vector<LayerManifest>& layers,
                                                           const LayerManifest& layer, bool device);

/// The registry defines `name` as an instance extension (vk.xml): the loader
/// refuses to enable any other instance extension name.
[[nodiscard]] bool known_instance_extension(std::string_view name);

} // namespace vitreo::winapi::vulkan_layers
