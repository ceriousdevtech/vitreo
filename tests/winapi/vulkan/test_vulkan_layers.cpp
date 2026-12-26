/// @file test_vulkan_layers.cpp
/// @brief vulkan-1.dll as the Khronos loader: layer manifests, discovery,
/// enumeration, dispatchable handles and the instance/device call chains.
///
/// Expected values come from the Khronos Vulkan-Loader documents
/// (LoaderLayerInterface.md, LoaderApplicationInterface.md,
/// LoaderInterfaceArchitecture.md), the vk_layer.h / vulkan_core.h headers
/// (through the generated layer_layout.hpp) and the Windows loader as
/// tools/oracle_probe/vulkan_layer_probe.c measured it
/// (tests/oracle_data/vulkan_layer_probe{32,64}.expected); each test names
/// the fact it checks. The chain tests drive a synthetic layer written here
/// against the same interfaces a guest layer DLL uses: the fake guest_call
/// runs it, and runs vulkan-1.dll's thunks (exports and terminators) through
/// the real ThunkRegistry and Marshaler, following a trampoline's tail jump
/// the way the guest CPU would.

#include <gtest/gtest.h>

#include <capsule/registry/registry.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <graphics/metal/metal_device.hpp>
#include <vitreo/common.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/core/thunk_registry.hpp>
#include <winapi/graphics/vulkan/instance_layout.hpp>
#include <winapi/graphics/vulkan/layer_layout.hpp>
#include <winapi/graphics/vulkan/layer_manifest.hpp>
#include <winapi/graphics/vulkan/vulkan.hpp>

#include <algorithm>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
namespace vl = vitreo::winapi::vulkan_layers;
namespace ll = vitreo::winapi::vulkan_layer_layout;
namespace il = vitreo::winapi::vulkan_instance_layout;

namespace {

/// VK_MAKE_API_VERSION(variant, major, minor, patch) (vulkan_core.h).
constexpr u32 make_version(u32 major, u32 minor, u32 patch) { return (major << 22) | (minor << 12) | patch; }

// -----------------------------------------------------------------------------
// JSON
// -----------------------------------------------------------------------------

TEST(VulkanLayerJson, ParsesTheValueKindsAndKeepsMemberOrder) {
    const auto value = vl::parse_json(
        "\xEF\xBB\xBF { \"b\": [1, -2.5e1, true, false, null], \"a\": \"x\\n\\u00e9\\ud83d\\ude00\\\"\" }");
    ASSERT_TRUE(value);
    ASSERT_EQ(value->kind, vl::JsonValue::Kind::Object);
    ASSERT_EQ(value->object.size(), 2u);
    EXPECT_EQ(value->object[0].first, "b");
    const auto* array = value->find("b");
    ASSERT_TRUE(array);
    ASSERT_EQ(array->array.size(), 5u);
    EXPECT_EQ(array->array[1].number, -25.0);
    EXPECT_TRUE(array->array[2].boolean);
    EXPECT_EQ(array->array[4].kind, vl::JsonValue::Kind::Null);
    EXPECT_EQ(*value->find_string("a"), "x\n\xC3\xA9\xF0\x9F\x98\x80\"");
}

TEST(VulkanLayerJson, RejectsMalformedDocuments) {
    for (const char* text : {"", "{", "{\"a\": 1,}", "[1 2]", "{\"a\" 1}", "\"open", "{} {}", "01", "\"\\x\"",
                             "{ \"file_format_version\": \"1.0.0\", \"layer\": { not json"}) {
        EXPECT_FALSE(vl::parse_json(text)) << text;
    }
}

// -----------------------------------------------------------------------------
// Manifests (LoaderLayerInterface.md "Layer Manifest File Format")
// -----------------------------------------------------------------------------

constexpr const char* kFullManifest = R"({
  "file_format_version": "1.1.2",
  "layer": {
    "name": "VK_LAYER_TEST_full", "type": "GLOBAL", "library_path": "..\\bin\\full.dll",
    "api_version": "1.3.5", "implementation_version": "7", "description": "full layer",
    "functions": {"vkNegotiateLoaderLayerInterfaceVersion": "Full_Negotiate"},
    "instance_extensions": [{"name": "VK_EXT_debug_utils", "spec_version": "2"}],
    "device_extensions": [{"name": "VK_EXT_debug_marker", "spec_version": "4",
                           "entrypoints": ["vkCmdDebugMarkerBeginEXT", "vkCmdDebugMarkerEndEXT"]}],
    "enable_environment": {"FULL_ENABLE": "1"},
    "disable_environment": {"FULL_DISABLE": "1"},
    "pre_instance_functions": {"vkEnumerateInstanceVersion": "Full_Version"}
  }
})";

TEST(VulkanLayerManifest, ReadsEveryMember) {
    const auto layers = vl::parse_manifest(kFullManifest, "C:\\Layers\\manifests\\full.json", true, 64);
    ASSERT_EQ(layers.size(), 1u);
    const auto& layer = layers[0];
    EXPECT_EQ(layer.name, "VK_LAYER_TEST_full");
    // Relative to the manifest's directory (manifest "library_path").
    EXPECT_EQ(layer.library_path, "C:\\Layers\\manifests\\..\\bin\\full.dll");
    // Oracle: "1.3.5" is reported as specVersion 1.3.5, "7" as 7.
    EXPECT_EQ(layer.api_version, make_version(1, 3, 5));
    EXPECT_EQ(layer.implementation_version, 7u);
    EXPECT_EQ(layer.description, "full layer");
    EXPECT_EQ(layer.file_format_version, make_version(1, 1, 2));
    EXPECT_EQ(layer.functions.at("vkNegotiateLoaderLayerInterfaceVersion"), "Full_Negotiate");
    ASSERT_EQ(layer.instance_extensions.size(), 1u);
    EXPECT_EQ(layer.instance_extensions[0].spec_version, 2u);
    ASSERT_EQ(layer.device_extensions.size(), 1u);
    EXPECT_EQ(layer.device_extensions[0].entrypoints.size(), 2u);
    EXPECT_EQ(layer.enable_environment.size(), 1u);
    EXPECT_EQ(layer.disable_environment.size(), 1u);
    EXPECT_EQ(layer.pre_instance_functions.at("vkEnumerateInstanceVersion"), "Full_Version");
}

TEST(VulkanLayerManifest, LibraryPathForms) {
    const auto with = [](const char* path) {
        return std::string(R"({"file_format_version": "1.0.0", "layer": {"name": "L", "type": "INSTANCE",
            "api_version": "1.0.0", "implementation_version": "1", "description": "d", "library_path": ")") +
               path + "\"}}";
    };
    // Absolute: as written; a bare file name: the DLL search decides.
    EXPECT_EQ(vl::parse_manifest(with("D:\\\\x\\\\a.dll"), "C:\\m\\l.json", false, 64)[0].library_path, "D:\\x\\a.dll");
    EXPECT_EQ(vl::parse_manifest(with("a.dll"), "C:\\m\\l.json", false, 64)[0].library_path, "a.dll");
    EXPECT_EQ(vl::parse_manifest(with("./a.dll"), "C:\\m\\l.json", false, 64)[0].library_path, "C:\\m\\.\\a.dll");
}

TEST(VulkanLayerManifest, LayersArrayAndSkippedLayers) {
    // Oracle: a layer without api_version, implementation_version or
    // description is skipped, as is a "DEVICE" layer; file_format_version
    // 2.0.0 is accepted.
    const auto layers = vl::parse_manifest(R"({"file_format_version": "2.0.0", "layers": [
        {"name": "ok", "type": "INSTANCE", "library_path": "a.dll", "api_version": "1.0.0",
         "implementation_version": "1", "description": "d"},
        {"name": "noapi", "type": "INSTANCE", "library_path": "a.dll", "implementation_version": "1",
         "description": "d"},
        {"name": "noimpl", "type": "INSTANCE", "library_path": "a.dll", "api_version": "1.0.0", "description": "d"},
        {"name": "nodesc", "type": "INSTANCE", "library_path": "a.dll", "api_version": "1.0.0",
         "implementation_version": "1"},
        {"name": "device", "type": "DEVICE", "library_path": "a.dll", "api_version": "1.0.0",
         "implementation_version": "1", "description": "d"},
        {"name": "nolib", "type": "INSTANCE", "api_version": "1.0.0", "implementation_version": "1",
         "description": "d"},
        {"name": "arch", "type": "INSTANCE", "library_path": "a.dll", "library_arch": "32",
         "api_version": "1.0.0", "implementation_version": "1", "description": "d"}
    ]})", "C:\\m.json", false, 64);
    ASSERT_EQ(layers.size(), 1u);
    EXPECT_EQ(layers[0].name, "ok");
    EXPECT_TRUE(vl::parse_manifest("{\"layer\": {}}", "C:\\m.json", false, 64).empty()) << "no file_format_version";
}

