// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"
#include "winapi/graphics/vulkan/vulkan_switches.hpp"
#include "winapi/graphics/vulkan/layer_layout.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <cstdio>
#include <set>

/// @file layers.cpp
/// @brief The Khronos loader's layer architecture in vulkan-1.dll.
///
/// Contract: Khronos Vulkan-Loader docs (LoaderInterfaceArchitecture.md
/// "Dispatch Tables and Call Chains"; LoaderLayerInterface.md "Layer Version
/// Negotiation", "Layer Dispatch Initialization", "Creating New Dispatchable
/// Objects", "Pre-Instance Functions"; LoaderDriverInterface.md "Driver
/// Dispatchable Object Creation"), the structures of vk_layer.h
/// (layer_layout.hpp, generated), and the Windows 1.3.280 loader as
/// tools/oracle_probe/vulkan_layer_probe.c measured it
/// (tests/oracle_data/vulkan_layer_probe{32,64}.expected):
///   - layer libraries load bottom (driver side) first, each negotiated as it
///     loads; LoadLibraryExW with LOAD_LIBRARY_SEARCH_DEFAULT_DIRS |
///     LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR (a dependency next to the layer loads;
///     a bare library_path fails with ERROR_INVALID_PARAMETER); an explicit
///     layer whose library does not load fails vkCreateInstance with
///     VK_ERROR_OUT_OF_HOST_MEMORY;
///   - VkInstanceCreateInfo::pNext as layers see it: LOADER_FEATURES
///     (PHYSICAL_DEVICE_SORTING), LAYER_CREATE_DEVICE_CALLBACK,
///     LOADER_DATA_CALLBACK, LAYER_LINK_INFO, then the application's chain;
///     the device chain: LOADER_DATA_CALLBACK, LAYER_LINK_INFO, application's;
///     one link per layer, every pfnNextGetPhysicalDeviceProcAddr set;
///   - *pInstance and *pDevice are already set when the chain starts and the
///     handle does not change; the application's layer and extension lists
///     reach every layer unchanged;
///   - the terminator's vkGetInstanceProcAddr answers vkCreateInstance and
///     vkGetInstanceProcAddr for a NULL instance (not the enumerate
///     functions or vkDestroyInstance), and vkCreateDevice,
///     vkGetDeviceProcAddr and vk_layerGetPhysicalDeviceProcAddr for one;
///   - a VkPhysicalDevice carries its instance's dispatch key; a queue or
///     command buffer has ICD_LOADER_MAGIC until the trampoline that returns
///     it sets the device key (so a layer sees the magic when it calls down
///     itself); the loader makes no calls of its own down a chain once it is
///     built (third-party implicit layers that do were disabled for the
///     recording);
///   - vkGetInstanceProcAddr hands out the loader's trampoline (the export)
///     for what the loader implements and the chain's answer otherwise, and a
///     trampoline for a manifest device-extension entrypoint no one else
///     knows; vkGetDeviceProcAddr hands out the chain's answer (the export
///     only for vkGetDeviceProcAddr itself);
///   - libraries unload in discovery order when the instance is destroyed.

namespace vitreo::winapi::inline vulkan {
namespace ll = vulkan_layer_layout;
namespace vl = vulkan_layers;

namespace {

/// libloaderapi.h: LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR.
constexpr u32 kLayerLoadFlags = 0x00001000u | 0x00000100u;
constexpr u32 kObjectSize = 32;
constexpr usize kObjectSlab = 0x10000;
constexpr std::string_view kPreTerminatorPrefix = "vitreo.vulkan.pre_terminator.";
constexpr std::string_view kUnknownPrefix = "vitreo.vulkan.unknown_device.";

void unimplemented_once(const char* api, const char* what) {
    static std::mutex mutex;
    static std::set<std::string> reported;
    std::lock_guard lock(mutex);
    if (reported.insert(std::string(api) + what).second) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED vulkan-1!%s: %s\n", api, what);
    }
}

u64 result_value(i32 result) { return static_cast<u32>(result); }

/// Entry `index` of a guest `const char* const*` array.
std::optional<std::string> name_at(Marshaler& m, GuestAddr array, u32 index) {
    if (!array) return std::nullopt;
    const auto address = m.read_ptr(array + u64{index} * (m.cpu_is_64bit() ? 8 : 4));
    if (!address || !address.value()) return std::nullopt;
    const auto name = m.read_ansi_string(static_cast<GuestAddr>(address.value()), 256);
    if (!name) return std::nullopt;
    return name.value();
}

} // namespace

/// Guest memory for the structures a trampoline builds for one call.
class VulkanManager::GuestScratch {
public:
    GuestScratch(GuestMemory& memory, bool wide, usize size = 0x10000)
        : m_memory(memory), m_wide(wide), m_size(size) {
        m_base = memory.map_first_fit(0x10000, size, MemoryProtection::ReadWrite);
    }
    ~GuestScratch() {
        if (m_base) (void)m_memory.unmap_region(m_base, m_size);
    }
    GuestScratch(const GuestScratch&) = delete;
    GuestScratch& operator=(const GuestScratch&) = delete;

    [[nodiscard]] bool ok() const noexcept { return m_base != 0; }
    [[nodiscard]] usize pointer_size() const noexcept { return m_wide ? 8 : 4; }

    GuestAddr alloc(usize bytes, usize align = 8) {
        const usize at = (m_used + align - 1) & ~(align - 1);
        if (!m_base || at + bytes > m_size) return 0;
        m_used = at + bytes;
        const std::vector<Byte> zero(bytes, 0);
        if (bytes && m_memory.write_bytes(m_base + at, zero.data(), bytes).is_err()) return 0;
        return m_base + at;
    }
    GuestAddr string(std::string_view text) {
        const GuestAddr at = alloc(text.size() + 1, 1);
        if (at && m_memory.write_bytes(at, reinterpret_cast<const Byte*>(text.data()), text.size()).is_err()) return 0;
        return at;
    }
    bool ptr(GuestAddr at, u64 value) {
        return m_wide ? m_memory.write_u64(at, value).is_ok()
                      : m_memory.write_u32(at, static_cast<u32>(value)).is_ok();
    }
    bool word(GuestAddr at, u32 value) { return m_memory.write_u32(at, value).is_ok(); }

private:
    GuestMemory& m_memory;
    bool m_wide;
    usize m_size;
    GuestAddr m_base{0};
    usize m_used{0};
};

// =============================================================================
// Bookkeeping
// =============================================================================

VulkanManager::DispatchKind VulkanManager::dispatch_kind(std::string_view name) {
    static const std::unordered_map<std::string_view, DispatchKind> kinds = {
#define VULKAN_COMMAND(n, k) {#n, DispatchKind::k},
#include "winapi/graphics/vulkan/command_dispatch.inc"
#undef VULKAN_COMMAND
    };
    const auto it = kinds.find(name);
    return it == kinds.end() ? DispatchKind::Global : it->second;
}

u32 VulkanManager::register_export(std::string_view name) {
    if (const auto it = m_export_index.find(std::string(name)); it != m_export_index.end()) return it->second;
    const u32 index = static_cast<u32>(m_exports.size());
    m_exports.push_back({std::string(name), dispatch_kind(name)});
    m_export_index.emplace(std::string(name), index);
    return index;
}

vl::DiscoverySources VulkanManager::discovery_sources(bool wide) const {
    vl::DiscoverySources sources = m_layer.discovery;
    sources.elevated = m_layer.elevated ? m_layer.elevated() : false;
    sources.process_bits = wide ? 64 : 32;
    if (m_layer.executable_path) sources.executable_path = m_layer.executable_path();
    return sources;
}

GuestAddr VulkanManager::allocate_object(Marshaler& m, GuestAddr dispatch) {
    if (!m_memory) return 0;
    GuestAddr object = 0;
    {
        std::lock_guard lock(m_object_mutex);
        if (!m_free_objects.empty()) {
            object = m_free_objects.back();
            m_free_objects.pop_back();
        } else {
            if (m_object_next == 0 || m_object_next + kObjectSize > m_object_end) {
                const GuestAddr slab = m_memory->map_first_fit(0x10000, kObjectSlab, MemoryProtection::ReadWrite);
                if (!slab) return 0;
                m_object_next = slab;
                m_object_end = slab + kObjectSlab;
            }
            object = m_object_next;
            m_object_next += kObjectSize;
        }
    }
    const std::array<Byte, kObjectSize> zero{};
    if (m_memory->write_bytes(object, zero.data(), zero.size()).is_err() || m.write_ptr(object, dispatch).is_err()) {
        release_object(object);
        return 0;
    }
    return object;
}