TEST(VulkanLayerManifest, ImplicitLayersNeedDisableEnvironment) {
    // Oracle: an implicit layer without disable_environment is skipped.
    const char* text = R"({"file_format_version": "1.0.0", "layer": {"name": "n", "type": "GLOBAL",
        "library_path": "a.dll", "api_version": "1.0.0", "implementation_version": "1", "description": "d"}})";
    EXPECT_TRUE(vl::parse_manifest(text, "C:\\m.json", true, 64).empty());
    EXPECT_EQ(vl::parse_manifest(text, "C:\\m.json", false, 64).size(), 1u);
}

TEST(VulkanLayerManifest, PreInstanceFunctionsNeedImplicitAndVersion112) {
    std::string text = kFullManifest;
    EXPECT_TRUE(vl::parse_manifest(text, "C:\\m.json", false, 64)[0].pre_instance_functions.empty());
    text.replace(text.find("1.1.2"), 5, "1.1.1");
    EXPECT_TRUE(vl::parse_manifest(text, "C:\\m.json", true, 64)[0].pre_instance_functions.empty());
}

TEST(VulkanLayerManifest, MetaLayerHasComponentsAndNoLibrary) {
    const auto layers = vl::parse_manifest(R"({"file_format_version": "1.1.1", "layer": {"name": "meta",
        "type": "GLOBAL", "api_version": "1.2.0", "implementation_version": "1", "description": "d",
        "component_layers": ["b", "a"]}})", "C:\\m.json", false, 64);
    ASSERT_EQ(layers.size(), 1u);
    EXPECT_TRUE(layers[0].is_meta());
    EXPECT_TRUE(layers[0].library_path.empty());
    EXPECT_EQ(layers[0].component_layers, (std::vector<std::string>{"b", "a"}));
}

// -----------------------------------------------------------------------------
// Discovery and activation
// -----------------------------------------------------------------------------

std::string layer_json(const std::string& name, bool implicit, const std::string& extra = {}) {
    return R"({"file_format_version": "1.1.2", "layer": {"name": ")" + name +
           R"(", "type": "INSTANCE", "library_path": ")" + name + R"(.dll", "api_version": "1.0.0",
        "implementation_version": "1", "description": "d")" +
           (implicit ? std::string(R"(, "disable_environment": {"DISABLE_)") + name + R"(": "1"})" : "") + extra +
           "}}";
}

struct FakeSystem {
    std::map<std::string, std::string> files;               // path -> text
    std::map<std::string, std::vector<std::string>> dirs;   // dir -> names
    std::map<std::string, std::vector<vl::RegistryEntry>> hklm, hkcu;
    std::map<std::string, std::string> env;
    std::vector<std::string> reads;

    vl::DiscoverySources sources(bool elevated = false) {
        vl::DiscoverySources s;
        s.registry_values = [this](bool machine, std::string_view key) {
            auto& hive = machine ? hklm : hkcu;
            const auto it = hive.find(std::string(key));
            return it == hive.end() ? std::vector<vl::RegistryEntry>{} : it->second;
        };
        s.machine_subkeys = [this](std::string_view key) {
            std::vector<std::string> out;
            const std::string prefix = std::string(key) + "\\";
            for (const auto& [path, values] : hklm) {
                if (path.rfind(prefix, 0) == 0 && path.find('\\', prefix.size()) == std::string::npos) {
                    out.push_back(path.substr(prefix.size()));
                }
            }
            return out;
        };
        s.env = [this](std::string_view name) -> std::optional<std::string> {
            const auto it = env.find(std::string(name));
            if (it == env.end()) return std::nullopt;
            return it->second;
        };
        s.read_file = [this](std::string_view path) -> std::optional<std::string> {
            reads.emplace_back(path);
            const auto it = files.find(std::string(path));
            if (it == files.end()) return std::nullopt;
            return it->second;
        };
        s.list_directory = [this](std::string_view path) -> std::optional<std::vector<std::string>> {
            const auto it = dirs.find(std::string(path));
            if (it == dirs.end()) return std::nullopt;
            return it->second;
        };
        s.elevated = elevated;
        return s;
    }
    void manifest(const std::string& path, const std::string& text) { files[path] = text; }
    static vl::RegistryEntry dword(const std::string& name, u32 value) {
        vl::RegistryEntry e;
        e.name = name;
        e.is_dword = true;
        e.dword = value;
        return e;
    }
};

std::vector<std::string> names(const std::vector<vl::LayerManifest>& layers) {
    std::vector<std::string> out;
    for (const auto& layer : layers) out.push_back(layer.name);
    return out;
}

constexpr const char* kImplicitKey = "SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers";
constexpr const char* kExplicitKey = "SOFTWARE\\Khronos\\Vulkan\\ExplicitLayers";

TEST(VulkanLayerDiscovery, RegistryLocationsAndOrder) {
    FakeSystem system;
    system.manifest("C:\\a.json", layer_json("A", false));
    system.manifest("C:\\b.json", layer_json("B", false));
    system.manifest("C:\\c.json", layer_json("C", false));
    system.manifest("C:\\i.json", layer_json("I", true));
    system.manifest("C:\\j.json", layer_json("J", true));
    // "For each value ... which has DWORD data set to 0, the loader opens the
    // JSON manifest file specified by the name of the value."
    system.hklm[kExplicitKey] = {FakeSystem::dword("C:\\b.json", 0), FakeSystem::dword("C:\\c.json", 1)};
    system.hkcu[kExplicitKey] = {FakeSystem::dword("C:\\a.json", 0)};
    system.hklm[kImplicitKey] = {FakeSystem::dword("C:\\j.json", 0)};
    system.hkcu[kImplicitKey] = {FakeSystem::dword("C:\\i.json", 0)};
    // Oracle: implicit layers enumerate before explicit layers.
    EXPECT_EQ(names(vl::discover_layers(system.sources())), (std::vector<std::string>{"J", "I", "B", "A"}));
    // "the HKEY_CURRENT_USER locations will only be searched if an application
    // is not being executed with administrative privileges".
    EXPECT_EQ(names(vl::discover_layers(system.sources(true))), (std::vector<std::string>{"J", "B"}));
}

TEST(VulkanLayerDiscovery, DisplayAdapterAndSoftwareComponentKeys) {
    FakeSystem system;
    system.manifest("C:\\drv.json", layer_json("DRV", false));
    system.manifest("C:\\drv32.json", layer_json("DRV32", false));
    vl::RegistryEntry value;
    value.name = "VulkanExplicitLayers";
    value.strings = {"C:\\drv.json"};
    vl::RegistryEntry wow = value;
    wow.name = "VulkanExplicitLayersWow";
    wow.strings = {"C:\\drv32.json"};
    system.hklm["SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0000"] = {value,
                                                                                                             wow};
    auto sources = system.sources();
    EXPECT_EQ(names(vl::discover_layers(sources)), std::vector<std::string>{"DRV"});
    sources.process_bits = 32;
    EXPECT_EQ(names(vl::discover_layers(sources)), std::vector<std::string>{"DRV32"});
}

TEST(VulkanLayerDiscovery, PathVariables) {
    FakeSystem system;
    system.manifest("C:\\reg.json", layer_json("REG", false));
    system.hklm[kExplicitKey] = {FakeSystem::dword("C:\\reg.json", 0)};
    system.dirs["C:\\dir"] = {"b.json", "A.JSON", "notes.txt"};
    system.manifest("C:\\dir\\b.json", layer_json("B", false));
    system.manifest("C:\\dir\\A.JSON", layer_json("A", false));
    system.manifest("C:\\add.json", layer_json("ADD", false));
    system.dirs["C:\\imp"] = {"i.json"};
    system.manifest("C:\\imp\\i.json", layer_json("I", true));
    // VK_LAYER_PATH replaces the explicit registry locations; a directory
    // lists its *.json files in NTFS (case-insensitive) order (oracle).
    system.env["VK_LAYER_PATH"] = "C:\\dir";
    EXPECT_EQ(names(vl::discover_layers(system.sources())), (std::vector<std::string>{"A", "B"}));
    // VK_ADD_LAYER_PATH entries come first; a file entry is one manifest.
    system.env.erase("VK_LAYER_PATH");
    system.env["VK_ADD_LAYER_PATH"] = "C:\\add.json;C:\\dir";
    EXPECT_EQ(names(vl::discover_layers(system.sources())), (std::vector<std::string>{"ADD", "A", "B", "REG"}));
    system.env["VK_IMPLICIT_LAYER_PATH"] = "C:\\imp";
    EXPECT_EQ(names(vl::discover_layers(system.sources())), (std::vector<std::string>{"I", "ADD", "A", "B", "REG"}));
    // Ignored when elevated (LoaderInterfaceArchitecture.md "Elevated
    // Privilege Caveats").
    EXPECT_EQ(names(vl::discover_layers(system.sources(true))), std::vector<std::string>{"REG"});
}

TEST(VulkanLayerDiscovery, DisableAllowFilters) {
    FakeSystem system;
    system.manifest("C:\\a.json", layer_json("VK_LAYER_X_alpha", false));
    system.manifest("C:\\i.json", layer_json("VK_LAYER_X_implicit", true));
    system.hkcu[kExplicitKey] = {FakeSystem::dword("C:\\a.json", 0)};
    system.hkcu[kImplicitKey] = {FakeSystem::dword("C:\\i.json", 0)};
    const auto disabled = [&](const char* filter, const char* allow = nullptr) {
        system.env["VK_LOADER_LAYERS_DISABLE"] = filter;
        if (allow) system.env["VK_LOADER_LAYERS_ALLOW"] = allow;
        else system.env.erase("VK_LOADER_LAYERS_ALLOW");
        std::vector<std::string> out;
        for (const auto& layer : vl::discover_layers(system.sources())) {
            if (layer.filter_disabled) out.push_back(layer.name);
        }
        return out;
    };
    EXPECT_EQ(disabled("~implicit~"), std::vector<std::string>{"VK_LAYER_X_implicit"});
    EXPECT_EQ(disabled("~explicit~"), std::vector<std::string>{"VK_LAYER_X_alpha"});
    EXPECT_EQ(disabled("~all~").size(), 2u);
    // Globs are case-insensitive whole names, prefixes, suffixes, substrings.
    EXPECT_EQ(disabled("VK_LAYER_x_ALPHA"), std::vector<std::string>{"VK_LAYER_X_alpha"});
    EXPECT_EQ(disabled("*alpha"), std::vector<std::string>{"VK_LAYER_X_alpha"});
    EXPECT_EQ(disabled("vk_layer_x*").size(), 2u);
    EXPECT_EQ(disabled("*_x_*").size(), 2u);
    EXPECT_TRUE(disabled("VK_LAYER_X").empty());
    EXPECT_EQ(disabled("~all~", "*implicit"), std::vector<std::string>{"VK_LAYER_X_alpha"});
}

TEST(VulkanLayerDiscovery, MetaLayerNeedsEveryComponent) {
    FakeSystem system;
    system.manifest("C:\\a.json", layer_json("A", false));
    system.manifest("C:\\m.json", R"({"file_format_version": "1.1.1", "layer": {"name": "META", "type": "GLOBAL",
        "api_version": "1.2.0", "implementation_version": "1", "description": "d", "component_layers": ["A"]}})");
    system.manifest("C:\\n.json", R"({"file_format_version": "1.1.1", "layer": {"name": "BROKEN", "type": "GLOBAL",
        "api_version": "1.2.0", "implementation_version": "1", "description": "d", "component_layers": ["A", "Z"]}})");
    system.hkcu[kExplicitKey] = {FakeSystem::dword("C:\\a.json", 0), FakeSystem::dword("C:\\m.json", 0),
                                 FakeSystem::dword("C:\\n.json", 0)};
    EXPECT_EQ(names(vl::discover_layers(system.sources())), (std::vector<std::string>{"A", "META"}));
}

TEST(VulkanLayerDiscovery, WowProcessReadsTheThirtyTwoBitView) {
    // A 32-bit process scans HKLM\SOFTWARE\WOW6432Node\Khronos (Windows Layer
    // Discovery); HKCU\Software is shared (oracle: the x86 probe found its
    // HKCU\SOFTWARE\Khronos value).
    capsule::Registry registry;
    const auto set = [&](capsule::RegHandle root, const wchar_t* key, const wchar_t* name) {
        const auto handle = registry.open_key(root, key, true, capsule::RegView::Native64);
        ASSERT_TRUE(handle.is_ok());
        capsule::RegValue value;
        value.type = capsule::RegType::Dword;
        value.data = u32{0};
        ASSERT_TRUE(registry.set_value(handle.value(), name, value).is_ok());
        registry.close_key(handle.value());
    };
    set(capsule::HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\Vulkan\\ExplicitLayers", L"C:\\native.json");
    set(capsule::HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Khronos\\Vulkan\\ExplicitLayers", L"C:\\wow.json");
    set(capsule::HKEY_CURRENT_USER, L"SOFTWARE\\Khronos\\Vulkan\\ExplicitLayers", L"C:\\user.json");
    FakeSystem system;
    system.manifest("C:\\native.json", layer_json("NATIVE", false));
    system.manifest("C:\\wow.json", layer_json("WOW", false));
    system.manifest("C:\\user.json", layer_json("USER", false));
    auto sources = system.sources();
    vl::use_registry(sources, registry);
    EXPECT_EQ(names(vl::discover_layers(sources)), (std::vector<std::string>{"NATIVE", "USER"}));
    registry.set_wow64_process(true);
    sources.process_bits = 32;
    EXPECT_EQ(names(vl::discover_layers(sources)), (std::vector<std::string>{"WOW", "USER"}));
}

struct ActivationFixture : ::testing::Test {
    FakeSystem system;
    void SetUp() override {
        system.manifest("C:\\a.json", layer_json("A", false));
        system.manifest("C:\\b.json", layer_json("B", false));
        system.manifest("C:\\v.json", layer_json("V", false));
        system.manifest("C:\\dup.json", layer_json("B", false, R"(, "x": 1)"));
        system.manifest("C:\\m.json", R"({"file_format_version": "1.1.1", "layer": {"name": "META",
            "type": "GLOBAL", "api_version": "1.2.0", "implementation_version": "1", "description": "d",
            "component_layers": ["B", "A"]}})");
        system.manifest("C:\\i.json", layer_json("I", true, R"(, "enable_environment": {"I_ENABLE": "1"})"));
        system.hkcu[kImplicitKey] = {FakeSystem::dword("C:\\i.json", 0)};
        system.hkcu[kExplicitKey] = {FakeSystem::dword("C:\\a.json", 0), FakeSystem::dword("C:\\b.json", 0),
                                     FakeSystem::dword("C:\\dup.json", 0), FakeSystem::dword("C:\\m.json", 0),
                                     FakeSystem::dword("C:\\v.json", 0)};
    }
    std::vector<std::string> activate(std::vector<std::string> app, std::optional<std::string>* missing = nullptr) {
        const auto sources = system.sources();
        std::optional<std::string> absent;
        auto out = vl::activate_layers(vl::discover_layers(sources), app, sources, absent);
        if (missing) *missing = absent;
        return names(out);
    }
};

TEST_F(ActivationFixture, OrderIsImplicitThenEnvironmentThenApplication) {
    EXPECT_EQ(activate({"A", "B"}), (std::vector<std::string>{"A", "B"}));
    system.env["I_ENABLE"] = "1";
    // Oracle S5 (a,b): I, A, B. S6 (VK_INSTANCE_LAYERS=b, app a): I, B, A.
    EXPECT_EQ(activate({"A", "B"}), (std::vector<std::string>{"I", "A", "B"}));
    system.env["VK_INSTANCE_LAYERS"] = "B";
    EXPECT_EQ(activate({"A"}), (std::vector<std::string>{"I", "B", "A"}));
    system.env.erase("VK_INSTANCE_LAYERS");
    // Oracle S7 (VK_LOADER_LAYERS_ENABLE=*probe_V1, app a): I, V, A.
    system.env["VK_LOADER_LAYERS_ENABLE"] = "*v";
    EXPECT_EQ(activate({"A"}), (std::vector<std::string>{"I", "V", "A"}));
}

TEST_F(ActivationFixture, ImplicitEnvironmentRules) {
    // Oracle S10: enable value must match ("0" is not "1"); a set disable
    // variable wins.
    system.env["I_ENABLE"] = "0";
    EXPECT_TRUE(activate({}).empty());
    system.env["I_ENABLE"] = "1";
    EXPECT_EQ(activate({}), std::vector<std::string>{"I"});
    system.env["DISABLE_I"] = "1";
    EXPECT_TRUE(activate({}).empty());
    // VK_LOADER_LAYERS_ENABLE ignores the layer's own context.
    system.env.erase("I_ENABLE");
    system.env.erase("DISABLE_I");
    system.env["VK_LOADER_LAYERS_ENABLE"] = "I";
    EXPECT_EQ(activate({}), std::vector<std::string>{"I"});
}