void VulkanManager::release_object(GuestAddr object) {
    if (!object) return;
    std::lock_guard lock(m_object_mutex);
    m_free_objects.push_back(object);
}

GuestAddr VulkanManager::internal_address(std::string_view full_name) {
    if (!m_registry) return 0;
    std::lock_guard lock(m_address_mutex);
    const std::string key(full_name);
    if (const auto it = m_internal_addresses.find(key); it != m_internal_addresses.end()) return it->second;
    const auto address = m_registry->get_thunk_address("vulkan-1.dll", key, true);
    const GuestAddr result = address.is_ok() ? m_registry->guest_entry(address.value()) : 0;
    m_internal_addresses.emplace(key, result);
    return result;
}

GuestAddr VulkanManager::terminator_address(std::string_view name) {
    return internal_address(std::string(kTerminatorPrefix) + std::string(name));
}

GuestAddr VulkanManager::export_address(std::string_view name) {
    if (!m_registry) return 0;
    const auto address = m_registry->get_thunk_address("vulkan-1.dll", name);
    return address.is_ok() ? m_registry->guest_entry(address.value()) : 0;
}

GuestAddr VulkanManager::unknown_slot_address(std::string_view name) {
    usize slot = 0;
    {
        std::lock_guard lock(m_address_mutex);
        const auto it = std::ranges::find(m_unknown_names, name);
        if (it != m_unknown_names.end()) {
            slot = static_cast<usize>(it - m_unknown_names.begin());
        } else if (m_unknown_names.size() < kUnknownDeviceSlots) {
            slot = m_unknown_names.size();
            m_unknown_names.emplace_back(name);
        } else {
            unimplemented_once("vkGetInstanceProcAddr", "more than 64 unknown device-extension commands");
            return 0;
        }
    }
    return internal_address(std::string(kUnknownPrefix) + std::to_string(slot));
}

u64 VulkanManager::call_guest(Marshaler& m, GuestAddr function, std::initializer_list<u64> args) {
    if (!m_layer.guest_call || !function) return result_value(VK_ERROR_INITIALIZATION_FAILED);
    const std::vector<u64> values(args);
    const u64 result = m_layer.guest_call(function, values.data(), values.size(), m.cpu_is_64bit());
    // EAX is the whole return value of an x86 function returning a
    // VkResult or a pointer.
    return m.cpu_is_64bit() ? result : (result & 0xFFFFFFFFu);
}

std::shared_ptr<VulkanManager::InstanceChain> VulkanManager::instance_chain_for(Marshaler& m, GuestAddr handle) {
    if (m_chain_count.load(std::memory_order_acquire) == 0 || !handle) return nullptr;
    const auto key = m.read_ptr(handle);
    if (key.is_err()) return nullptr;
    std::shared_lock lock(m_chain_mutex);
    const auto it = m_instance_chains.find(static_cast<GuestAddr>(key.value()));
    return it == m_instance_chains.end() ? nullptr : it->second;
}

std::shared_ptr<VulkanManager::DeviceChain> VulkanManager::device_chain_for(Marshaler& m, GuestAddr handle) {
    if (m_chain_count.load(std::memory_order_acquire) == 0 || !handle) return nullptr;
    const auto key = m.read_ptr(handle);
    if (key.is_err()) return nullptr;
    std::shared_lock lock(m_chain_mutex);
    const auto it = m_device_chains.find(static_cast<GuestAddr>(key.value()));
    return it == m_device_chains.end() ? nullptr : it->second;
}

bool VulkanManager::route_to_chain(Marshaler& m, u32 index) {
    // No layer chain in the process: the export is the implementation.
    if (m_chain_count.load(std::memory_order_relaxed) == 0) return false;
    if (index >= m_exports.size() || m_exports[index].kind == DispatchKind::Global) return false;
    const GuestAddr handle = m.arg_ptr(0);
    cpu::CpuState* cpu = m.cpu();
    if (!handle || !cpu) return false;
    const auto key = m.read_ptr(handle);
    if (key.is_err()) return false;
    GuestAddr target = 0;
    {
        std::shared_lock lock(m_chain_mutex);
        if (instance_level(m_exports[index].kind)) {
            if (const auto it = m_instance_chains.find(static_cast<GuestAddr>(key.value()));
                it != m_instance_chains.end()) {
                target = it->second->table[index];
            }
        } else if (const auto it = m_device_chains.find(static_cast<GuestAddr>(key.value()));
                   it != m_device_chains.end()) {
            target = it->second->table[index];
        }
    }
    if (!target) return false;
    // The trampoline jumps to the chain: the caller's return address,
    // arguments and registers are the first layer's.
    cpu->rip = target;
    cpu->thunk_control_transfer = true;
    return true;
}

void VulkanManager::unload_layers(std::vector<LayerLibrary>& layers) {
    std::vector<LayerLibrary*> order;
    for (auto& layer : layers) {
        if (layer.module) order.push_back(&layer);
    }
    std::ranges::stable_sort(order, {}, &LayerLibrary::discovery_index);
    for (auto* layer : order) {
        if (m_layer.free_library) m_layer.free_library(layer->module);
        layer->module = 0;
    }
}

// =============================================================================
// Enumeration
// =============================================================================

std::vector<std::pair<std::string, u32>> VulkanManager::instance_extension_list() const {
    namespace layout = vulkan_instance_layout;
    std::vector<std::pair<std::string, u32>> list{
        {"VK_KHR_get_physical_device_properties2", layout::properties2_spec},
        // Promoted to 1.1: vkEnumeratePhysicalDeviceGroups (one device).
        {"VK_KHR_device_group_creation", layout::device_group_creation_spec},
        // Loader level, as the Khronos loader exposes it: lets an application
        // ask for portability-subset devices (there are none here).
        {"VK_KHR_portability_enumeration", layout::portability_enumeration_spec},
    };
    if (wsi_available()) {
        list.emplace_back("VK_KHR_surface", layout::surface_spec);
        list.emplace_back("VK_KHR_win32_surface", layout::win32_surface_spec);
        list.emplace_back("VK_KHR_get_surface_capabilities2", layout::surface_caps2_spec);
    }
    return list;
}

void VulkanManager::write_extensions(Marshaler& m, GuestAddr count, GuestAddr output,
                                     const std::vector<std::pair<std::string, u32>>& extensions) {
    namespace layout = vulkan_instance_layout;
    m.set_return(layout::validation_failed);
    if (!count) return;
    const bool wide = m.cpu_is_64bit();
    auto copied = static_cast<u32>(extensions.size());
    if (output) {
        const auto capacity = m.memory().read_u32(count);
        if (!capacity) return;
        copied = std::min(copied, capacity.value());
        for (u32 i = 0; i < copied; ++i) {
            const auto base = output + u64{i} * layout::ExtensionProperties_size(wide);
            const auto& [name, version] = extensions[i];
            std::array<Byte, ll::max_extension_name_size> field{};
            std::copy_n(name.begin(), std::min<usize>(name.size(), field.size() - 1), field.begin());
            if (m.memory().write_bytes(base + layout::ExtensionProperties_extensionName(wide), field.data(),
                                       field.size()).is_err() ||
                m.write_u32(base + layout::ExtensionProperties_specVersion(wide), version).is_err()) return;
        }
    }
    if (m.write_u32(count, copied).is_ok()) m.set_return(copied == extensions.size() ? VK_SUCCESS : VK_INCOMPLETE);
}