TEST_F(ActivationFixture, MetaLayersAndDuplicates) {
    // Oracle S9: meta (B then A) -> B, A; "a then meta" -> A, B; S4: a layer
    // named twice is loaded once. The first manifest of a duplicate name wins.
    EXPECT_EQ(activate({"META"}), (std::vector<std::string>{"B", "A"}));
    EXPECT_EQ(activate({"A", "META"}), (std::vector<std::string>{"A", "B"}));
    EXPECT_EQ(activate({"A", "A"}), std::vector<std::string>{"A"});
    const auto sources = system.sources();
    std::optional<std::string> missing;
    const auto activated = vl::activate_layers(vl::discover_layers(sources), {"B"}, sources, missing);
    ASSERT_EQ(activated.size(), 1u);
    EXPECT_EQ(activated[0].manifest_path, "C:\\b.json");
}

TEST_F(ActivationFixture, UnavailableApplicationLayer) {
    std::optional<std::string> missing;
    EXPECT_TRUE(activate({"A", "NOPE"}, &missing).empty());
    EXPECT_EQ(missing, "NOPE");
    // Oracle S8: a layer VK_LOADER_LAYERS_DISABLE matched is not present.
    system.env["VK_LOADER_LAYERS_DISABLE"] = "a";
    EXPECT_TRUE(activate({"A"}, &missing).empty());
    EXPECT_EQ(missing, "A");
}

TEST(VulkanLayerExtensions, KnownInstanceExtensionNamesComeFromTheRegistry) {
    EXPECT_TRUE(vl::known_instance_extension("VK_KHR_surface"));
    EXPECT_TRUE(vl::known_instance_extension("VK_EXT_validation_features"));
    EXPECT_FALSE(vl::known_instance_extension("VK_KHR_swapchain")) << "a device extension";
    EXPECT_FALSE(vl::known_instance_extension("VK_VITREO_probe_instance_a"));
}

// -----------------------------------------------------------------------------
// The loader in vulkan-1.dll: enumeration, handles and call chains
// -----------------------------------------------------------------------------

constexpr GuestAddr kStackBase = 0x00100000;
constexpr usize kStackSize = 0x40000;
constexpr GuestAddr kDataBase = 0x00200000;
constexpr usize kDataSize = 0x40000;
constexpr GuestAddr kThunkBase = 0x70000000;
constexpr GuestAddr kFakeBase = 0x6F000000;  ///< the synthetic layer's "code"
constexpr GuestAddr kLayerModule = 0x6E000000;
constexpr const char* kLayerName = "VK_LAYER_TEST_synthetic";
constexpr const char* kManifestPath = "C:\\Layers\\synthetic.json";

class LoaderTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        wide_ = GetParam();
        ASSERT_TRUE(memory_.map_region(kStackBase, kStackSize, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(kDataBase, kDataSize, MemoryProtection::ReadWrite).is_ok());
        if (wide_) cpu_.init_long_mode();
        else cpu_.init_protected_mode();
        mgr_.set_memory(&memory_);
        mgr_.set_backend(::vitreo::graphics::MetalDevice::instance());
        ASSERT_TRUE(registry_.register_dll("vulkan-1.dll", create_vulkan_thunks(mgr_)).is_ok());
        mgr_.set_thunk_registry(&registry_);
        VulkanManager::LayerServices services;
        services.discovery = system_.sources();
        services.load_library = [this](std::string_view path, u32 flags) -> GuestAddr {
            loads_.emplace_back(path);
            // LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
            // (libloaderapi.h): the measured dependency search.
            EXPECT_EQ(flags, 0x00001100u);
            return path == "C:\\Layers\\synthetic.dll" ? kLayerModule : 0;
        };
        services.get_proc_address = [this](GuestAddr module, std::string_view name) -> GuestAddr {
            if (module != kLayerModule) return 0;
            if (name == "vkNegotiateLoaderLayerInterfaceVersion") return fake("negotiate");
            if (name == "PreVersion") return fake("pre_version");
            return 0;
        };
        services.free_library = [this](GuestAddr module) { frees_.push_back(module); };
        services.guest_call = [this](GuestAddr function, const u64* args, usize count, bool wide) {
            EXPECT_EQ(wide, wide_);
            return call(function, std::vector<u64>(args, args + count));
        };
        mgr_.set_layer_services(std::move(services));
        build_layer();
    }

    // -- guest memory helpers --
    GuestAddr alloc(usize bytes) {
        const GuestAddr at = data_next_;
        data_next_ += (bytes + 15) & ~usize{15};
        return at;
    }
    GuestAddr text(const std::string& s) {
        const GuestAddr at = alloc(s.size() + 1);
        (void)memory_.write_bytes(at, reinterpret_cast<const Byte*>(s.c_str()), s.size() + 1);
        return at;
    }
    u64 ptr(GuestAddr at) {
        return wide_ ? memory_.read_u64(at).value_or(0) : memory_.read_u32(at).value_or(0);
    }
    void put(GuestAddr at, u64 value) {
        if (wide_) (void)memory_.write_u64(at, value);
        else (void)memory_.write_u32(at, static_cast<u32>(value));
    }
    u32 word(GuestAddr at) { return memory_.read_u32(at).value_or(0xFFFFFFFF); }
    std::string read_text(GuestAddr at) {
        std::string out;
        for (char c; (c = static_cast<char>(memory_.read_u8(at++).value_or(0))) != 0;) out.push_back(c);
        return out;
    }
    usize ps() const { return wide_ ? 8 : 4; }

    // -- the synthetic layer's functions --
    GuestAddr fake(const std::string& name) {
        if (const auto it = fake_addresses_.find(name); it != fake_addresses_.end()) return it->second;
        const GuestAddr at = kFakeBase + 0x10 * static_cast<GuestAddr>(fake_addresses_.size());
        fake_addresses_[name] = at;
        return at;
    }
    void define(const std::string& name, std::function<u64(const std::vector<u64>&)> body) {
        fakes_[fake(name)] = std::move(body);
    }

    /// Runs guest code at `function`: a synthetic layer function, or a
    /// vulkan-1.dll thunk called with a real guest frame. A trampoline that
    /// tail-jumps (thunk_control_transfer) continues at its target with the
    /// same arguments, as the CPU would.
    u64 call(GuestAddr function, const std::vector<u64>& args) {
        if (const auto it = fakes_.find(function); it != fakes_.end()) return it->second(args);
        const auto handler = registry_.resolve_handler(function);
        if (handler.is_err()) {
            ADD_FAILURE() << "call to unknown guest address 0x" << std::hex << function;
            return 0;
        }
        const cpu::CpuState saved = cpu_;
        ++depth_;
        const GuestAddr frame = kStackBase + kStackSize - 0x1000 * depth_;
        cpu_.set_sp(frame);
        cpu_.thunk_control_transfer = false;
        if (wide_) {
            u64* registers[] = {&cpu_.gpr.rcx, &cpu_.gpr.rdx, &cpu_.gpr.r8, &cpu_.gpr.r9};
            for (usize i = 0; i < args.size(); ++i) {
                if (i < 4) *registers[i] = args[i];
                else (void)memory_.write_u64(frame + 0x28 + (i - 4) * 8, args[i]);
            }
        } else {
            (void)memory_.write_u32(frame, 0xDEADBEEF);
            for (usize i = 0; i < args.size(); ++i) {
                (void)memory_.write_u32(frame + 4 + static_cast<GuestAddr>(i) * 4, static_cast<u32>(args[i]));
            }
        }
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        (*handler.value())(m);
        const bool jumped = cpu_.thunk_control_transfer;
        const GuestAddr target = static_cast<GuestAddr>(cpu_.rip);
        const u64 result = cpu_.gpr.rax;
        cpu_ = saved;
        --depth_;
        if (jumped) {
            jumps_.push_back(target);
            return call(target, args);
        }
        return wide_ ? result : (result & 0xFFFFFFFFu);
    }
    u64 call_export(const std::string& name, const std::vector<u64>& args) {
        const auto address = registry_.get_thunk_address("vulkan-1.dll", name);
        EXPECT_TRUE(address.is_ok()) << name;
        return call(address.value_or(0), args);
    }
    i32 result(u64 value) { return static_cast<i32>(static_cast<u32>(value)); }

    void build_layer();
    GuestAddr create_instance(const std::vector<std::string>& layers, std::vector<u32>* nodes_out = nullptr);

    bool wide_{true};
    GuestMemory memory_;
    cpu::CpuState cpu_;
    VulkanManager mgr_;
    ThunkRegistry registry_{kThunkBase};
    FakeSystem system_;
    std::map<std::string, GuestAddr> fake_addresses_;
    std::map<GuestAddr, std::function<u64(const std::vector<u64>&)>> fakes_;
    std::vector<std::string> loads_, log_;
    std::vector<GuestAddr> frees_, jumps_;
    GuestAddr data_next_{kDataBase};
    int depth_{0};
    // What the synthetic layer saw.
    u64 next_gipa_{0}, next_gdpa_{0}, set_instance_data_{0}, set_device_data_{0};
    u64 instance_{0}, device_{0};
    std::vector<u32> instance_nodes_, device_nodes_;
    int instance_links_{0}, device_links_{0};
    bool prefilled_{false};
};

void LoaderTest::build_layer() {
    system_.manifest(kManifestPath, std::string(R"({"file_format_version": "1.1.2", "layer": {"name": ")") +
        kLayerName + R"(", "type": "GLOBAL", "library_path": "synthetic.dll", "api_version": "1.2.0",
        "implementation_version": "5", "description": "synthetic layer",
        "instance_extensions": [{"name": "VK_EXT_validation_features", "spec_version": "6"}],
        "device_extensions": [{"name": "VK_TEST_layer_device", "spec_version": "2",
                               "entrypoints": ["vkTestLayerCommand"]}]}})");
    // library_path "synthetic.dll" has no separator: rewrite to an absolute
    // path so the fake loader finds it (the relative rule is tested above).
    system_.files[kManifestPath].replace(system_.files[kManifestPath].find("synthetic.dll"), 13,
                                         "C:\\\\Layers\\\\synthetic.dll");
    system_.hkcu[kExplicitKey] = {FakeSystem::dword(kManifestPath, 0)};

    define("negotiate", [this](const std::vector<u64>& a) -> u64 {
        const GuestAddr s = static_cast<GuestAddr>(a[0]);
        log_.push_back("negotiate");
        // LoaderLayerInterface.md "Layer Version Negotiation": sType
        // LAYER_NEGOTIATE_INTERFACE_STRUCT, pNext NULL, the loader's version.
        EXPECT_EQ(word(s + ll::NegotiateLayerInterface_sType(wide_)), ll::negotiate_interface_struct);
        EXPECT_EQ(ptr(s + ll::NegotiateLayerInterface_pNext(wide_)), 0u);
        EXPECT_EQ(word(s + ll::NegotiateLayerInterface_loaderLayerInterfaceVersion(wide_)), 2u);
        put(s + ll::NegotiateLayerInterface_pfnGetInstanceProcAddr(wide_), fake("gipa"));
        put(s + ll::NegotiateLayerInterface_pfnGetDeviceProcAddr(wide_), fake("gdpa"));
        put(s + ll::NegotiateLayerInterface_pfnGetPhysicalDeviceProcAddr(wide_), 0);
        return VK_SUCCESS;
    });
    const auto own = [this](const std::string& name) -> GuestAddr {
        for (const char* intercepted : {"vkCreateInstance", "vkDestroyInstance", "vkEnumeratePhysicalDevices",
                                        "vkCreateDevice", "vkDestroyDevice", "vkDeviceWaitIdle",
                                        "vkGetDeviceQueue", "vkGetInstanceProcAddr", "vkGetDeviceProcAddr"}) {
            if (name == intercepted) return fake(name);
        }
        if (name == "vkLayerOnlyCommand") return fake(name);
        return 0;
    };
    define("gipa", [this, own](const std::vector<u64>& a) -> u64 {
        const std::string name = read_text(static_cast<GuestAddr>(a[1]));
        if (const GuestAddr mine = own(name)) return mine;
        return a[0] && next_gipa_ ? call(static_cast<GuestAddr>(next_gipa_), a) : 0;
    });
    define("gdpa", [this, own](const std::vector<u64>& a) -> u64 {
        const std::string name = read_text(static_cast<GuestAddr>(a[1]));
        if (name == "vkTestLayerCommand") return fake("vkTestLayerCommand");
        if (const GuestAddr mine = own(name); mine && name != "vkCreateInstance" && name != "vkCreateDevice" &&
                                              name != "vkEnumeratePhysicalDevices" && name != "vkDestroyInstance") {
            return mine;
        }
        return next_gdpa_ ? call(static_cast<GuestAddr>(next_gdpa_), a) : 0;
    });
    define("vkGetInstanceProcAddr", fakes_[fake("gipa")]);
    define("vkGetDeviceProcAddr", fakes_[fake("gdpa")]);
    define("vkLayerOnlyCommand", [](const std::vector<u64>&) -> u64 { return 0; });
    define("vkTestLayerCommand", [this](const std::vector<u64>&) -> u64 {
        log_.push_back("TestLayerCommand");
        return 77;
    });
    define("vkCreateInstance", [this](const std::vector<u64>& a) -> u64 {
        const GuestAddr info = static_cast<GuestAddr>(a[0]);
        const GuestAddr out = static_cast<GuestAddr>(a[2]);
        log_.push_back("CreateInstance");
        prefilled_ = ptr(out) != 0;
        const u64 before = ptr(out);
        GuestAddr link_node = 0;
        instance_nodes_.clear();
        for (GuestAddr node = static_cast<GuestAddr>(ptr(info + ll::InstanceCreateInfo_pNext(wide_))); node;
             node = static_cast<GuestAddr>(ptr(node + ll::LayerInstanceCreateInfo_pNext(wide_)))) {
            const u32 type = word(node);
            if (type != ll::loader_instance_create_info_type) {
                instance_nodes_.push_back(type);
                continue;
            }
            const u32 function = word(node + ll::LayerInstanceCreateInfo_function(wide_));
            instance_nodes_.push_back(function);
            if (function == ll::layer_link_info && !link_node) link_node = node;
            if (function == ll::loader_data_callback) {
                set_instance_data_ = ptr(node + ll::LayerInstanceCreateInfo_u_pfnSetInstanceLoaderData(wide_));
            }
        }
        if (!link_node) return static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED);
        const GuestAddr link = static_cast<GuestAddr>(ptr(link_node + ll::LayerInstanceCreateInfo_u_pLayerInfo(wide_)));
        instance_links_ = 0;
        for (GuestAddr l = link; l; l = static_cast<GuestAddr>(ptr(l + ll::LayerInstanceLink_pNext(wide_)))) {
            ++instance_links_;
        }
        next_gipa_ = ptr(link + ll::LayerInstanceLink_pfnNextGetInstanceProcAddr(wide_));
        EXPECT_NE(ptr(link + ll::LayerInstanceLink_pfnNextGetPhysicalDeviceProcAddr(wide_)), 0u);
        const u64 create = call(static_cast<GuestAddr>(next_gipa_), {0, text("vkCreateInstance")});
        EXPECT_NE(create, 0u);
        // Measured: the terminator answers these for a NULL instance.
        EXPECT_NE(call(static_cast<GuestAddr>(next_gipa_), {0, text("vkGetInstanceProcAddr")}), 0u);
        EXPECT_EQ(call(static_cast<GuestAddr>(next_gipa_), {0, text("vkEnumerateInstanceExtensionProperties")}), 0u);
        EXPECT_EQ(call(static_cast<GuestAddr>(next_gipa_), {0, text("vkDestroyInstance")}), 0u);
        put(link_node + ll::LayerInstanceCreateInfo_u_pLayerInfo(wide_), ptr(link + ll::LayerInstanceLink_pNext(wide_)));
        const u64 r = call(static_cast<GuestAddr>(create), a);
        EXPECT_EQ(ptr(out), before) << "the handle does not change";
        instance_ = ptr(out);
        return r;
    });
    define("vkDestroyInstance", [this](const std::vector<u64>& a) -> u64 {
        log_.push_back("DestroyInstance");
        return call(static_cast<GuestAddr>(call(static_cast<GuestAddr>(next_gipa_), {a[0], text("vkDestroyInstance")})),
                    a);
    });
    define("vkEnumeratePhysicalDevices", [this](const std::vector<u64>& a) -> u64 {
        log_.push_back("EnumeratePhysicalDevices");
        const u64 next = call(static_cast<GuestAddr>(next_gipa_), {a[0], text("vkEnumeratePhysicalDevices")});
        return call(static_cast<GuestAddr>(next), a);
    });
    define("vkCreateDevice", [this](const std::vector<u64>& a) -> u64 {
        const GuestAddr info = static_cast<GuestAddr>(a[1]);
        log_.push_back("CreateDevice");
        GuestAddr link_node = 0;
        device_nodes_.clear();
        for (GuestAddr node = static_cast<GuestAddr>(ptr(info + ll::DeviceCreateInfo_pNext(wide_))); node;
             node = static_cast<GuestAddr>(ptr(node + ll::LayerDeviceCreateInfo_pNext(wide_)))) {
            if (word(node) != ll::loader_device_create_info_type) {
                device_nodes_.push_back(word(node));
                continue;
            }
            const u32 function = word(node + ll::LayerDeviceCreateInfo_function(wide_));
            device_nodes_.push_back(function);
            if (function == ll::layer_link_info && !link_node) link_node = node;
            if (function == ll::loader_data_callback) {
                set_device_data_ = ptr(node + ll::LayerDeviceCreateInfo_u_pfnSetDeviceLoaderData(wide_));
            }
        }
        if (!link_node) return static_cast<u32>(VK_ERROR_INITIALIZATION_FAILED);
        const GuestAddr link = static_cast<GuestAddr>(ptr(link_node + ll::LayerDeviceCreateInfo_u_pLayerInfo(wide_)));
        device_links_ = 0;
        for (GuestAddr l = link; l; l = static_cast<GuestAddr>(ptr(l + ll::LayerDeviceLink_pNext(wide_)))) {
            ++device_links_;
        }
        const u64 gipa = ptr(link + ll::LayerDeviceLink_pfnNextGetInstanceProcAddr(wide_));
        next_gdpa_ = ptr(link + ll::LayerDeviceLink_pfnNextGetDeviceProcAddr(wide_));
        // LoaderLayerInterface.md: "older layer libraries may expect that
        // vkGetInstanceProcAddr ignore `instance` when `pName` is
        // `vkCreateDevice`" -- the Social Club and Steam layers ask with
        // NULL; and vkCreateInstance is answered whatever `instance` is.
        const u64 create = call(static_cast<GuestAddr>(gipa), {0, text("vkCreateDevice")});
        EXPECT_NE(create, 0u);
        EXPECT_EQ(create, call(static_cast<GuestAddr>(gipa), {instance_, text("vkCreateDevice")}));
        EXPECT_NE(call(static_cast<GuestAddr>(gipa), {instance_, text("vkCreateInstance")}), 0u);
        put(link_node + ll::LayerDeviceCreateInfo_u_pLayerInfo(wide_), ptr(link + ll::LayerDeviceLink_pNext(wide_)));
        const u64 r = call(static_cast<GuestAddr>(create), a);
        device_ = ptr(static_cast<GuestAddr>(a[3]));
        return r;
    });
    define("vkDestroyDevice", [this](const std::vector<u64>& a) -> u64 {
        log_.push_back("DestroyDevice");
        return call(static_cast<GuestAddr>(call(static_cast<GuestAddr>(next_gdpa_), {a[0], text("vkDestroyDevice")})),
                    a);
    });
    define("vkDeviceWaitIdle", [this](const std::vector<u64>& a) -> u64 {
        log_.push_back("DeviceWaitIdle");
        return call(static_cast<GuestAddr>(call(static_cast<GuestAddr>(next_gdpa_), {a[0], text("vkDeviceWaitIdle")})),
                    a);
    });
    define("vkGetDeviceQueue", [this](const std::vector<u64>& a) -> u64 {
        const u64 next = call(static_cast<GuestAddr>(next_gdpa_), {a[0], text("vkGetDeviceQueue")});
        (void)call(static_cast<GuestAddr>(next), a);
        const u64 queue = ptr(static_cast<GuestAddr>(a[3]));
        // LoaderDriverInterface.md: the driver's object holds ICD_LOADER_MAGIC
        // until the loader's trampoline sets the key (measured in layers).
        log_.push_back(ptr(static_cast<GuestAddr>(queue)) == ll::icd_loader_magic ? "GetDeviceQueue magic"
                                                                                  : "GetDeviceQueue key");
        return 0;
    });
}