void VulkanManager::write_layer_properties(Marshaler& m, GuestAddr count, GuestAddr output,
                                           const std::vector<vl::LayerManifest>& layers) {
    if (!count) {
        m.set_return(result_value(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    const bool wide = m.cpu_is_64bit();
    auto copied = static_cast<u32>(layers.size());
    if (output) {
        const auto capacity = m.memory().read_u32(count);
        if (!capacity) {
            m.set_return(result_value(VK_ERROR_OUT_OF_HOST_MEMORY));
            return;
        }
        copied = std::min(copied, capacity.value());
        for (u32 i = 0; i < copied; ++i) {
            const GuestAddr base = output + u64{i} * ll::LayerProperties_size(wide);
            std::array<Byte, ll::max_extension_name_size> name{};
            std::array<Byte, ll::max_description_size> description{};
            std::copy_n(layers[i].name.begin(), std::min<usize>(layers[i].name.size(), name.size() - 1), name.begin());
            std::copy_n(layers[i].description.begin(),
                        std::min<usize>(layers[i].description.size(), description.size() - 1), description.begin());
            if (m.memory().write_bytes(base + ll::LayerProperties_layerName(wide), name.data(), name.size()).is_err() ||
                m.write_u32(base + ll::LayerProperties_specVersion(wide), layers[i].api_version).is_err() ||
                m.write_u32(base + ll::LayerProperties_implementationVersion(wide),
                            layers[i].implementation_version).is_err() ||
                m.memory().write_bytes(base + ll::LayerProperties_description(wide), description.data(),
                                       description.size()).is_err()) {
                m.set_return(result_value(VK_ERROR_OUT_OF_HOST_MEMORY));
                return;
            }
        }
    }
    (void)m.write_u32(count, copied);
    m.set_return(copied == layers.size() ? VK_SUCCESS : VK_INCOMPLETE);
}

void VulkanManager::enumerate_instance_extensions(Marshaler& m, GuestAddr layer, GuestAddr count, GuestAddr output) {
    const bool wide = m.cpu_is_64bit();
    const auto sources = discovery_sources(wide);
    const auto layers = vl::discover_layers(sources);
    if (layer) {
        const auto name = m.read_ansi_string(layer, 256);
        const vl::LayerManifest* found = name ? vl::find_layer(layers, name.value()) : nullptr;
        if (!found) {
            m.set_return(result_value(VK_ERROR_LAYER_NOT_PRESENT));
            return;
        }
        std::vector<std::pair<std::string, u32>> list;
        for (const auto& extension : vl::layer_extensions(layers, *found, false)) {
            list.emplace_back(extension.name, extension.spec_version);
        }
        write_extensions(m, count, output, list);
        return;
    }
    // The global list adds the instance extensions of the implicit layers
    // that are active (measured: an implicit layer's extensions appear only
    // while its enable_environment holds).
    auto list = instance_extension_list();
    for (const auto& candidate : layers) {
        if (!candidate.implicit || candidate.filter_disabled || !vl::implicit_layer_active(candidate, sources)) continue;
        for (const auto& extension : vl::layer_extensions(layers, candidate, false)) {
            if (std::ranges::none_of(list, [&](const auto& e) { return e.first == extension.name; })) {
                list.emplace_back(extension.name, extension.spec_version);
            }
        }
    }
    write_extensions(m, count, output, list);
}

void VulkanManager::enumerate_instance_layers(Marshaler& m, GuestAddr count, GuestAddr output) {
    std::vector<vl::LayerManifest> visible;
    for (auto& layer : vl::discover_layers(discovery_sources(m.cpu_is_64bit()))) {
        if (!layer.filter_disabled) visible.push_back(std::move(layer));
    }
    write_layer_properties(m, count, output, visible);
}

void VulkanManager::impl_vkEnumerateInstanceExtensionProperties(Marshaler& m) {
    if (run_pre_instance(m, "vkEnumerateInstanceExtensionProperties", {m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2)})) {
        return;
    }
    enumerate_instance_extensions(m, m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2));
}

void VulkanManager::impl_vkEnumerateInstanceLayerProperties(Marshaler& m) {
    if (run_pre_instance(m, "vkEnumerateInstanceLayerProperties", {m.arg_ptr(0), m.arg_ptr(1)})) return;
    enumerate_instance_layers(m, m.arg_ptr(0), m.arg_ptr(1));
}

void VulkanManager::impl_vkEnumerateInstanceVersion(Marshaler& m) {
    if (run_pre_instance(m, "vkEnumerateInstanceVersion", {m.arg_ptr(0)})) return;
    enumerate_instance_version(m, m.arg_ptr(0));
}

void VulkanManager::pre_terminator_vkEnumerateInstanceExtensionProperties(Marshaler& m) {
    enumerate_instance_extensions(m, m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3));
}

void VulkanManager::pre_terminator_vkEnumerateInstanceLayerProperties(Marshaler& m) {
    enumerate_instance_layers(m, m.arg_ptr(1), m.arg_ptr(2));
}

void VulkanManager::pre_terminator_vkEnumerateInstanceVersion(Marshaler& m) {
    enumerate_instance_version(m, m.arg_ptr(1));
}

bool VulkanManager::run_pre_instance(Marshaler& m, std::string_view command, std::vector<u64> args) {
    if (!m_layer.load_library || !m_layer.get_proc_address || !m_layer.guest_call || !m_memory) return false;
    const bool wide = m.cpu_is_64bit();
    const auto sources = discovery_sources(wide);
    const auto layers = vl::discover_layers(sources);
    struct Intercept {
        GuestAddr module;
        GuestAddr function;
    };
    std::vector<Intercept> chain;
    for (const auto& layer : layers) {
        if (!layer.implicit || layer.filter_disabled || !vl::implicit_layer_active(layer, sources)) continue;
        const auto it = layer.pre_instance_functions.find(std::string(command));
        if (it == layer.pre_instance_functions.end()) continue;
        const GuestAddr module = m_layer.load_library(layer.library_path, kLayerLoadFlags);
        if (!module) continue;
        const GuestAddr function = m_layer.get_proc_address(module, it->second);
        if (!function) {
            if (m_layer.free_library) m_layer.free_library(module);
            continue;
        }
        chain.push_back({module, function});
    }
    if (chain.empty()) return false;
    u32 type = ll::chain_type_enumerate_instance_extension_properties;
    u32 size = ll::EnumerateInstanceExtensionPropertiesChain_size(wide);
    if (command == "vkEnumerateInstanceLayerProperties") {
        type = ll::chain_type_enumerate_instance_layer_properties;
        size = ll::EnumerateInstanceLayerPropertiesChain_size(wide);
    } else if (command == "vkEnumerateInstanceVersion") {
        type = ll::chain_type_enumerate_instance_version;
        size = ll::EnumerateInstanceVersionChain_size(wide);
    }
    u64 result = result_value(VK_ERROR_OUT_OF_HOST_MEMORY);
    {
        GuestScratch scratch(*m_memory, wide);
        const GuestAddr links = scratch.alloc(size * chain.size());
        const GuestAddr terminator = internal_address(std::string(kPreTerminatorPrefix) + std::string(command));
        // Each layer receives the link that describes the element below it;
        // the last link names the loader's terminator (measured: a single
        // layer's chain has pNextLink NULL).
        bool built = links != 0 && terminator != 0;
        for (usize i = 0; built && i < chain.size(); ++i) {
            const GuestAddr link = links + i * size;
            const bool last = i + 1 == chain.size();
            built = scratch.word(link + ll::EnumerateInstanceExtensionPropertiesChain_header_type(wide), type) &&
                    scratch.word(link + ll::EnumerateInstanceExtensionPropertiesChain_header_version(wide),
                                 ll::current_chain_version) &&
                    scratch.word(link + ll::EnumerateInstanceExtensionPropertiesChain_header_size(wide), size) &&
                    scratch.ptr(link + ll::EnumerateInstanceExtensionPropertiesChain_pfnNextLayer(wide),
                                last ? terminator : chain[i + 1].function) &&
                    scratch.ptr(link + ll::EnumerateInstanceExtensionPropertiesChain_pNextLink(wide),
                                last ? 0 : link + size);
        }
        if (built) {
            args.insert(args.begin(), links);
            result = m_layer.guest_call(chain.front().function, args.data(), args.size(), wide);
        }
    }
    // "all layer libraries are released at the end of each pre-instance call".
    if (m_layer.free_library) {
        for (const auto& intercept : chain) m_layer.free_library(intercept.module);
    }
    m.set_return(static_cast<u32>(result));
    return true;
}