GuestAddr LoaderTest::create_instance(const std::vector<std::string>& layers, std::vector<u32>*) {
    const GuestAddr names = alloc(8 * (layers.size() + 1));
    for (usize i = 0; i < layers.size(); ++i) put(names + i * ps(), text(layers[i]));
    // An application structure in the chain: the loader's nodes lead it.
    const GuestAddr flags = alloc(32);
    (void)memory_.write_u32(flags, 1000061000);  // VK_STRUCTURE_TYPE_VALIDATION_FLAGS_EXT (vulkan_core.h)
    const GuestAddr info = alloc(ll::InstanceCreateInfo_size(wide_));
    (void)memory_.write_u32(info + ll::InstanceCreateInfo_sType(wide_), ll::instance_create_info_type);
    put(info + ll::InstanceCreateInfo_pNext(wide_), flags);
    (void)memory_.write_u32(info + ll::InstanceCreateInfo_enabledLayerCount(wide_), static_cast<u32>(layers.size()));
    put(info + ll::InstanceCreateInfo_ppEnabledLayerNames(wide_), names);
    const GuestAddr out = alloc(8);
    const i32 r = result(call_export("vkCreateInstance", {info, 0, out}));
    EXPECT_EQ(r, VK_SUCCESS);
    return r == VK_SUCCESS ? static_cast<GuestAddr>(ptr(out)) : 0;
}

TEST_P(LoaderTest, EnumeratesLayersFromManifests) {
    const GuestAddr count = alloc(4);
    EXPECT_EQ(result(call_export("vkEnumerateInstanceLayerProperties", {count, 0})), VK_SUCCESS);
    ASSERT_EQ(word(count), 1u);
    const GuestAddr props = alloc(ll::LayerProperties_size(wide_));
    (void)memory_.write_u32(count, 0);
    // Oracle: capacity 0 -> VK_INCOMPLETE with 0 written.
    EXPECT_EQ(result(call_export("vkEnumerateInstanceLayerProperties", {count, props})), VK_INCOMPLETE);
    EXPECT_EQ(word(count), 0u);
    (void)memory_.write_u32(count, 1);
    EXPECT_EQ(result(call_export("vkEnumerateInstanceLayerProperties", {count, props})), VK_SUCCESS);
    EXPECT_EQ(read_text(props + ll::LayerProperties_layerName(wide_)), kLayerName);
    EXPECT_EQ(word(props + ll::LayerProperties_specVersion(wide_)), make_version(1, 2, 0));
    EXPECT_EQ(word(props + ll::LayerProperties_implementationVersion(wide_)), 5u);
    EXPECT_EQ(read_text(props + ll::LayerProperties_description(wide_)), "synthetic layer");
    EXPECT_TRUE(loads_.empty()) << "enumeration reads manifests only";

    // A layer's instance extensions; an unknown name is VK_ERROR_LAYER_NOT_PRESENT.
    const GuestAddr ext = alloc(il::ExtensionProperties_size(wide_) * 4);
    (void)memory_.write_u32(count, 4);
    EXPECT_EQ(result(call_export("vkEnumerateInstanceExtensionProperties", {text(kLayerName), count, ext})),
              VK_SUCCESS);
    EXPECT_EQ(word(count), 1u);
    EXPECT_EQ(read_text(ext), "VK_EXT_validation_features");
    EXPECT_EQ(word(ext + il::ExtensionProperties_specVersion(wide_)), 6u);
    EXPECT_EQ(result(call_export("vkEnumerateInstanceExtensionProperties", {text("VK_LAYER_TEST_none"), count, 0})),
              VK_ERROR_LAYER_NOT_PRESENT);
    // vkCreateInstance with an unknown layer.
    const GuestAddr names = alloc(8);
    put(names, text("VK_LAYER_TEST_none"));
    const GuestAddr info = alloc(ll::InstanceCreateInfo_size(wide_));
    (void)memory_.write_u32(info, ll::instance_create_info_type);
    (void)memory_.write_u32(info + ll::InstanceCreateInfo_enabledLayerCount(wide_), 1);
    put(info + ll::InstanceCreateInfo_ppEnabledLayerNames(wide_), names);
    EXPECT_EQ(result(call_export("vkCreateInstance", {info, 0, alloc(8)})), VK_ERROR_LAYER_NOT_PRESENT);
}