// =============================================================================
// Instance
// =============================================================================

void VulkanManager::impl_vkCreateInstance(Marshaler& m) {
    namespace layout = vulkan_instance_layout;
    const GuestAddr info = m.arg_ptr(0);
    const GuestAddr output = m.arg_ptr(2);
    const bool wide = m.cpu_is_64bit();
    if (!info || !output) {
        create_instance_core(m, info, output, nullptr);
        return;
    }
    // Layers are validated before extensions (LoaderApplicationInterface.md;
    // measured: an unknown layer is VK_ERROR_LAYER_NOT_PRESENT whatever the
    // extensions).
    std::vector<std::string> application;
    const auto count = m.memory().read_u32(info + layout::InstanceCreateInfo_enabledLayerCount(wide));
    const auto names = m.read_ptr(info + layout::InstanceCreateInfo_ppEnabledLayerNames(wide));
    if (!count || !names) {
        m.set_return(result_value(VK_ERROR_INITIALIZATION_FAILED));
        return;
    }
    for (u32 i = 0; i < count.value(); ++i) {
        const auto name = name_at(m, names.value(), i);
        if (!name) {
            m.set_return(result_value(VK_ERROR_LAYER_NOT_PRESENT));
            return;
        }
        application.push_back(*name);
    }
    const auto sources = discovery_sources(wide);
    const auto discovered = vl::discover_layers(sources);
    std::optional<std::string> missing;
    const auto activated = vl::activate_layers(discovered, application, sources, missing);
    if (missing) {
        m.set_return(result_value(VK_ERROR_LAYER_NOT_PRESENT));
        return;
    }
    if (activated.empty()) {
        create_instance_core(m, info, output, nullptr);
        return;
    }
    create_layered_instance(m, info, output, discovered, activated);
}

void VulkanManager::terminator_vkCreateInstance(Marshaler& m) {
    // The trampoline set *pInstance to the instance it made; the chain passes
    // the same pointer down.
    const GuestAddr output = m.arg_ptr(2);
    std::optional<PendingObject> pending;
    if (output) {
        if (const auto prefilled = m.read_ptr(output); prefilled && prefilled.value()) {
            std::lock_guard lock(m_instance_mutex);
            if (const auto it = m_pending_instances.find(static_cast<GuestAddr>(prefilled.value()));
                it != m_pending_instances.end()) {
                pending = it->second;
            }
        }
    }
    create_instance_core(m, m.arg_ptr(0), output, pending ? &*pending : nullptr);
}