TEST_P(LoaderTest, HandlesCarryDispatchKeysWithoutLayers) {
    const GuestAddr instance = create_instance({});
    ASSERT_NE(instance, 0u);
    EXPECT_EQ(mgr_.layered_chain_count(), 0u);
    const GuestAddr count = alloc(4), devices = alloc(8);
    (void)memory_.write_u32(count, 1);
    ASSERT_EQ(result(call_export("vkEnumeratePhysicalDevices", {instance, count, devices})), VK_SUCCESS);
    const GuestAddr physical = static_cast<GuestAddr>(ptr(devices));
    // Every dispatchable object starts with its dispatch pointer; a
    // physical device shares its instance's (oracle pd_key_is_instance_key=1).
    EXPECT_NE(ptr(instance), 0u);
    EXPECT_EQ(ptr(physical), ptr(instance));
    const GuestAddr priority = alloc(4);
    (void)memory_.write_u32(priority, 0x3F800000);  // 1.0f
    const GuestAddr queue_info = alloc(ll::DeviceQueueCreateInfo_size(wide_));
    (void)memory_.write_u32(queue_info, il::DeviceQueueCreateInfo_type);
    (void)memory_.write_u32(queue_info + ll::DeviceQueueCreateInfo_queueCount(wide_), 1);
    put(queue_info + ll::DeviceQueueCreateInfo_pQueuePriorities(wide_), priority);
    const GuestAddr info = alloc(ll::DeviceCreateInfo_size(wide_));
    (void)memory_.write_u32(info, ll::device_create_info_type);
    (void)memory_.write_u32(info + ll::DeviceCreateInfo_queueCreateInfoCount(wide_), 1);
    put(info + ll::DeviceCreateInfo_pQueueCreateInfos(wide_), queue_info);
    const GuestAddr out = alloc(8);
    ASSERT_EQ(result(call_export("vkCreateDevice", {physical, info, 0, out})), VK_SUCCESS);
    const GuestAddr device = static_cast<GuestAddr>(ptr(out));
    const GuestAddr queue_out = alloc(8);
    (void)call_export("vkGetDeviceQueue", {device, 0, 0, queue_out});
    const GuestAddr queue = static_cast<GuestAddr>(ptr(queue_out));
    // Oracle: device key differs from the instance's; the queue and command
    // buffers share the device's.
    EXPECT_NE(ptr(device), ptr(instance));
    EXPECT_EQ(ptr(queue), ptr(device));
    const GuestAddr pool_info = alloc(32), pool = alloc(8);
    (void)memory_.write_u32(pool_info, 39);  // VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO
    ASSERT_EQ(result(call_export("vkCreateCommandPool", {device, pool_info, 0, pool})), VK_SUCCESS);
    const GuestAddr alloc_info = alloc(ll::CommandBufferAllocateInfo_size(wide_));
    (void)memory_.write_u32(alloc_info, 40);  // VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO
    (void)memory_.write_u64(alloc_info + ll::CommandBufferAllocateInfo_commandPool(wide_),
                            memory_.read_u64(pool).value_or(0));
    (void)memory_.write_u32(alloc_info + ll::CommandBufferAllocateInfo_commandBufferCount(wide_), 2);
    const GuestAddr buffers = alloc(16);
    ASSERT_EQ(result(call_export("vkAllocateCommandBuffers", {device, alloc_info, buffers})), VK_SUCCESS);
    EXPECT_EQ(ptr(static_cast<GuestAddr>(ptr(buffers))), ptr(device));
    EXPECT_EQ(ptr(static_cast<GuestAddr>(ptr(buffers + ps()))), ptr(device));
    EXPECT_TRUE(jumps_.empty()) << "no chain: the exports run directly";
    // Device layers are the instance's layers: none.
    (void)memory_.write_u32(count, 5);
    EXPECT_EQ(result(call_export("vkEnumerateDeviceLayerProperties", {physical, count, 0})), VK_SUCCESS);
    EXPECT_EQ(word(count), 0u);
    // Oracle S11: a layer name answers with that layer's manifest device
    // extensions (enabled or not); an unknown name is empty and VK_SUCCESS.
    (void)memory_.write_u32(count, 0);
    EXPECT_EQ(result(call_export("vkEnumerateDeviceExtensionProperties", {physical, text(kLayerName), count, 0})),
              VK_SUCCESS);
    EXPECT_EQ(word(count), 1u);
    EXPECT_EQ(result(call_export("vkEnumerateDeviceExtensionProperties",
                                 {physical, text("VK_LAYER_TEST_none"), count, 0})), VK_SUCCESS);
    EXPECT_EQ(word(count), 0u);
    call_export("vkDestroyDevice", {device, 0});
    call_export("vkDestroyInstance", {instance, 0});
}

TEST_P(LoaderTest, InstanceAndDeviceChainsRunThroughTheLayer) {
    const GuestAddr instance = create_instance({kLayerName});
    ASSERT_NE(instance, 0u);
    // Library loaded with the measured flags and negotiated.
    EXPECT_EQ(loads_, std::vector<std::string>{"C:\\Layers\\synthetic.dll"});
    ASSERT_GE(log_.size(), 2u);
    EXPECT_EQ(log_[0], "negotiate");
    EXPECT_EQ(log_[1], "CreateInstance");
    // Oracle: the layer sees *pInstance already set, then LOADER_FEATURES,
    // LAYER_CREATE_DEVICE_CALLBACK, LOADER_DATA_CALLBACK, LAYER_LINK_INFO and
    // the application's structure; one link per layer.
    EXPECT_TRUE(prefilled_);
    EXPECT_EQ(instance_nodes_, (std::vector<u32>{ll::loader_features, ll::loader_layer_create_device_callback,
                                                 ll::loader_data_callback, ll::layer_link_info, 1000061000u}));
    EXPECT_EQ(instance_links_, 1);
    EXPECT_EQ(instance_, instance);
    EXPECT_EQ(mgr_.layered_chain_count(), 1u);
    // Oracle: the loader makes no calls of its own down the chain.
    EXPECT_EQ(std::count(log_.begin(), log_.end(), "EnumeratePhysicalDevices"), 0);

    // vkSetInstanceLoaderData gives an object the instance's dispatch key.
    const GuestAddr object = alloc(16);
    put(object, ll::icd_loader_magic);
    EXPECT_EQ(result(call(static_cast<GuestAddr>(set_instance_data_), {instance, object})), VK_SUCCESS);
    EXPECT_EQ(ptr(object), ptr(instance));

    // The export of an instance command jumps to the layer's.
    log_.clear();
    const GuestAddr count = alloc(4), devices = alloc(8);
    (void)memory_.write_u32(count, 1);
    ASSERT_EQ(result(call_export("vkEnumeratePhysicalDevices", {instance, count, devices})), VK_SUCCESS);
    EXPECT_EQ(log_, std::vector<std::string>{"EnumeratePhysicalDevices"});
    ASSERT_FALSE(jumps_.empty());
    EXPECT_EQ(jumps_.back(), fake("vkEnumeratePhysicalDevices"));
    const GuestAddr physical = static_cast<GuestAddr>(ptr(devices));
    EXPECT_EQ(ptr(physical), ptr(instance));

    // vkGetInstanceProcAddr: the loader's trampoline for its own commands,
    // the chain's answer otherwise, a generic trampoline for a manifest
    // entrypoint nobody resolves.
    const auto gipa = [&](const std::string& name) {
        return static_cast<GuestAddr>(call_export("vkGetInstanceProcAddr", {instance, text(name)}));
    };
    EXPECT_EQ(gipa("vkEnumeratePhysicalDevices"),
              registry_.get_thunk_address("vulkan-1.dll", "vkEnumeratePhysicalDevices").value());
    EXPECT_EQ(gipa("vkLayerOnlyCommand"), fake("vkLayerOnlyCommand"));
    EXPECT_EQ(gipa("vkNoSuchCommand"), 0u);
    const GuestAddr unknown = gipa("vkTestLayerCommand");
    EXPECT_NE(unknown, 0u);

    // vkCreateDevice: the layer's, with LOADER_DATA_CALLBACK then
    // LAYER_LINK_INFO (oracle); a layer-provided device extension is accepted.
    log_.clear();
    const GuestAddr priority = alloc(4);
    (void)memory_.write_u32(priority, 0x3F800000);
    const GuestAddr queue_info = alloc(ll::DeviceQueueCreateInfo_size(wide_));
    (void)memory_.write_u32(queue_info, il::DeviceQueueCreateInfo_type);
    (void)memory_.write_u32(queue_info + ll::DeviceQueueCreateInfo_queueCount(wide_), 1);
    put(queue_info + ll::DeviceQueueCreateInfo_pQueuePriorities(wide_), priority);
    const GuestAddr ext_names = alloc(8);
    put(ext_names, text("VK_TEST_layer_device"));
    const GuestAddr info = alloc(ll::DeviceCreateInfo_size(wide_));
    (void)memory_.write_u32(info, ll::device_create_info_type);
    (void)memory_.write_u32(info + ll::DeviceCreateInfo_queueCreateInfoCount(wide_), 1);
    put(info + ll::DeviceCreateInfo_pQueueCreateInfos(wide_), queue_info);
    (void)memory_.write_u32(info + ll::DeviceCreateInfo_enabledExtensionCount(wide_), 1);
    put(info + ll::DeviceCreateInfo_ppEnabledExtensionNames(wide_), ext_names);
    const GuestAddr out = alloc(8);
    ASSERT_EQ(result(call_export("vkCreateDevice", {physical, info, 0, out})), VK_SUCCESS);
    const GuestAddr device = static_cast<GuestAddr>(ptr(out));
    EXPECT_EQ(device, device_);
    EXPECT_EQ(device_nodes_, (std::vector<u32>{ll::loader_data_callback, ll::layer_link_info}));
    EXPECT_EQ(device_links_, 1);
    EXPECT_NE(ptr(device), ptr(instance));
    EXPECT_EQ(log_, std::vector<std::string>{"CreateDevice"});
    const GuestAddr device_object = alloc(16);
    EXPECT_EQ(result(call(static_cast<GuestAddr>(set_device_data_), {device, device_object})), VK_SUCCESS);
    EXPECT_EQ(ptr(device_object), ptr(device));

    // vkGetDeviceProcAddr hands out the chain's function; the export routes
    // through the device's table.
    EXPECT_EQ(call_export("vkGetDeviceProcAddr", {device, text("vkDeviceWaitIdle")}), fake("vkDeviceWaitIdle"));
    // Oracle: the loader's trampolines for the commands that return new
    // dispatchable objects or end the device, even when a layer intercepts
    // them; a queue fetched through that pointer carries the device's key.
    for (const char* command : {"vkGetDeviceProcAddr", "vkGetDeviceQueue", "vkGetDeviceQueue2",
                                "vkAllocateCommandBuffers", "vkDestroyDevice"}) {
        EXPECT_EQ(call_export("vkGetDeviceProcAddr", {device, text(command)}),
                  registry_.get_thunk_address("vulkan-1.dll", command).value()) << command;
    }
    {
        const GuestAddr slot = alloc(8);
        const auto get_queue = static_cast<GuestAddr>(call_export("vkGetDeviceProcAddr", {device, text("vkGetDeviceQueue")}));
        (void)call(get_queue, {device, 0, 0, slot});
        EXPECT_EQ(ptr(static_cast<GuestAddr>(ptr(slot))), ptr(device));
    }
    log_.clear();
    EXPECT_EQ(result(call_export("vkDeviceWaitIdle", {device})), VK_SUCCESS);
    EXPECT_EQ(log_, std::vector<std::string>{"DeviceWaitIdle"});
    // The queue the trampoline returns carries the device's key.
    log_.clear();
    const GuestAddr queue_out = alloc(8);
    (void)call_export("vkGetDeviceQueue", {device, 0, 0, queue_out});
    // Oracle: once a trampoline has returned the queue, layers see the
    // device's key in it (the first fetch, above, saw ICD_LOADER_MAGIC).
    EXPECT_EQ(log_, std::vector<std::string>{"GetDeviceQueue key"});
    EXPECT_EQ(ptr(static_cast<GuestAddr>(ptr(queue_out))), ptr(device));
    // The manifest entrypoint's trampoline reaches the layer's command.
    log_.clear();
    EXPECT_EQ(call(unknown, {device}), 77u);
    EXPECT_EQ(log_, std::vector<std::string>{"TestLayerCommand"});
    // The device layers are the instance's.
    (void)memory_.write_u32(count, 0);
    EXPECT_EQ(result(call_export("vkEnumerateDeviceLayerProperties", {physical, count, 0})), VK_SUCCESS);
    EXPECT_EQ(word(count), 1u);

    log_.clear();
    call_export("vkDestroyDevice", {device, 0});
    call_export("vkDestroyInstance", {instance, 0});
    EXPECT_EQ(log_, (std::vector<std::string>{"DestroyDevice", "DestroyInstance"}));
    EXPECT_EQ(frees_, std::vector<GuestAddr>{kLayerModule});
    EXPECT_EQ(mgr_.layered_chain_count(), 0u);
}