void VulkanManager::create_layered_instance(Marshaler& m, GuestAddr info, GuestAddr output,
                                            const std::vector<vl::LayerManifest>& discovered,
                                            const std::vector<vl::LayerManifest>& activated) {
    namespace layout = vulkan_instance_layout;
    const bool wide = m.cpu_is_64bit();
    if (!m_memory || !m_layer.load_library || !m_layer.get_proc_address || !m_layer.guest_call) {
        unimplemented_once("vkCreateInstance", "layers are enabled but no guest module services are attached");
        m.set_return(result_value(VK_ERROR_LAYER_NOT_PRESENT));
        return;
    }

    // Extensions: this driver's, or an enabled layer's that the loader knows
    // (LoaderApplicationInterface.md "Filtering Out Unknown Instance
    // Extension Names"; measured: an unknown name is refused even from a
    // layer). Checked before any layer library loads.
    std::set<std::string> own;
    for (const auto& [name, version] : instance_extension_list()) own.insert(name);
    std::vector<std::string> provided;
    for (const auto& layer : activated) {
        for (const auto& extension : layer.instance_extensions) {
            if (vl::known_instance_extension(extension.name)) provided.push_back(extension.name);
        }
    }
    const auto ext_count = m.memory().read_u32(info + layout::InstanceCreateInfo_enabledExtensionCount(wide));
    const auto ext_names = m.read_ptr(info + layout::InstanceCreateInfo_ppEnabledExtensionNames(wide));
    if (!ext_count || !ext_names || (ext_count.value() && !ext_names.value())) {
        m.set_return(result_value(VK_ERROR_EXTENSION_NOT_PRESENT));
        return;
    }
    for (u32 i = 0; i < ext_count.value(); ++i) {
        const auto name = name_at(m, ext_names.value(), i);
        if (!name || (!own.contains(*name) && std::ranges::find(provided, *name) == provided.end())) {
            m.set_return(result_value(VK_ERROR_EXTENSION_NOT_PRESENT));
            return;
        }
    }

    GuestScratch scratch(*m_memory, wide);
    if (!scratch.ok()) {
        m.set_return(result_value(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }

    // VITREO_VULKAN_DIAG: the layers this instance activates, top of the chain
    // first, so a run log says which layers a game ran with.
    static const bool diag = switches::vulkan::vulkan_diag.enabled();
    if (diag) {
        std::fprintf(stderr, "[vulkan] vkCreateInstance: %zu layer(s) active:", activated.size());
        for (const auto& layer : activated) {
            std::fprintf(stderr, " %s%s", layer.name.c_str(), layer.implicit ? "(implicit)" : "");
        }
        std::fprintf(stderr, "\n");
    }

    // Load from the bottom of the chain up, negotiating each as it loads.
    std::vector<LayerLibrary> libraries(activated.size());
    for (usize i = activated.size(); i-- > 0;) {
        LayerLibrary& library = libraries[i];
        library.manifest = activated[i];
        for (usize d = 0; d < discovered.size(); ++d) {
            if (discovered[d].name == activated[i].name && discovered[d].manifest_path == activated[i].manifest_path) {
                library.discovery_index = d;
                break;
            }
        }
        library.module = m_layer.load_library(library.manifest.library_path, kLayerLoadFlags);
        if (!library.module) {
            if (library.manifest.implicit) {
                std::fprintf(stderr, "[vulkan] implicit layer %s: library \"%s\" does not load; skipped\n",
                             library.manifest.name.c_str(), library.manifest.library_path.c_str());
                continue;
            }
            unload_layers(libraries);
            m.set_return(result_value(VK_ERROR_OUT_OF_HOST_MEMORY));
            return;
        }
        const auto function = [&](std::string_view vulkan_name, std::string_view fallback = {}) -> GuestAddr {
            const auto renamed = library.manifest.functions.find(std::string(vulkan_name));
            const std::string export_name = renamed != library.manifest.functions.end() ? renamed->second
                                                                                         : std::string(vulkan_name);
            GuestAddr address = m_layer.get_proc_address(library.module, export_name);
            if (!address && !fallback.empty()) address = m_layer.get_proc_address(library.module, fallback);
            return address;
        };
        u32 version = 0;
        if (const GuestAddr negotiate = function("vkNegotiateLoaderLayerInterfaceVersion")) {
            const GuestAddr request = scratch.alloc(ll::NegotiateLayerInterface_size(wide));
            if (!request || !scratch.word(request + ll::NegotiateLayerInterface_sType(wide),
                                          ll::negotiate_interface_struct) ||
                !scratch.word(request + ll::NegotiateLayerInterface_loaderLayerInterfaceVersion(wide),
                              ll::current_layer_interface_version)) {
                unload_layers(libraries);
                m.set_return(result_value(VK_ERROR_OUT_OF_HOST_MEMORY));
                return;
            }
            const auto status = static_cast<i32>(static_cast<u32>(call_guest(m, negotiate, {request})));
            const auto agreed = m.memory().read_u32(request + ll::NegotiateLayerInterface_loaderLayerInterfaceVersion(wide));
            version = status == VK_SUCCESS && agreed ? agreed.value() : 0;
            if (version >= 2) {
                library.gipa = m.read_ptr(request + ll::NegotiateLayerInterface_pfnGetInstanceProcAddr(wide)).value_or(0);
                library.gdpa = m.read_ptr(request + ll::NegotiateLayerInterface_pfnGetDeviceProcAddr(wide)).value_or(0);
                library.gpdpa =
                    m.read_ptr(request + ll::NegotiateLayerInterface_pfnGetPhysicalDeviceProcAddr(wide)).value_or(0);
            }
        } else {
            // Interface version 1 (or 0): the proc-address functions are exports.
            version = 1;
        }
        if (version >= ll::min_layer_interface_version && version <= ll::current_layer_interface_version) {
            if (!library.gipa) {
                library.gipa = function("vkGetInstanceProcAddr", library.manifest.name + "GetInstanceProcAddr");
            }
            if (!library.gdpa) {
                library.gdpa = function("vkGetDeviceProcAddr", library.manifest.name + "GetDeviceProcAddr");
            }
        }
        if (!library.gipa) {
            // "the loader will treat the layer as unusable and will not load it".
            std::fprintf(stderr, "[vulkan] layer %s: no compatible loader interface; not loaded\n",
                         library.manifest.name.c_str());
            if (m_layer.free_library) m_layer.free_library(library.module);
            library.module = 0;
        }
    }
    std::erase_if(libraries, [](const LayerLibrary& library) { return library.module == 0; });
    if (libraries.empty()) {
        create_instance_core(m, info, output, nullptr);
        return;
    }

    PendingObject pending;
    pending.dispatch = allocate_object(m, 0);
    pending.object = pending.dispatch ? allocate_object(m, pending.dispatch) : 0;
    pending.second = pending.object ? allocate_object(m, pending.dispatch) : 0;
    pending.layer_extensions = provided;
    const auto release = [&] {
        release_object(pending.second);
        release_object(pending.object);
        release_object(pending.dispatch);
    };
    if (!pending.second) {
        release();
        unload_layers(libraries);
        m.set_return(result_value(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }

    // The link list: one per layer, each naming the element below it.
    const usize n = libraries.size();
    const u32 link_size = ll::LayerInstanceLink_size(wide);
    const u32 node_size = ll::LayerInstanceCreateInfo_size(wide);
    const GuestAddr links = scratch.alloc(link_size * n);
    const GuestAddr nodes = scratch.alloc(node_size * 4);
    const GuestAddr copy = scratch.alloc(ll::InstanceCreateInfo_size(wide));
    const GuestAddr handle_slot = scratch.alloc(8);
    const GuestAddr create_name = scratch.string("vkCreateInstance");
    const GuestAddr term_gipa = terminator_address("vkGetInstanceProcAddr");
    const GuestAddr term_gpdpa = terminator_address("vk_layerGetPhysicalDeviceProcAddr");
    bool built = links && nodes && copy && handle_slot && create_name && term_gipa && term_gpdpa;
    for (usize k = 0; built && k < n; ++k) {
        const GuestAddr link = links + k * link_size;
        GuestAddr next_gpdpa = term_gpdpa;
        for (usize j = k + 1; j < n; ++j) {
            if (libraries[j].gpdpa) {
                next_gpdpa = libraries[j].gpdpa;
                break;
            }
        }
        built = scratch.ptr(link + ll::LayerInstanceLink_pNext(wide), k + 1 < n ? link + link_size : 0) &&
                scratch.ptr(link + ll::LayerInstanceLink_pfnNextGetInstanceProcAddr(wide),
                            k + 1 < n ? libraries[k + 1].gipa : term_gipa) &&
                scratch.ptr(link + ll::LayerInstanceLink_pfnNextGetPhysicalDeviceProcAddr(wide), next_gpdpa);
    }
    const auto app_next = m.read_ptr(info + layout::InstanceCreateInfo_pNext(wide));
    std::vector<Byte> header(ll::InstanceCreateInfo_size(wide));
    built = built && app_next && m.memory().read_bytes(info, header.data(), header.size()).is_ok() &&
            m.memory().write_bytes(copy, header.data(), header.size()).is_ok();
    const GuestAddr features = nodes, device_callback = nodes + node_size, data = nodes + 2 * node_size,
                    link_node = nodes + 3 * node_size;
    const auto node = [&](GuestAddr at, GuestAddr next, u32 function) {
        return scratch.word(at + ll::LayerInstanceCreateInfo_sType(wide), ll::loader_instance_create_info_type) &&
               scratch.ptr(at + ll::LayerInstanceCreateInfo_pNext(wide), next) &&
               scratch.word(at + ll::LayerInstanceCreateInfo_function(wide), function);
    };
    built = built && node(features, device_callback, ll::loader_features) &&
            scratch.word(features + ll::LayerInstanceCreateInfo_u_loaderFeatures(wide),
                         ll::loader_feature_physical_device_sorting) &&
            node(device_callback, data, ll::loader_layer_create_device_callback) &&
            scratch.ptr(device_callback + ll::LayerInstanceCreateInfo_u_layerDevice_pfnLayerCreateDevice(wide),
                        internal_address(std::string(kLoaderPrefix) + "vkLayerCreateDevice")) &&
            scratch.ptr(device_callback + ll::LayerInstanceCreateInfo_u_layerDevice_pfnLayerDestroyDevice(wide),
                        internal_address(std::string(kLoaderPrefix) + "vkLayerDestroyDevice")) &&
            node(data, link_node, ll::loader_data_callback) &&
            scratch.ptr(data + ll::LayerInstanceCreateInfo_u_pfnSetInstanceLoaderData(wide),
                        internal_address(std::string(kLoaderPrefix) + "vkSetInstanceLoaderData")) &&
            node(link_node, app_next ? app_next.value() : 0, ll::layer_link_info) &&
            scratch.ptr(link_node + ll::LayerInstanceCreateInfo_u_pLayerInfo(wide), links) &&
            scratch.ptr(copy + ll::InstanceCreateInfo_pNext(wide), features) &&
            scratch.ptr(handle_slot, pending.object);
    if (!built) {
        release();
        unload_layers(libraries);
        m.set_return(result_value(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }

    {
        std::lock_guard lock(m_instance_mutex);
        m_pending_instances[pending.object] = pending;
    }
    const GuestAddr create = static_cast<GuestAddr>(call_guest(m, libraries.front().gipa, {0, create_name}));
    const i32 result = create ? static_cast<i32>(static_cast<u32>(
                                    call_guest(m, create, {copy, m.arg_ptr(1), handle_slot})))
                              : VK_ERROR_INITIALIZATION_FAILED;
    bool created = false;
    {
        std::lock_guard lock(m_instance_mutex);
        m_pending_instances.erase(pending.object);
        created = m_instances.contains(pending.object);
    }
    if (result != VK_SUCCESS || !created) {
        if (created) destroy_instance_core(pending.object, true);
        release();
        unload_layers(libraries);
        m.set_return(result_value(result != VK_SUCCESS ? result : VK_ERROR_INITIALIZATION_FAILED));
        return;
    }

    // The instance dispatch table: each instance-level command as the first
    // layer's vkGetInstanceProcAddr resolves it.
    auto chain = std::make_shared<InstanceChain>();
    chain->instance = pending.object;
    chain->physical = pending.second;
    chain->dispatch = pending.dispatch;
    chain->table.assign(m_exports.size(), 0);
    const GuestAddr name_buffer = scratch.alloc(256, 1);
    for (u32 index = 0; name_buffer && index < m_exports.size(); ++index) {
        if (!instance_level(m_exports[index].kind)) continue;
        std::array<Byte, 256> text{};
        std::copy_n(m_exports[index].name.begin(), std::min<usize>(m_exports[index].name.size(), 255), text.begin());
        if (m.memory().write_bytes(name_buffer, text.data(), text.size()).is_err()) break;
        chain->table[index] =
            static_cast<GuestAddr>(call_guest(m, libraries.front().gipa, {pending.object, name_buffer}));
    }
    chain->layers = std::move(libraries);
    {
        std::unique_lock lock(m_chain_mutex);
        m_instance_chains[chain->dispatch] = chain;
        m_chain_count.fetch_add(1, std::memory_order_release);
    }
    (void)m.write_ptr(output, pending.object);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyInstance(Marshaler& m) {
    const GuestAddr instance = m.arg_ptr(0);
    if (instance == 0) return;  // pAllocator: not called
    const auto chain = instance_chain_for(m, instance);
    if (!chain) {
        destroy_instance_core(instance, false);
        return;
    }
    const auto it = m_export_index.find("vkDestroyInstance");
    GuestAddr destroy = it != m_export_index.end() ? chain->table[it->second] : 0;
    if (!destroy) destroy = terminator_address("vkDestroyInstance");
    (void)call_guest(m, destroy, {instance, m.arg_ptr(1)});
    {
        std::unique_lock lock(m_chain_mutex);
        if (m_instance_chains.erase(chain->dispatch)) m_chain_count.fetch_sub(1, std::memory_order_release);
    }
    unload_layers(chain->layers);
    release_object(chain->physical);
    release_object(chain->instance);
    release_object(chain->dispatch);
}

void VulkanManager::terminator_vkDestroyInstance(Marshaler& m) {
    if (const GuestAddr instance = m.arg_ptr(0)) destroy_instance_core(instance, true);
}

void VulkanManager::destroy_instance_core(GuestAddr instance, bool terminator) {
    std::lock_guard lock(m_instance_mutex);
    const auto it = m_instances.find(instance);
    if (it == m_instances.end()) return;
    std::erase_if(m_surfaces, [instance](const auto& entry) { return entry.second.instance == instance; });
    const InstanceState state = it->second;
    m_instances.erase(it);
    // A layered instance's objects belong to its trampoline, which releases
    // them once the whole chain has returned.
    if (state.layered && terminator) return;
    release_object(state.physical_device);
    release_object(instance);
    release_object(state.dispatch);
}

void VulkanManager::loader_vkSetInstanceLoaderData(Marshaler& m) {
    // VkResult vkSetInstanceLoaderData(VkInstance, void* object): give a
    // dispatchable object a layer created the instance's dispatch key.
    const auto key = m.read_ptr(m.arg_ptr(0));
    if (!m.arg_ptr(0) || !m.arg_ptr(1) || !key || m.write_ptr(m.arg_ptr(1), key.value()).is_err()) {
        m.set_return(result_value(VK_ERROR_INITIALIZATION_FAILED));
        return;
    }
    m.set_return(VK_SUCCESS);
}

void VulkanManager::loader_vkSetDeviceLoaderData(Marshaler& m) {
    const auto key = m.read_ptr(m.arg_ptr(0));
    if (!m.arg_ptr(0) || !m.arg_ptr(1) || !key || m.write_ptr(m.arg_ptr(1), key.value()).is_err()) {
        m.set_return(result_value(VK_ERROR_INITIALIZATION_FAILED));
        return;
    }
    m.set_return(VK_SUCCESS);
}

void VulkanManager::loader_vkLayerCreateDevice(Marshaler& m) {
    // vk_layer.h declares VK_LOADER_LAYER_CREATE_DEVICE_CALLBACK, which the
    // Windows loader chains (measured), but no Khronos document states what
    // its pfnLayerCreateDevice does.
    unimplemented_once("vkLayerCreateDevice", "VK_LOADER_LAYER_CREATE_DEVICE_CALLBACK has no documented contract");
    m.set_return(result_value(VK_ERROR_INITIALIZATION_FAILED));
}

void VulkanManager::loader_vkLayerDestroyDevice(Marshaler&) {
    unimplemented_once("vkLayerDestroyDevice", "VK_LOADER_LAYER_CREATE_DEVICE_CALLBACK has no documented contract");
}

// =============================================================================
// Procedure addresses
// =============================================================================

void VulkanManager::impl_vkGetInstanceProcAddr(Marshaler& m) {
    // PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance, const char* pName)
    resolve_proc_addr(m, true);
}

void VulkanManager::impl_vkGetDeviceProcAddr(Marshaler& m) {
    // PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice, const char* pName)
    resolve_proc_addr(m, false);
}

void VulkanManager::resolve_proc_addr(Marshaler& m, bool instance_query) {
    const GuestAddr object = m.arg_ptr(0);
    const GuestAddr name_ptr = m.arg_ptr(1);
    m.set_return(0);
    if (name_ptr == 0 || m_registry == nullptr) return;
    const auto name_result = m.read_ansi_string(name_ptr);
    if (name_result.is_err()) return;
    const std::string& name = name_result.value();

    if (!instance_query && object) {
        // A device with a chain: the chain answers, except for the commands
        // whose trampoline the loader must run -- vkGetDeviceProcAddr, and
        // those that return new dispatchable objects (which get the
        // device's key there) or end the device (measured: Windows hands
        // out the export for vkGetDeviceQueue, vkGetDeviceQueue2,
        // vkAllocateCommandBuffers and vkDestroyDevice).
        if (const auto chain = device_chain_for(m, object)) {
            if (name == "vkGetDeviceProcAddr" || name == "vkGetDeviceQueue" || name == "vkGetDeviceQueue2" ||
                name == "vkAllocateCommandBuffers" || name == "vkDestroyDevice") {
                m.set_return(export_address(name));
            } else {
                m.set_return(call_guest(m, chain->instance->layers.front().gdpa, {object, name_ptr}) &
                             (m.cpu_is_64bit() ? ~u64{0} : u64{0xFFFFFFFF}));
            }
            return;
        }
    }
    std::string resolved = name;
    if (resolve_allowed(object, instance_query, resolved)) {
        if (const GuestAddr address = export_address(resolved)) {
            VITREO_TRACE("[vulkan] procaddr(\"%s\") -> 0x%llx\n", name.c_str(), static_cast<unsigned long long>(address));
            m.set_return(address);
            return;
        }
    }
    if (instance_query && object) {
        if (const auto chain = instance_chain_for(m, object)) {
            // Not this implementation's command: the layers may provide it.
            const u64 address = call_guest(m, chain->layers.front().gipa, {object, name_ptr}) &
                                (m.cpu_is_64bit() ? ~u64{0} : u64{0xFFFFFFFF});
            if (address) {
                m.set_return(address);
                return;
            }
            // A device-extension command an enabled layer's manifest lists:
            // the loader's generic device trampoline (measured non-NULL).
            for (const auto& layer : chain->layers) {
                for (const auto& extension : layer.manifest.device_extensions) {
                    if (std::ranges::find(extension.entrypoints, name) != extension.entrypoints.end()) {
                        m.set_return(unknown_slot_address(name));
                        return;
                    }
                }
            }
        }
    }
    // VITREO_VULKAN_DIAG names every lookup answered with NULL: a missing entry
    // point a caller requires is otherwise silent until it fails later.
    static const bool diag = switches::vulkan::vulkan_diag.enabled();
    if (diag) {
        std::fprintf(stderr, "[vulkan] %s(\"%s\") -> NULL\n",
                     instance_query ? "vkGetInstanceProcAddr" : "vkGetDeviceProcAddr", name.c_str());
    }
}

void VulkanManager::terminator_vkGetInstanceProcAddr(Marshaler& m) { resolve_terminator_proc_addr(m, true); }

void VulkanManager::terminator_vkGetDeviceProcAddr(Marshaler& m) { resolve_terminator_proc_addr(m, false); }

void VulkanManager::resolve_terminator_proc_addr(Marshaler& m, bool instance_query) {
    const GuestAddr object = m.arg_ptr(0);
    m.set_return(0);
    if (!m.arg_ptr(1) || !m_registry) return;
    const auto name_result = m.read_ansi_string(m.arg_ptr(1));
    if (!name_result) return;
    std::string name = name_result.value();
    if (instance_query) {
        // LoaderLayerInterface.md "Layer Conventions and Rules": the loader
        // answers vkCreateInstance whatever `instance` is, and "older layer
        // libraries may expect that vkGetInstanceProcAddr ignore `instance`
        // when `pName` is `vkCreateDevice`" (interface-version-1 layers ask
        // the next link for it with a NULL instance).
        if (name == "vkGetInstanceProcAddr" || name == "vkCreateInstance" || name == "vkCreateDevice") {
            m.set_return(terminator_address(name));
            return;
        }
        if (!object) return;
        if (name == "vk_layerGetPhysicalDeviceProcAddr" || name == "vkGetDeviceProcAddr") {
            std::lock_guard lock(m_instance_mutex);
            if (m_instances.contains(object)) m.set_return(terminator_address(name));
            return;
        }
    } else if (name == "vkGetDeviceProcAddr") {
        m.set_return(terminator_address(name));
        return;
    }
    if (resolve_allowed(object, instance_query, name)) m.set_return(terminator_address(name));
}

void VulkanManager::terminator_vk_layerGetPhysicalDeviceProcAddr(Marshaler& m) {
    // PFN_vkVoidFunction vk_layerGetPhysicalDeviceProcAddr(VkInstance, const char*):
    // only physical-device commands (LoaderLayerInterface.md).
    m.set_return(0);
    const GuestAddr object = m.arg_ptr(0);
    if (!object || !m.arg_ptr(1)) return;
    const auto name_result = m.read_ansi_string(m.arg_ptr(1));
    if (!name_result || dispatch_kind(name_result.value()) != DispatchKind::PhysicalDevice) return;
    std::string name = name_result.value();
    if (resolve_allowed(object, true, name)) m.set_return(terminator_address(name));
}

void VulkanManager::unknown_device_command(Marshaler& m, u32 slot) {
    std::string name;
    {
        std::lock_guard lock(m_address_mutex);
        if (slot < m_unknown_names.size()) name = m_unknown_names[slot];
    }
    const auto chain = name.empty() ? nullptr : device_chain_for(m, m.arg_ptr(0));
    GuestAddr target = 0;
    if (chain) {
        {
            std::shared_lock lock(m_chain_mutex);
            if (const auto it = chain->unknown.find(slot); it != chain->unknown.end()) target = it->second;
        }
        if (!target && m_memory) {
            GuestScratch scratch(*m_memory, m.cpu_is_64bit(), 0x1000);
            const GuestAddr text = scratch.string(name);
            target = text ? static_cast<GuestAddr>(
                                call_guest(m, chain->instance->layers.front().gdpa, {chain->device, text}))
                          : 0;
            std::unique_lock lock(m_chain_mutex);
            chain->unknown[slot] = target;
        }
    }
    cpu::CpuState* cpu = m.cpu();
    if (target && cpu) {
        cpu->rip = target;
        cpu->thunk_control_transfer = true;
        return;
    }
    // No layer or driver implements it: the Windows trampoline would call
    // through a NULL dispatch slot.
    if (!m.raise_access_violation(false, 0)) m.set_return(0);
}

// =============================================================================
// Device
// =============================================================================

void VulkanManager::impl_vkCreateDevice(Marshaler& m) {
    // VkResult vkCreateDevice(VkPhysicalDevice, const VkDeviceCreateInfo*,
    //                         const VkAllocationCallbacks*, VkDevice*)
    if (const auto chain = instance_chain_for(m, m.arg_ptr(0)); chain && m.arg_ptr(1) && m.arg_ptr(3)) {
        create_layered_device(m, chain);
        return;
    }
    create_device_core(m, nullptr);
}

void VulkanManager::terminator_vkCreateDevice(Marshaler& m) {
    std::optional<PendingObject> pending;
    if (const GuestAddr output = m.arg_ptr(3)) {
        if (const auto prefilled = m.read_ptr(output); prefilled && prefilled.value()) {
            std::lock_guard lock(m_queue_mutex);
            if (const auto it = m_pending_devices.find(static_cast<GuestAddr>(prefilled.value()));
                it != m_pending_devices.end()) {
                pending = it->second;
            }
        }
    }
    create_device_core(m, pending ? &*pending : nullptr);
}

void VulkanManager::create_layered_device(Marshaler& m, const std::shared_ptr<InstanceChain>& chain) {
    const bool wide = m.cpu_is_64bit();
    const GuestAddr physical = m.arg_ptr(0);
    const GuestAddr info = m.arg_ptr(1);
    const GuestAddr output = m.arg_ptr(3);
    (void)m.write_ptr(output, 0);

    // Extensions: this device's or an enabled layer's (checked before the
    // chain runs; measured VK_ERROR_EXTENSION_NOT_PRESENT).
    std::set<std::string> own;
    for (const auto& [name, version] : device_extension_list()) own.insert(name);
    std::vector<std::string> provided;
    for (const auto& layer : chain->layers) {
        for (const auto& extension : layer.manifest.device_extensions) provided.push_back(extension.name);
    }
    const auto ext_count = m.memory().read_u32(info + ll::DeviceCreateInfo_enabledExtensionCount(wide));
    const auto ext_names = m.read_ptr(info + ll::DeviceCreateInfo_ppEnabledExtensionNames(wide));
    if (!ext_count || !ext_names || (ext_count.value() && !ext_names.value())) {
        m.set_return(vulkan_instance_layout::validation_failed);
        return;
    }
    for (u32 i = 0; i < ext_count.value(); ++i) {
        const auto name = name_at(m, ext_names.value(), i);
        if (!name || (!own.contains(*name) && std::ranges::find(provided, *name) == provided.end())) {
            m.set_return(result_value(VK_ERROR_EXTENSION_NOT_PRESENT));
            return;
        }
    }

    GuestScratch scratch(*m_memory, wide);
    PendingObject pending;
    pending.dispatch = allocate_object(m, 0);
    pending.object = pending.dispatch ? allocate_object(m, pending.dispatch) : 0;
    pending.layer_extensions = provided;
    const auto release = [&] {
        release_object(pending.object);
        release_object(pending.dispatch);
    };
    const auto& layers = chain->layers;
    const usize n = layers.size();
    const u32 link_size = ll::LayerDeviceLink_size(wide);
    const u32 node_size = ll::LayerDeviceCreateInfo_size(wide);
    const GuestAddr links = scratch.alloc(link_size * n);
    const GuestAddr nodes = scratch.alloc(node_size * 2);
    const GuestAddr copy = scratch.alloc(ll::DeviceCreateInfo_size(wide));
    const GuestAddr handle_slot = scratch.alloc(8);
    const GuestAddr create_name = scratch.string("vkCreateDevice");
    const GuestAddr term_gipa = terminator_address("vkGetInstanceProcAddr");
    const GuestAddr term_gdpa = terminator_address("vkGetDeviceProcAddr");
    bool built = scratch.ok() && pending.object && links && nodes && copy && handle_slot && create_name &&
                 term_gipa && term_gdpa;
    for (usize k = 0; built && k < n; ++k) {
        const GuestAddr link = links + k * link_size;
        GuestAddr next_gdpa = term_gdpa;
        for (usize j = k + 1; j < n; ++j) {
            if (layers[j].gdpa) {
                next_gdpa = layers[j].gdpa;
                break;
            }
        }
        built = scratch.ptr(link + ll::LayerDeviceLink_pNext(wide), k + 1 < n ? link + link_size : 0) &&
                scratch.ptr(link + ll::LayerDeviceLink_pfnNextGetInstanceProcAddr(wide),
                            k + 1 < n ? layers[k + 1].gipa : term_gipa) &&
                scratch.ptr(link + ll::LayerDeviceLink_pfnNextGetDeviceProcAddr(wide), next_gdpa);
    }
    const auto app_next = m.read_ptr(info + ll::DeviceCreateInfo_pNext(wide));
    std::vector<Byte> header(ll::DeviceCreateInfo_size(wide));
    built = built && app_next && m.memory().read_bytes(info, header.data(), header.size()).is_ok() &&
            m.memory().write_bytes(copy, header.data(), header.size()).is_ok();
    const GuestAddr data = nodes, link_node = nodes + node_size;
    built = built && scratch.word(data + ll::LayerDeviceCreateInfo_sType(wide), ll::loader_device_create_info_type) &&
            scratch.ptr(data + ll::LayerDeviceCreateInfo_pNext(wide), link_node) &&
            scratch.word(data + ll::LayerDeviceCreateInfo_function(wide), ll::loader_data_callback) &&
            scratch.ptr(data + ll::LayerDeviceCreateInfo_u_pfnSetDeviceLoaderData(wide),
                        internal_address(std::string(kLoaderPrefix) + "vkSetDeviceLoaderData")) &&
            scratch.word(link_node + ll::LayerDeviceCreateInfo_sType(wide), ll::loader_device_create_info_type) &&
            scratch.ptr(link_node + ll::LayerDeviceCreateInfo_pNext(wide), app_next ? app_next.value() : 0) &&
            scratch.word(link_node + ll::LayerDeviceCreateInfo_function(wide), ll::layer_link_info) &&
            scratch.ptr(link_node + ll::LayerDeviceCreateInfo_u_pLayerInfo(wide), links) &&
            scratch.ptr(copy + ll::DeviceCreateInfo_pNext(wide), data) && scratch.ptr(handle_slot, pending.object);
    if (!built) {
        release();
        m.set_return(result_value(VK_ERROR_OUT_OF_HOST_MEMORY));
        return;
    }
    {
        std::lock_guard lock(m_queue_mutex);
        m_pending_devices[pending.object] = pending;
    }
    const GuestAddr create = static_cast<GuestAddr>(call_guest(m, layers.front().gipa, {chain->instance, create_name}));
    const i32 result = create ? static_cast<i32>(static_cast<u32>(
                                    call_guest(m, create, {physical, copy, m.arg_ptr(2), handle_slot})))
                              : VK_ERROR_INITIALIZATION_FAILED;
    bool created = false;
    GuestAddr queue = 0;
    {
        std::lock_guard lock(m_queue_mutex);
        m_pending_devices.erase(pending.object);
        if (const auto it = m_devices.find(pending.object); it != m_devices.end()) {
            created = true;
            queue = static_cast<GuestAddr>(it->second.queue_handle);
        }
    }
    if (result != VK_SUCCESS || !created) {
        if (created) {
            destroy_device_core(pending.object, true);
            release_object(queue);
        }
        release();
        m.set_return(result_value(result != VK_SUCCESS ? result : VK_ERROR_INITIALIZATION_FAILED));
        return;
    }

    // The device dispatch table: each device-level command as the first
    // layer's vkGetDeviceProcAddr resolves it.
    auto device_chain = std::make_shared<DeviceChain>();
    device_chain->device = pending.object;
    device_chain->dispatch = pending.dispatch;
    device_chain->instance = chain;
    device_chain->table.assign(m_exports.size(), 0);
    const GuestAddr name_buffer = scratch.alloc(256, 1);
    for (u32 index = 0; name_buffer && index < m_exports.size(); ++index) {
        const DispatchKind kind = m_exports[index].kind;
        if (kind != DispatchKind::Device && kind != DispatchKind::Queue && kind != DispatchKind::CommandBuffer) continue;
        std::array<Byte, 256> text{};
        std::copy_n(m_exports[index].name.begin(), std::min<usize>(m_exports[index].name.size(), 255), text.begin());
        if (m.memory().write_bytes(name_buffer, text.data(), text.size()).is_err()) break;
        device_chain->table[index] =
            static_cast<GuestAddr>(call_guest(m, layers.front().gdpa, {pending.object, name_buffer}));
    }
    {
        std::unique_lock lock(m_chain_mutex);
        m_device_chains[device_chain->dispatch] = device_chain;
        m_chain_count.fetch_add(1, std::memory_order_release);
    }
    (void)m.write_ptr(output, pending.object);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyDevice(Marshaler& m) {
    const GuestAddr device = m.arg_ptr(0);
    const auto chain = device ? device_chain_for(m, device) : nullptr;
    if (!chain) {
        destroy_device_core(device, false);
        return;
    }
    GuestAddr queue = 0;
    {
        std::lock_guard lock(m_queue_mutex);
        if (const auto it = m_devices.find(device); it != m_devices.end()) {
            queue = static_cast<GuestAddr>(it->second.queue_handle);
        }
    }
    const auto it = m_export_index.find("vkDestroyDevice");
    GuestAddr destroy = it != m_export_index.end() ? chain->table[it->second] : 0;
    if (!destroy) destroy = terminator_address("vkDestroyDevice");
    (void)call_guest(m, destroy, {device, m.arg_ptr(1)});
    {
        std::unique_lock lock(m_chain_mutex);
        if (m_device_chains.erase(chain->dispatch)) m_chain_count.fetch_sub(1, std::memory_order_release);
    }
    release_object(queue);
    release_object(chain->device);
    release_object(chain->dispatch);
}

void VulkanManager::terminator_vkDestroyDevice(Marshaler& m) { destroy_device_core(m.arg_ptr(0), true); }

bool VulkanManager::layered_object_call(Marshaler& m, std::string_view command) {
    const auto chain = device_chain_for(m, m.arg_ptr(0));
    if (!chain) return false;
    const auto it = m_export_index.find(std::string(command));
    GuestAddr target = it != m_export_index.end() ? chain->table[it->second] : 0;
    if (!target) target = terminator_address(command);
    const bool wide = m.cpu_is_64bit();
    if (command == "vkGetDeviceQueue") {
        (void)call_guest(m, target, {m.arg_ptr(0), m.arg32(1), m.arg32(2), m.arg_ptr(3)});
        if (const auto queue = m.read_ptr(m.arg_ptr(3)); queue && queue.value()) {
            (void)m.write_ptr(queue.value(), chain->dispatch);
        }
        return true;
    }
    if (command == "vkGetDeviceQueue2") {
        (void)call_guest(m, target, {m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2)});
        if (const auto queue = m.read_ptr(m.arg_ptr(2)); queue && queue.value()) {
            (void)m.write_ptr(queue.value(), chain->dispatch);
        }
        return true;
    }
    const u64 result = call_guest(m, target, {m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2)});
    if (static_cast<u32>(result) == VK_SUCCESS) {
        const u32 count =
            m.memory().read_u32(m.arg_ptr(1) + ll::CommandBufferAllocateInfo_commandBufferCount(wide)).value_or(0);
        for (u32 i = 0; i < count; ++i) {
            if (const auto buffer = m.read_ptr(m.arg_ptr(2) + u64{i} * (wide ? 8 : 4)); buffer && buffer.value()) {
                (void)m.write_ptr(buffer.value(), chain->dispatch);
            }
        }
    }
    m.set_return(static_cast<u32>(result));
    return true;
}

void VulkanManager::impl_vkEnumerateDeviceExtensionProperties(Marshaler& m) {
    // A layer name is answered from that layer's manifest, enabled or not
    // (measured; an unknown name is an empty list with VK_SUCCESS).
    if (const GuestAddr layer = m.arg_ptr(1)) {
        std::vector<std::pair<std::string, u32>> list;
        const auto layers = vl::discover_layers(discovery_sources(m.cpu_is_64bit()));
        if (const auto name = m.read_ansi_string(layer, 256)) {
            if (const vl::LayerManifest* found = vl::find_layer(layers, name.value())) {
                for (const auto& extension : vl::layer_extensions(layers, *found, true)) {
                    list.emplace_back(extension.name, extension.spec_version);
                }
            }
        }
        write_extensions(m, m.arg_ptr(2), m.arg_ptr(3), list);
        return;
    }
    if (const auto it = m_export_index.find("vkEnumerateDeviceExtensionProperties");
        it != m_export_index.end() && route_to_chain(m, it->second)) {
        return;
    }
    write_extensions(m, m.arg_ptr(2), m.arg_ptr(3), device_extension_list());
}

void VulkanManager::terminator_vkEnumerateDeviceExtensionProperties(Marshaler& m) {
    write_extensions(m, m.arg_ptr(2), m.arg_ptr(3),
                     m.arg_ptr(1) ? std::vector<std::pair<std::string, u32>>{} : device_extension_list());
}

void VulkanManager::impl_vkEnumerateDeviceLayerProperties(Marshaler& m) {
    // Device layers are deprecated: the instance's enabled layers, in chain
    // order (measured).
    std::vector<vl::LayerManifest> layers;
    if (const auto chain = instance_chain_for(m, m.arg_ptr(0))) {
        for (const auto& layer : chain->layers) layers.push_back(layer.manifest);
    }
    write_layer_properties(m, m.arg_ptr(1), m.arg_ptr(2), layers);
}

void VulkanManager::impl_vkGetDeviceQueue(Marshaler& m) {
    if (layered_object_call(m, "vkGetDeviceQueue")) return;
    terminator_vkGetDeviceQueue(m);
}

void VulkanManager::impl_vkGetDeviceQueue2(Marshaler& m) {
    if (layered_object_call(m, "vkGetDeviceQueue2")) return;
    terminator_vkGetDeviceQueue2(m);
}

void VulkanManager::impl_vkAllocateCommandBuffers(Marshaler& m) {
    if (layered_object_call(m, "vkAllocateCommandBuffers")) return;
    terminator_vkAllocateCommandBuffers(m);
}

} // namespace vitreo::winapi::vulkan