TEST_P(LoaderTest, LayerExtensionsAreValidatedBeforeLoading) {
    // An extension no driver or enabled layer provides fails before any
    // layer library loads (oracle: no attach line, VK_ERROR_EXTENSION_NOT_PRESENT).
    const GuestAddr layer_names = alloc(8), ext_names = alloc(8);
    put(layer_names, text(kLayerName));
    put(ext_names, text("VK_EXT_debug_utils"));
    const GuestAddr info = alloc(ll::InstanceCreateInfo_size(wide_));
    (void)memory_.write_u32(info, ll::instance_create_info_type);
    (void)memory_.write_u32(info + ll::InstanceCreateInfo_enabledLayerCount(wide_), 1);
    put(info + ll::InstanceCreateInfo_ppEnabledLayerNames(wide_), layer_names);
    (void)memory_.write_u32(info + ll::InstanceCreateInfo_enabledExtensionCount(wide_), 1);
    put(info + ll::InstanceCreateInfo_ppEnabledExtensionNames(wide_), ext_names);
    EXPECT_EQ(result(call_export("vkCreateInstance", {info, 0, alloc(8)})), VK_ERROR_EXTENSION_NOT_PRESENT);
    EXPECT_TRUE(loads_.empty());
    // The layer's own extension is accepted and the terminator does not see
    // it as its own.
    put(ext_names, text("VK_EXT_validation_features"));
    const GuestAddr out = alloc(8);
    EXPECT_EQ(result(call_export("vkCreateInstance", {info, 0, out})), VK_SUCCESS);
    call_export("vkDestroyInstance", {ptr(out), 0});
}

TEST_P(LoaderTest, MissingExplicitLayerLibraryFails) {
    // Oracle S4 "missing library": VK_ERROR_OUT_OF_HOST_MEMORY.
    system_.files[kManifestPath].replace(system_.files[kManifestPath].find("synthetic.dll"), 13, "missing.dll");
    const GuestAddr names = alloc(8);
    put(names, text(kLayerName));
    const GuestAddr info = alloc(ll::InstanceCreateInfo_size(wide_));
    (void)memory_.write_u32(info, ll::instance_create_info_type);
    (void)memory_.write_u32(info + ll::InstanceCreateInfo_enabledLayerCount(wide_), 1);
    put(info + ll::InstanceCreateInfo_ppEnabledLayerNames(wide_), names);
    EXPECT_EQ(result(call_export("vkCreateInstance", {info, 0, alloc(8)})), VK_ERROR_OUT_OF_HOST_MEMORY);
    EXPECT_EQ(mgr_.layered_chain_count(), 0u);
}

TEST_P(LoaderTest, PreInstanceChainForActiveImplicitLayer) {
    system_.manifest("C:\\Layers\\implicit.json", R"({"file_format_version": "1.1.2", "layer": {
        "name": "VK_LAYER_TEST_implicit", "type": "GLOBAL", "library_path": "C:\\Layers\\synthetic.dll",
        "api_version": "1.0.0", "implementation_version": "1", "description": "d",
        "disable_environment": {"TEST_IMPLICIT_DISABLE": "1"},
        "pre_instance_functions": {"vkEnumerateInstanceVersion": "PreVersion"}}})");
    system_.hkcu[kImplicitKey] = {FakeSystem::dword("C:\\Layers\\implicit.json", 0)};
    GuestAddr chain = 0;
    u32 type = 0, chain_version = 0, size = 0;
    u64 next_link = 1;
    define("pre_version", [&](const std::vector<u64>& a) -> u64 {
        chain = static_cast<GuestAddr>(a[0]);
        // The chain lives only for the call.
        type = word(chain + ll::EnumerateInstanceVersionChain_header_type(wide_));
        chain_version = word(chain + ll::EnumerateInstanceVersionChain_header_version(wide_));
        size = word(chain + ll::EnumerateInstanceVersionChain_header_size(wide_));
        next_link = ptr(chain + ll::EnumerateInstanceVersionChain_pNextLink(wide_));
        log_.push_back("PreVersion");
        // "calling the pfnNextLayer member of the chain struct, passing
        // pNextLink as the first argument".
        return call(static_cast<GuestAddr>(ptr(chain + ll::EnumerateInstanceVersionChain_pfnNextLayer(wide_))),
                    {ptr(chain + ll::EnumerateInstanceVersionChain_pNextLink(wide_)), a[1]});
    });
    const GuestAddr version = alloc(4);
    EXPECT_EQ(result(call_export("vkEnumerateInstanceVersion", {version})), VK_SUCCESS);
    EXPECT_EQ(word(version), make_version(1, 2, 0));
    EXPECT_EQ(log_, std::vector<std::string>{"PreVersion"});
    ASSERT_NE(chain, 0u);
    // Oracle: header type, version 1, size of the chain structure; a single
    // layer's link names the terminator with pNextLink NULL; the library is
    // released after the call.
    EXPECT_EQ(type, ll::chain_type_enumerate_instance_version);
    EXPECT_EQ(chain_version, ll::current_chain_version);
    EXPECT_EQ(size, ll::EnumerateInstanceVersionChain_size(wide_));
    EXPECT_EQ(next_link, 0u);
    EXPECT_EQ(frees_, std::vector<GuestAddr>{kLayerModule});
}

INSTANTIATE_TEST_SUITE_P(Bitness, LoaderTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace
