// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9.cpp
/// @brief D3D9 guest COM object model and the IDirect3D9 factory interface.

#include "winapi/graphics/d3d9/d3d9_state.hpp"
#include "vitreo/com_iids.hpp"
#include "winapi/graphics/d3d9/d3d9_switches.hpp"
#include "winapi/graphics/d3d9/d3d9_in_chain.hpp"
#include "winapi/graphics/d3d9/d3d9_frame_dump.hpp"
#include "winapi/graphics/d3d9/d3d9_resources_internal.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "vitreo/graphics_iids.hpp"
#include "winapi/graphics/d3d9/d3d9ex_sdk.hpp"

#include <algorithm>
#include <cmath>
#include <vitreo/virtual_tsc.hpp>
#include <cstdio>
#include <unistd.h>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <utility>

namespace vitreo::winapi::inline d3d9 {
namespace {

/// Object memory and vtables live in one region. Each object occupies a fixed
/// slot whose first pointer-sized word is its vtable, which is all a guest may
/// legitimately read from a COM object it did not allocate.
///
/// 1 MiB (~4080 slots) is not enough: one load creates thousands of
/// Texture and Surface objects (one Surface per mip level).
/// 16 MiB gives ~65k slots; released addresses are also recycled so long
/// sessions do not keep bumping forever.
constexpr usize STORAGE_SIZE = 0x1000000;
constexpr usize OBJECT_STRIDE = 0x100;
constexpr usize VTABLE_AREA = 0x1000;
constexpr GuestAddr STORAGE_MIN = 0x62000000;
constexpr GuestAddr STORAGE_MAX = 0x6E000000;

constexpr GuestAddr LOCK_REGION_MIN = 0x50000000;
/// Preferred window ends here (256 MiB). Search continues below the TEB
/// island when this range is full -- CreateVertexBuffer must not fail
/// while the process still has user VA (Learn: E_OUTOFMEMORY / D3DERR_).
constexpr GuestAddr LOCK_REGION_PREFERRED_END = 0x60000000;
constexpr GuestAddr LOCK_REGION_SEARCH_END = 0x7F000000;
/// Where the search goes on when that range is full too: the address space
/// above 2 GiB, which only a large-address-aware image is given (GuestMemory
/// ends at the process's highest user address), then the space below the
/// window. Address space the process may use is never "out of memory".
constexpr GuestAddr LOCK_REGION_HIGH_MIN = 0x80000000;
constexpr GuestAddr LOCK_REGION_LOW_MIN = 0x00010000;

constexpr u32 D3DADAPTER_IDENTIFIER9_SIZE = 1100;
constexpr u32 D3DENUM_WHQL_LEVEL = 0x2;
constexpr u32 PRIMARY_MONITOR_HANDLE = 0x000D0001;

using d3d9_resources_detail::d3d9_texture_lifetime_diag_enabled;

using GuidBytes = std::array<u8, 16>;

constexpr GuidBytes IID_IUNKNOWN = guid_to_le_bytes(kIID_IUnknown);
constexpr GuidBytes IID_IDIRECT3D9{
    0xCA, 0xCB, 0xBD, 0x81, 0xD4, 0x64, 0x6D, 0x42,
    0xAE, 0x8D, 0xAD, 0x01, 0x47, 0xF4, 0x27, 0x5C};
constexpr GuidBytes IID_IDIRECT3DDEVICE9 = guid_to_le_bytes(kIID_IDirect3DDevice9);
constexpr GuidBytes IID_IDIRECT3DSWAPCHAIN9{
    0xF2, 0x50, 0x49, 0x79, 0xFC, 0xAD, 0x8A, 0x45,
    0x90, 0x5E, 0x10, 0xA1, 0x0B, 0x0B, 0x50, 0x3B};
constexpr GuidBytes IID_IDIRECT3DRESOURCE9{
    0x5D, 0xC0, 0xEE, 0x05, 0x7D, 0x8F, 0x62, 0x43,
    0xB9, 0x99, 0xD1, 0xBA, 0xF3, 0x57, 0xC7, 0x04};
constexpr GuidBytes IID_IDIRECT3DSURFACE9 = guid_to_le_bytes(kIID_IDirect3DSurface9);
constexpr GuidBytes IID_IDIRECT3DBASETEXTURE9{
    0x7E, 0xA8, 0x0C, 0x58, 0x3C, 0x1D, 0x54, 0x4D,
    0x99, 0x1D, 0xB7, 0xD3, 0xE3, 0xC2, 0x98, 0xCE};
constexpr GuidBytes IID_IDIRECT3DTEXTURE9{
    0x27, 0x12, 0xC3, 0x85, 0xE5, 0x3D, 0x00, 0x4F,
    0x9B, 0x3A, 0xF1, 0x1A, 0xC3, 0x8C, 0x18, 0xB5};
constexpr GuidBytes IID_IDIRECT3DVERTEXBUFFER9{
    0xB5, 0xB1, 0x4B, 0xB6, 0x70, 0xFD, 0xF6, 0x4D,
    0xBF, 0x91, 0x19, 0xD0, 0xA1, 0x24, 0x55, 0xE3};
constexpr GuidBytes IID_IDIRECT3DINDEXBUFFER9{
    0x5E, 0xD6, 0x9D, 0x7C, 0xF7, 0xD3, 0x29, 0x45,
    0xAC, 0xEE, 0x78, 0x58, 0x30, 0xAC, 0xDE, 0x35};
constexpr GuidBytes IID_IDIRECT3DVERTEXSHADER9{
    0x7E, 0x55, 0xC5, 0xEF, 0x65, 0x62, 0x13, 0x46,
    0x8A, 0x94, 0x43, 0x85, 0x78, 0x89, 0xEB, 0x36};
constexpr GuidBytes IID_IDIRECT3DPIXELSHADER9{
    0xDC, 0xDB, 0x3B, 0x6D, 0x02, 0x5B, 0x15, 0x44,
    0xB8, 0x52, 0xCE, 0x5E, 0x8B, 0xCC, 0xB2, 0x89};
constexpr GuidBytes IID_IDIRECT3DSTATEBLOCK9{
    0xE5, 0x4F, 0x7C, 0xB0, 0x0D, 0x31, 0xA8, 0x4B,
    0xA2, 0x3C, 0x4F, 0x0F, 0x20, 0x6F, 0x21, 0x8B};
constexpr GuidBytes IID_IDIRECT3DVERTEXDECLARATION9{
    0x9C, 0xC5, 0x13, 0xDD, 0xFA, 0x36, 0x98, 0x40,
    0xA8, 0xFB, 0xC7, 0xED, 0x39, 0xDC, 0x85, 0x46};
constexpr GuidBytes IID_IDIRECT3DCUBETEXTURE9{
    0x81, 0x2F, 0xF3, 0xFF, 0x53, 0xD9, 0x3A, 0x47,
    0x92, 0x23, 0x93, 0xD6, 0x52, 0xAB, 0xA9, 0x3F};
constexpr GuidBytes IID_IDIRECT3DQUERY9{
    0x60, 0x14, 0x77, 0xD9, 0x95, 0xA6, 0x26, 0x4F,
    0xBB, 0xD3, 0x27, 0xB8, 0x40, 0xB5, 0x41, 0xCC};
// {2518526C-E789-4111-A7B9-47EF328D13E6}
constexpr GuidBytes IID_IDIRECT3DVOLUMETEXTURE9{
    0x6C, 0x52, 0x18, 0x25, 0x89, 0xE7, 0x11, 0x41,
    0xA7, 0xB9, 0x47, 0xEF, 0x32, 0x8D, 0x13, 0xE6};
// {24F416E6-1F67-4AA7-B88E-D33F6F3128A1}
constexpr GuidBytes IID_IDIRECT3DVOLUME9{
    0xE6, 0x16, 0xF4, 0x24, 0x67, 0x1F, 0xA7, 0x4A,
    0xB8, 0x8E, 0xD3, 0x3F, 0x6F, 0x31, 0x28, 0xA1};

/// IIDs a QueryInterface on @p iface must accept, terminated by nullptr.
const GuidBytes* const* accepted_iids(D3D9InterfaceId iface) {
    static const GuidBytes* d3d9[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3D9, nullptr};
    static const GuidBytes* device[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DDEVICE9, nullptr};
    static const GuidBytes* swap_chain[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DSWAPCHAIN9, nullptr};
    static const GuidBytes* surface[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DRESOURCE9, &IID_IDIRECT3DSURFACE9,
        nullptr};
    static const GuidBytes* texture[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DRESOURCE9, &IID_IDIRECT3DBASETEXTURE9,
        &IID_IDIRECT3DTEXTURE9, nullptr};
    static const GuidBytes* cube_texture[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DRESOURCE9, &IID_IDIRECT3DBASETEXTURE9,
        &IID_IDIRECT3DCUBETEXTURE9, nullptr};
    static const GuidBytes* volume_texture[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DRESOURCE9, &IID_IDIRECT3DBASETEXTURE9,
        &IID_IDIRECT3DVOLUMETEXTURE9, nullptr};
    static const GuidBytes* volume[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DVOLUME9, nullptr};
    static const GuidBytes* vertex_buffer[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DRESOURCE9, &IID_IDIRECT3DVERTEXBUFFER9,
        nullptr};
    static const GuidBytes* index_buffer[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DRESOURCE9, &IID_IDIRECT3DINDEXBUFFER9,
        nullptr};
    // A shader is not an IDirect3DResource9: it has no pool, priority, or
    // type, and Windows does not expose those methods on it.
    static const GuidBytes* vertex_shader[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DVERTEXSHADER9, nullptr};
    static const GuidBytes* pixel_shader[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DPIXELSHADER9, nullptr};
    static const GuidBytes* state_block[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DSTATEBLOCK9, nullptr};
    static const GuidBytes* vertex_declaration[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DVERTEXDECLARATION9, nullptr};
    static const GuidBytes* query[] = {
        &IID_IUNKNOWN, &IID_IDIRECT3DQUERY9, nullptr};

    switch (iface) {
    case D3D9InterfaceId::Direct3D9:    return d3d9;
    case D3D9InterfaceId::Device:       return device;
    case D3D9InterfaceId::SwapChain:    return swap_chain;
    case D3D9InterfaceId::Surface:      return surface;
    case D3D9InterfaceId::Texture:      return texture;
    case D3D9InterfaceId::CubeTexture:  return cube_texture;
    case D3D9InterfaceId::VertexBuffer: return vertex_buffer;
    case D3D9InterfaceId::IndexBuffer:  return index_buffer;
    case D3D9InterfaceId::VertexShader: return vertex_shader;
    case D3D9InterfaceId::PixelShader:  return pixel_shader;
    case D3D9InterfaceId::StateBlock:   return state_block;
    case D3D9InterfaceId::VertexDeclaration: return vertex_declaration;
    case D3D9InterfaceId::Query:        return query;
    case D3D9InterfaceId::VolumeTexture: return volume_texture;
    case D3D9InterfaceId::Volume:       return volume;
    case D3D9InterfaceId::Count:        break;
    }
    return d3d9;
}

[[nodiscard]] bool format_supported(u32 format) {
    return d3d9_format_supported(format);
}

void write_u32_at(std::array<u8, D3DADAPTER_IDENTIFIER9_SIZE>& destination,
                  usize offset, u32 value) {
    if (offset + sizeof(u32) > destination.size()) return;
    std::memcpy(destination.data() + offset, &value, sizeof(u32));
}

/// PCI vendor/device the adapter reports.
///
/// The host GPU's identity (display_device_identity::resolved_pci_identity:
/// Apple's vendor ID and the SoC chip number on Apple silicon), the same
/// tuple DXGI, DirectDraw and Vulkan report, so a guest that reads two APIs
/// sees one adapter. A capsule may configure another identity in the
/// display-class registry key (display_device_identity.hpp);
/// VITREO_D3D9_ADAPTER_ID="vendor:device" (hex) is the per-run override
/// above it.
[[nodiscard]] std::pair<u32, u32> adapter_pci_identity() {
    namespace identity = display_device_identity;
    const auto spec =
        identity::parse_vendor_device_spec(
            switches::d3d9::d3d9_adapter_id.read_now());
    if (spec) return *spec;
    const auto resolved = identity::resolved_pci_identity();
    return {resolved.vendor_id, resolved.device_id};
}

/// Subsystem ID and revision, from the same resolution.
[[nodiscard]] std::pair<u32, u32> adapter_subsystem_revision() {
    const auto resolved = display_device_identity::resolved_pci_identity();
    return {resolved.subsystem_id, resolved.revision};
}

/// D3DADAPTER_IDENTIFIER9::liDriverVersion: the user-mode driver version
/// DXGI reports (CheckInterfaceSupport, dxdiag), configured or the default,
/// so the adapter has one driver whichever API a guest reads it through.
[[nodiscard]] u64 adapter_driver_version() {
    namespace identity = display_device_identity;
    return identity::adapter_identity().driver_version.value_or(
        identity::DEFAULT_DRIVER_VERSION);
}

/// Resolved on every call rather than cached: the per-capsule identity is
/// installed after the graphics managers are constructed, so a cached first
/// answer would be the pre-configuration one.
///
/// The default is a fixed Description, not the host GPU name. Guests ship
/// per-GPU databases keyed on this string. A host name that substring-matches
/// a recognized card (for example "AMD Radeon Pro 570") sizes loading pools
/// for that card: about 2 GB of committed blocks, more than a
/// non-large-address-aware 2 GB window, which retries until it hangs. A name
/// that matches nothing takes the unknown-card fallback (32 MB texture
/// budget). Leaking the host name makes guest behaviour vary by host
/// hardware. One consistent name puts every host on the same path.
[[nodiscard]] std::string adapter_description() {
    if (const char* env = switches::d3d9::d3d9_adapter_desc.read_now()) {
        return std::string(env);
    }
    const auto& configured = display_device_identity::adapter_identity();
    if (configured.description) return *configured.description;
    return std::string("Vitreo Display Adapter");
}

void copy_c_string(std::array<u8, D3DADAPTER_IDENTIFIER9_SIZE>& destination,
                   usize offset, usize capacity, const std::string& source) {
    if (offset >= destination.size() || capacity == 0) return;
    const usize available = std::min(capacity, destination.size() - offset);
    const usize length = std::min(source.size(), available - 1);
    std::memcpy(destination.data() + offset, source.data(), length);
}

/// Classic desktop sizes real HAL drivers enumerate for D3DFMT_X8R8G8B8.
/// Keep in sync with User32ExtManager::enum_display_settings. Callers match
/// a short list of 4:3 candidates against EnumAdapterModes before accepting
/// a graphics-quality preset.
struct StandardAdapterMode {
    u32 width;
    u32 height;
};

constexpr StandardAdapterMode kStandardAdapterModes[] = {
    {640, 480},   {800, 600},   {1024, 768},  {1152, 864},
    {1280, 720},  {1280, 800},  {1280, 960},  {1280, 1024},
    {1440, 900},  {1600, 900},  {1600, 1200}, {1680, 1050},
    {1920, 1080}, {1920, 1200}, {2560, 1440}, {2560, 1600},
    {3840, 2160},
};

/// Index 0 is always the current desktop mode (host backing pixels);
/// subsequent entries are the standard sizes that fit on that framebuffer
/// and are not duplicates of it.
[[nodiscard]] bool resolve_adapter_mode(u32 screen_width, u32 screen_height,
                                        u32 mode_index, u32& width,
                                        u32& height) {
    if (screen_width == 0 || screen_height == 0) {
        return false;
    }
    if (mode_index == 0) {
        width = screen_width;
        height = screen_height;
        return true;
    }
    u32 emitted = 1;
    for (const auto& mode : kStandardAdapterModes) {
        if (mode.width > screen_width || mode.height > screen_height) {
            continue;
        }
        if (mode.width == screen_width && mode.height == screen_height) {
            continue;
        }
        if (emitted == mode_index) {
            width = mode.width;
            height = mode.height;
            return true;
        }
        ++emitted;
    }
    return false;
}

/// The Format EnumAdapterModes reports for a requested display format, or
/// D3DFMT_UNKNOWN when the adapter has no modes of it.
///
/// Learn (IDirect3D9::EnumAdapterModes, and "Converting to Direct3D 9"):
/// the allowed formats are A1R5G5B5, A2B10G10R10, A8R8G8B8, R5G6B5,
/// X1R5G5B5 and X8R8G8B8; enumeration is equivalent for the alpha and
/// non-alpha version of a format and reports the format supplied, and 565
/// and 555 are one 16-bit mode set reported in the adapter's own version.
/// The desktop is 32 bpp. Learn (EnumDisplaySettings): Windows 8 and later
/// emulate the modes below 32 bpp for an application that does not target
/// Windows 8 in its manifest, while the system stays in 32-bit colour; the
/// emulated 16-bit modes are R5G6B5. There are no 10-bit display modes.
[[nodiscard]] u32 adapter_mode_format(u32 requested, bool low_color_emulated) {
    constexpr u32 D3DFMT_R5G6B5_ = 23;
    constexpr u32 D3DFMT_X1R5G5B5_ = 24;
    constexpr u32 D3DFMT_A1R5G5B5_ = 25;
    switch (requested) {
    case D3DFMT_X8R8G8B8:
    case D3DFMT_A8R8G8B8:
        return requested;
    case D3DFMT_R5G6B5_:
    case D3DFMT_X1R5G5B5_:
        return low_color_emulated ? D3DFMT_R5G6B5_ : D3DFMT_UNKNOWN;
    case D3DFMT_A1R5G5B5_:
        return low_color_emulated ? D3DFMT_A1R5G5B5_ : D3DFMT_UNKNOWN;
    default:
        return D3DFMT_UNKNOWN;
    }
}

[[nodiscard]] u32 count_adapter_modes(u32 screen_width, u32 screen_height) {
    u32 count = 0;
    u32 width = 0;
    u32 height = 0;
    while (resolve_adapter_mode(screen_width, screen_height, count, width,
                                height)) {
        ++count;
    }
    return count;
}

} // namespace


// =============================================================================
// Guest storage
// =============================================================================

bool D3D9Manager::ensure_storage() {
    if (m_storage_ready) return true;
    if (m_memory == nullptr || m_region_base != 0) return false;

    GuestAddr minimum = STORAGE_MIN;
    while (minimum < STORAGE_MAX) {
        const GuestAddr base = m_memory->find_free_gap(minimum, STORAGE_SIZE);
        if (base == 0 || base >= STORAGE_MAX) return false;
        if (m_memory->map_region(base, STORAGE_SIZE,
                                 MemoryProtection::ReadWrite).is_ok()) {
            m_region_base = base;
            break;
        }
        minimum = base + STORAGE_SIZE;
    }
    if (m_region_base == 0) return false;

    m_next_obj_addr = static_cast<u32>(m_region_base + VTABLE_AREA);
    m_storage_ready = true;
    return true;
}

bool D3D9Manager::map_vtable(D3D9InterfaceId iface) {
    const auto index = static_cast<usize>(iface);
    if (index >= D3D9_INTERFACE_COUNT) return false;
    if (m_vtables[index] != 0) return true;
    if (!ensure_storage()) return false;

    usize count = 0;
    (void)d3d9_interface_methods(iface, count);
    const InterfaceThunks& thunks = m_thunks[index];
    if (count == 0 || thunks.size() != count) return false;
    if (std::any_of(thunks.begin(), thunks.end(),
                    [](GuestAddr thunk) { return thunk == 0; })) {
        return false;
    }

    // Vtables are packed from the base of the region, ahead of objects.
    const usize pointer_size = m_is_64bit ? sizeof(u64) : sizeof(u32);
    GuestAddr cursor = m_region_base;
    for (usize i = 0; i < D3D9_INTERFACE_COUNT; ++i) {
        if (i == index) break;
        cursor += d3d9_interface_method_count(
                      static_cast<D3D9InterfaceId>(i)) * pointer_size;
    }
    if (cursor + count * pointer_size > m_region_base + VTABLE_AREA) {
        return false;
    }

    for (usize slot = 0; slot < count; ++slot) {
        const auto result = m_is_64bit
            ? m_memory->write_u64(cursor + slot * pointer_size, thunks[slot])
            : m_memory->write_u32(cursor + slot * pointer_size,
                                  static_cast<u32>(thunks[slot]));
        if (result.is_err()) {
            return false;
        }
    }
    m_vtables[index] = cursor;
    VITREO_TRACE("[d3d9] mapped %s vtable=0x%08llx slots=%zu\n",
                 d3d9_interface_name(iface),
                 static_cast<unsigned long long>(cursor), count);
    return true;
}

u32 D3D9Manager::alloc_com_object(D3D9InterfaceId iface, u32 device) {
    if (!map_vtable(iface)) return 0;

    u32 address = 0;
    if (!m_free_obj_addrs.empty()) {
        address = m_free_obj_addrs.back();
        m_free_obj_addrs.pop_back();
    } else {
        if (static_cast<GuestAddr>(m_next_obj_addr) + OBJECT_STRIDE >
            m_region_base + STORAGE_SIZE) {
            VITREO_TRACE("[d3d9] object storage exhausted "
                         "(live=%zu free_list=%zu next=0x%08x end=0x%08llx)\n",
                         m_objects.size(), m_free_obj_addrs.size(),
                         m_next_obj_addr,
                         static_cast<unsigned long long>(
                             m_region_base + STORAGE_SIZE));
            return 0;
        }
        address = m_next_obj_addr;
        m_next_obj_addr += OBJECT_STRIDE;
    }

    const u32 vtable = static_cast<u32>(m_vtables[static_cast<usize>(iface)]);
    const auto write_vtable = m_is_64bit
        ? m_memory->write_u64(address, vtable)
        : m_memory->write_u32(address, vtable);
    if (write_vtable.is_err()) {
        m_free_obj_addrs.push_back(address);
        return 0;
    }

    ComObject object;
    object.iface = iface;
    object.ref_count = 1;
    object.vtable = vtable;
    object.device = device;
    m_objects.emplace(address, std::move(object));

    VITREO_TRACE("[d3d9] mapped %s object=0x%08x vtable=0x%08x\n",
                 d3d9_interface_name(iface), address, vtable);
    return address;
}

D3D9Manager::ComObject* D3D9Manager::find(u32 object, D3D9InterfaceId iface) {
    ComObject* const found = find_any(object);
    return found != nullptr && found->iface == iface ? found : nullptr;
}

D3D9Manager::ComObject* D3D9Manager::find_any(u32 object) {
    Lookup& recent = lookup_of(object);
    if (recent.id == object && recent.object != nullptr) return recent.object;
    const auto found = m_objects.find(object);
    if (found == m_objects.end()) return nullptr;
    recent = {object, &found->second};
    return &found->second;
}

u32 D3D9Manager::add_ref(u32 object) {
    ComObject* entry = find_any(object);
    if (entry == nullptr) return 0;
    return ++entry->ref_count;
}

void D3D9Manager::set_reference(u32& slot, u32 object) {
    if (slot == object) return;
    if (object != 0) (void)add_ref(object);
    const u32 previous = std::exchange(slot, object);
    if (previous != 0) (void)release(previous);
}

u32 D3D9Manager::release(u32 object) {
    ComObject* entry = find_any(object);
    if (entry == nullptr) return 0;
    if (d3d9_texture_lifetime_diag_enabled() && entry->texture != nullptr &&
        static_cast<u64>(entry->texture->width) *
                static_cast<u64>(entry->texture->height) >=
            1000000u) {
        std::fprintf(stderr,
                     "[d3d9-texture-life] release texture=0x%08x %ux%u "
                     "refs=%u->%u\n",
                     object, entry->texture->width, entry->texture->height,
                     entry->ref_count,
                     entry->ref_count > 0 ? entry->ref_count - 1 : 0u);
    }
    if (entry->ref_count > 0) --entry->ref_count;
    const u32 count = entry->ref_count;
    if (count == 0) destroy_object(object);
    return count;
}

bool D3D9Manager::object_interface(u32 object, D3D9InterfaceId& iface) {
    std::lock_guard<RecursiveLock> lock(m_mutex);
    const ComObject* entry = find_any(object);
    if (entry == nullptr) return false;
    iface = entry->iface;
    return true;
}

void D3D9Manager::destroy_object(u32 object) {
    const auto found = m_objects.find(object);
    if (found == m_objects.end()) return;
    if (m_object_destroyed_cb) m_object_destroyed_cb(object);
    // CreateDevice took a reference on the IDirect3D9 that created the
    // device; the device gives it back when it is destroyed.
    const u32 parent_factory =
        found->second.device_state ? found->second.device_state->parent_d3d9 : 0u;

    ComObject& entry = found->second;

    // Learn: D3DSPD_IUNKNOWN private data is Released when the resource dies.
    clear_private_data(entry, object);

    // Release guest mappings this object owns before dropping its state.
    if (entry.surface && entry.surface->pixels != 0 &&
        !entry.surface->pixels_borrowed) {
        unmap_lock_region(entry.surface->pixels, entry.surface->pixel_bytes);
    }
    if (entry.volume && entry.volume->pixels != 0) {
        unmap_lock_region(entry.volume->pixels, entry.volume->pixel_bytes);
    }
    if (entry.buffer && entry.buffer->storage != 0) {
        unmap_lock_region(entry.buffer->storage, entry.buffer->length);
    }
    if (entry.query && entry.device != 0) {
        // A building occlusion query released mid-bracket stops counting.
        if (ComObject* device = find(entry.device, D3D9InterfaceId::Device);
            device != nullptr && device->device_state) {
            auto& counting = device->device_state->counting_queries;
            counting.erase(std::remove(counting.begin(), counting.end(), object),
                           counting.end());
        }
    }
    if (entry.device_state) {
        // Leaving exclusive mode before tearing down the swap chain restores
        // the host window chrome and user32 virtual display metrics.
        if (m_fullscreen_hwnd != 0) {
            u32 window = entry.device_state->present_field(PP_DEVICE_WINDOW);
            if (window == 0) window = entry.device_state->focus_window;
            if (window == m_fullscreen_hwnd) {
                clear_exclusive_fullscreen();
            }
        }
        if (const auto recording = std::move(entry.device_state->recording)) {
            release_state_block(*recording);
        }
        // The implicit swap chain, back buffer, and depth stencil are owned by
        // the device: Windows destroys them with it.
        if (entry.device_state->vertex_declaration != 0) {
            const u32 decl = entry.device_state->vertex_declaration;
            entry.device_state->vertex_declaration = 0;
            (void)release(decl);
        }
        if (entry.device_state->cursor_surface != 0) {
            const u32 cursor = entry.device_state->cursor_surface;
            entry.device_state->cursor_surface = 0;
            (void)release(cursor);
        }
        if (entry.device_state->cursor_visible) {
            entry.device_state->cursor_visible = false;
            if (m_cursor_visible_cb) m_cursor_visible_cb(false);
        }
        for (u32& texture : entry.device_state->vertex_textures) {
            const u32 bound = texture;
            texture = 0;
            if (bound != 0) (void)release(bound);
        }
        auto additional = entry.device_state->additional_swap_chains;
        entry.device_state->additional_swap_chains.clear();
        for (usize i = 1;
             i < entry.device_state->render_target_surfaces.size(); ++i) {
            if (entry.device_state->render_target_surfaces[i] != 0) {
                (void)release(entry.device_state->render_target_surfaces[i]);
            }
        }
        const std::array<u32, 5> owned{
            entry.device_state->implicit_swap_chain,
            entry.device_state->back_buffer_surface,
            entry.device_state->implicit_depth_stencil_surface,
            entry.device_state->depth_stencil_surface,
            entry.device_state->render_target_surface};
        d3d9_cs_drain(true);
        flush_render_pass(*entry.device_state);
        for (DeviceState::TransientBuffer* transient :
             {&entry.device_state->transient_vertices,
              &entry.device_state->transient_indices}) {
            const u32 buffer = std::exchange(transient->object, 0u);
            if (buffer != 0) (void)release(buffer);
        }
        entry.device_state->pipelines.clear();
        entry.device_state->draw_reuse = {};
        entry.device_state->vs_const_dirty = true;
        entry.device_state->ps_const_dirty = true;
        entry.device_state->ff_uniform_dirty = true;
        entry.device_state->swap_chain.reset();
        for (u32 child : additional) {
            if (child != 0 && child != object &&
                m_objects.count(child) != 0) {
                destroy_object(child);
            }
        }
        for (u32 child : owned) {
            if (child != 0 && child != object &&
                m_objects.count(child) != 0) {
                destroy_object(child);
            }
        }
    }
    if (entry.swap_chain_state) {
        d3d9_cs_drain();
        // Additional swap chain: drop backend and owned surfaces with it.
        // Remove this handle from the parent device's enumeration list first
        // so GetSwapChain cannot revive a half-destroyed object.
        if (ComObject* device = find(entry.device, D3D9InterfaceId::Device);
            device != nullptr && device->device_state) {
            auto& chains = device->device_state->additional_swap_chains;
            chains.erase(std::remove(chains.begin(), chains.end(), object),
                         chains.end());
        }
        const u32 back = entry.swap_chain_state->back_buffer_surface;
        const u32 depth = entry.swap_chain_state->depth_stencil_surface;
        entry.swap_chain_state->back_buffer_surface = 0;
        entry.swap_chain_state->depth_stencil_surface = 0;
        entry.swap_chain_state->swap_chain.reset();
        for (u32 child : {back, depth}) {
            if (child != 0 && child != object &&
                m_objects.count(child) != 0) {
                destroy_object(child);
            }
        }
    }
    if (entry.buffer || entry.texture || entry.surface) {
        d3d9_cs_drain();
    }
    if (entry.texture) {
        auto levels = entry.texture->level_surfaces;
        entry.texture->backend.reset();
        for (u32 child : levels) {
            if (child != 0 && m_objects.count(child) != 0) {
                destroy_object(child);
            }
        }
    }
    if (entry.state_block) release_state_block(*entry.state_block);

    // Leave the IUnknown vtable in guest memory. Release is `call [vtable+8]`;
    // storing 0 here turns a stale Release into a GP at address 8 (tutorial
    // quit). impl_method already returns 0 for AddRef/Release on a pointer
    // that is no longer in m_objects; the thunks must stay reachable.
    if (Lookup& recent = lookup_of(object); recent.id == object) recent = {};
    m_objects.erase(object);
    m_free_obj_addrs.push_back(object);
    VITREO_TRACE("[d3d9] destroyed object=0x%08x\n", object);
    if (parent_factory != 0) (void)release(parent_factory);
}

GuestAddr D3D9Manager::map_lock_region(usize bytes) {
    if (m_memory == nullptr || bytes == 0) return 0;
    const usize page = 0x1000;
    const usize rounded = (bytes + page - 1) & ~(page - 1);

    struct SearchRange {
        GuestAddr first;
        GuestAddr end;
    };
    const GuestAddr user_end = m_memory->maximum_user_address() != 0
                                   ? m_memory->maximum_user_address() + 1u
                                   : GuestAddr{0x100000000ull};
    const std::array<SearchRange, 3> ranges{{
        {LOCK_REGION_MIN, std::min(LOCK_REGION_SEARCH_END, user_end)},
        {LOCK_REGION_HIGH_MIN, user_end},
        {LOCK_REGION_LOW_MIN, std::min(LOCK_REGION_MIN, user_end)},
    }};
    for (const SearchRange& range : ranges) {
        GuestAddr minimum = range.first;
        while (minimum < range.end) {
            const GuestAddr base = m_memory->find_free_gap(minimum, rounded);
            if (base == 0 || base >= range.end ||
                rounded > range.end - base) {
                break;
            }
            if (m_memory->map_region(base, rounded,
                                     MemoryProtection::ReadWrite).is_ok()) {
                if (base < LOCK_REGION_MIN ||
                    base >= LOCK_REGION_PREFERRED_END) {
                    VITREO_TRACE("[d3d9] lock region fallback base=0x%llx "
                                 "bytes=%zu (preferred window full)\n",
                                 static_cast<unsigned long long>(base),
                                 rounded);
                }
                return base;
            }
            minimum = base + rounded;
        }
    }
    static std::atomic<u32> reported{0};
    if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
        std::fprintf(stderr,
                     "[d3d9] no free guest address range for %zu bytes of "
                     "resource memory\n", rounded);
    }
    return 0;
}

void D3D9Manager::unmap_lock_region(GuestAddr base, usize bytes) {
    if (m_memory == nullptr || base == 0 || bytes == 0) return;
    const usize page = 0x1000;
    const usize rounded = (bytes + page - 1) & ~(page - 1);
    (void)m_memory->unmap_region(base, rounded);
}

// =============================================================================
// Shared IUnknown dispatch
// =============================================================================

bool D3D9Manager::dispatch_unknown(Marshaler& m, usize slot, u32 self,
                                   D3D9InterfaceId iface) {
    switch (slot) {
    case 0: { // QueryInterface
        const GuestAddr iid_address = m.arg_ptr(1);
        const GuestAddr object_out = m.arg_ptr(2);
        if (object_out == 0 || m.write_ptr(object_out, 0).is_err()) {
            m.set_return(E_POINTER_D3D);
            return true;
        }
        GuidBytes iid{};
        if (!read_guid(iid_address, iid)) {
            m.set_return(E_INVALIDARG_D3D);
            return true;
        }
        bool accepted = false;
        for (const GuidBytes* const* it = accepted_iids(iface);
             *it != nullptr; ++it) {
            if (**it == iid) {
                accepted = true;
                break;
            }
        }
        // The Ex interface of an Ex-model object is the same object: the
        // Ex vtable only appends to the base one (SDK shared\d3d9.h).
        if (!accepted) {
            const ComObject* entry = find(self, iface);
            if (entry != nullptr && entry->ex) {
                accepted =
                    (iface == D3D9InterfaceId::Direct3D9 &&
                     iid == sdk::IID_IDirect3D9Ex_BYTES) ||
                    (iface == D3D9InterfaceId::Device &&
                     iid == sdk::IID_IDirect3DDevice9Ex_BYTES) ||
                    (iface == D3D9InterfaceId::SwapChain &&
                     iid == sdk::IID_IDirect3DSwapChain9Ex_BYTES);
            }
        }
        if (!accepted) {
            m.set_return(E_NOINTERFACE_D3D);
            return true;
        }
        (void)add_ref(self);
        if (m.write_ptr(object_out, self).is_err()) {
            (void)release(self);
            m.set_return(E_POINTER_D3D);
            return true;
        }
        m.set_return(D3D_OK);
        return true;
    }
    case 1:
        m.set_return(add_ref(self));
        return true;
    case 2:
        m.set_return(release(self));
        return true;
    default:
        return false;
    }
}

// =============================================================================
// Entry point
// =============================================================================

bool D3D9Manager::read_guid(GuestAddr address, GuidBytes& guid) const {
    return m_memory != nullptr && address != 0 &&
        m_memory->read_bytes(address, guid.data(), guid.size()).is_ok();
}

bool D3D9Manager::valid_adapter(u32 adapter, u32 device_type) const {
    return adapter == 0 && device_type == D3DDEVTYPE_HAL &&
        m_backend != nullptr && m_backend->available();
}

bool D3D9Manager::is_enumerated_fullscreen_size(u32 width, u32 height) const {
    // Measured on an RTX 4080 (tools/oracle_probe/d3d9_fullscreen_mode_probe.c,
    // x86): Windowed = FALSE with a size EnumAdapterModes does not list fails
    // CreateDevice and Reset with D3DERR_INVALIDCALL, whether larger than
    // every mode (3072x1696) or merely odd (1234x777). The list is built from
    // the desktop mode, not from an exclusive mode already in force.
    u32 desktop_width = 0;
    u32 desktop_height = 0;
    if (!desktop_display_size(desktop_width, desktop_height)) return true;
    u32 mode_width = 0;
    u32 mode_height = 0;
    for (u32 index = 0; resolve_adapter_mode(desktop_width, desktop_height, index,
                                             mode_width, mode_height);
         ++index) {
        if (mode_width == width && mode_height == height) return true;
    }
    return false;
}

bool D3D9Manager::desktop_display_size(u32& width, u32& height) const {
    if (!m_display_size_resolver) return false;
    return m_display_size_resolver(width, height) && width != 0 && height != 0;
}

bool D3D9Manager::exclusive_size_allowed(const u8* parameters) const {
    u32 width = 0;
    u32 height = 0;
    u32 windowed = 0;
    std::memcpy(&width, parameters + PP_BACK_BUFFER_WIDTH, 4);
    std::memcpy(&height, parameters + PP_BACK_BUFFER_HEIGHT, 4);
    std::memcpy(&windowed, parameters + PP_WINDOWED, 4);
    if (windowed != 0 || is_enumerated_fullscreen_size(width, height)) return true;
    std::fprintf(stderr,
                 "[d3d9] exclusive %ux%u is not an adapter display mode -> "
                 "D3DERR_INVALIDCALL\n", width, height);
    return false;
}

bool D3D9Manager::current_display_mode(std::array<u32, 4>& mode) const {
    // Exclusive CreateDevice/Reset is the adapter's current mode. Returning
    // the host Retina framebuffer here made GetDisplayMode report 3600×2338
    // while the guest surface and mouse were 1920×1200.
    if (m_exclusive_mode_width > 0 && m_exclusive_mode_height > 0) {
        mode = {m_exclusive_mode_width, m_exclusive_mode_height, 0,
                D3DFMT_X8R8G8B8};
        return true;
    }
    if (!m_display_size_resolver) return false;
    u32 width = 0;
    u32 height = 0;
    if (!m_display_size_resolver(width, height) || width == 0 || height == 0) {
        return false;
    }
    mode = {width, height, 0, D3DFMT_X8R8G8B8};
    return true;
}

void D3D9Manager::resolve_present_back_buffer(bool windowed, u32 window,
                                              u32& width, u32& height,
                                              u32& format) const {
    // Learn (D3DPRESENT_PARAMETERS): when Windowed is TRUE and either
    // BackBufferWidth or BackBufferHeight is zero, the corresponding client
    // dimension of hDeviceWindow (or the focus window) is taken.
    if (windowed && (width == 0 || height == 0) && window != 0 &&
        m_client_size_resolver) {
        u32 client_w = 0;
        u32 client_h = 0;
        if (m_client_size_resolver(window, client_w, client_h) &&
            client_w > 0 && client_h > 0) {
            if (width == 0) width = client_w;
            if (height == 0) height = client_h;
        }
    }

    // Display mode fills D3DFMT_UNKNOWN and any size still unresolved
    // (fullscreen zeros, or windowed when no client size is available).
    std::array<u32, 4> mode{};
    if ((width == 0 || height == 0 || format == D3DFMT_UNKNOWN) &&
        current_display_mode(mode)) {
        if (width == 0) width = mode[0];
        if (height == 0) height = mode[1];
        if (format == D3DFMT_UNKNOWN) format = mode[3];
    }
}

void D3D9Manager::get_raster_status(Marshaler& m, u32 swap_chain_index,
                                    GuestAddr out) {
    // Learn (D3DRASTER_STATUS): InVBlank is TRUE while the raster is in the
    // vertical blank; otherwise ScanLine is "roughly the current scan line
    // painted by the raster", 0 at the top of the primary surface up to its
    // height - 1 at the bottom; in vertical blank ScanLine is zero. The
    // raster sweeps the display once per refresh, so a caller that polls
    // this (a video renderer timing its present to a scan-line window) sees
    // it advance. macOS exposes no scan-out position, so the raster is the
    // display's refresh clock on the guest's monotonic time base (the same
    // clock vblank_index_now and QueryPerformanceCounter read), over the
    // adapter mode's height plus a vertical blank of VESA CVT reduced
    // blanking's minimum 460 us. A constant "in vblank" froze such a caller.
    if (swap_chain_index != 0 || out == 0) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    std::array<u32, 4> mode{};
    if (!current_display_mode(mode) || mode[1] == 0) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    const long double hz = display_refresh_hz();
    const long double period_ns = 1e9L / hz;
    constexpr long double kMinVBlankNs = 460'000.0L;
    const long double active_fraction =
        std::max(0.5L, 1.0L - kMinVBlankNs / period_ns);
    const long double phase =
        std::fmod(static_cast<long double>(virtual_monotonic_ns()), period_ns) / period_ns;
    const bool in_vblank = phase >= active_fraction;
    const u32 scan_line =
        in_vblank ? 0u
                  : std::min<u32>(mode[1] - 1u,
                                  static_cast<u32>(phase / active_fraction *
                                                   static_cast<long double>(mode[1])));
    const u32 status[2] = {in_vblank ? 1u : 0u, scan_line};
    if (m.memory()
            .write_bytes(out, reinterpret_cast<const Byte*>(status),
                         D3DRASTER_STATUS_SIZE)
            .is_err()) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    m.set_return(D3D_OK);
}

void d3d9_log_unimplemented_once(const char* api, const char* what) {
    static std::mutex mutex;
    static std::map<std::string, bool> seen;
    std::lock_guard<std::mutex> lock(mutex);
    if (seen.emplace(std::string(api) + '|' + what, true).second) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED %s: %s\n", api, what);
    }
}

u32 D3D9Manager::direct3d_create9(u32 sdk_version) {
    std::lock_guard<RecursiveLock> lock(m_mutex);
    VITREO_TRACE("[d3d9] Direct3DCreate9(SDKVersion=%u)\n", sdk_version);
    // Arm here rather than at CreateDevice: a run that never reaches a
    // device still reports whether the dump is available.
    d3d9_frame_dump_init();
    // D3D_SDK_VERSION is 32 in the final DirectX 9 SDK and D3D9b_SDK_VERSION
    // is 31; with D3D_DEBUG_INFO defined, shared\d3d9.h ORs 0x80000000 into
    // both. Measured on Windows 11 (tools/oracle_probe/d3d9_exports_probe):
    // 31, 32, 0x80000020 succeed; 0, 1, 30, 33, 0x80000021 return NULL.
    if (!d3d9_sdk_version_supported(sdk_version)) {
        VITREO_TRACE("[d3d9] -> NULL (SDK version mismatch)\n");
        return 0;
    }
    if (m_backend == nullptr || !m_backend->available()) {
        VITREO_TRACE("[d3d9] -> NULL (graphics backend unavailable)\n");
        return 0;
    }
    const u32 object = alloc_com_object(D3D9InterfaceId::Direct3D9, 0);
    VITREO_TRACE("[d3d9] -> IDirect3D9*=0x%08x\n", object);
    return object;
}

namespace {
/// VITREO_D3D9_COVERAGE=1: record every (interface, vtable slot) actually
/// dispatched, and dump the set at exit. Hand-written oracle scenes can only
/// cover paths someone thought of; diffing this between a real game run and
/// the oracle suite names the paths a game uses that no test touches, which
/// is where graphics bugs survive.
constexpr u32 kCovIfaces = 24;
constexpr u32 kCovSlots = 136;  // IDirect3DDevice9Ex has 134 slots
std::array<std::atomic<u64>, kCovIfaces * kCovSlots> g_d3d9_cov{};

[[nodiscard]] bool d3d9_coverage_enabled() noexcept {
    return switches::d3d9::d3d9_coverage.enabled();
}

struct D3d9CoverageReporter {
    ~D3d9CoverageReporter() {
        if (!d3d9_coverage_enabled()) return;
        std::fprintf(stderr, "[d3d9-cov] pid=%d dispatched (iface,slot):\n",
                     static_cast<int>(::getpid()));
        for (u32 i = 0; i < kCovIfaces; ++i) {
            for (u32 sl = 0; sl < kCovSlots; ++sl) {
                const u64 n =
                    g_d3d9_cov[i * kCovSlots + sl].load(
                        std::memory_order_relaxed);
                if (n != 0) {
                    std::fprintf(stderr, "[d3d9-cov] %u %u %llu\n", i, sl,
                                 static_cast<unsigned long long>(n));
                }
            }
        }
    }
};
D3d9CoverageReporter g_d3d9_cov_reporter;

/// Distinct (kind, index, value) triples observed, plus a call count each.
/// A map keyed on the packed triple: guests set a small number of distinct
/// values per state, so this stays tiny even across millions of calls.
std::mutex g_d3d9_state_cov_mutex;
std::map<u64, u64> g_d3d9_state_cov;
/// Distinct vertex-declaration signatures, with a creation count each.
std::map<std::string, u64> g_d3d9_decl_cov;

[[nodiscard]] bool d3d9_state_coverage_enabled() noexcept {
    return switches::d3d9::d3d9_state_coverage.enabled();
}

/// Caller must hold `g_d3d9_state_cov_mutex`.
void dump_d3d9_state_coverage_locked() {
    std::fprintf(stderr, "[d3d9-statecov] pid=%d (kind index value calls):\n",
                 static_cast<int>(::getpid()));
    for (const auto& [key, calls] : g_d3d9_state_cov) {
        std::fprintf(stderr, "[d3d9-statecov] %u %u %u %llu\n",
                     static_cast<u32>(key >> 40) & 0xFFu,
                     static_cast<u32>(key >> 32) & 0xFFu,
                     static_cast<u32>(key),
                     static_cast<unsigned long long>(calls));
    }
    for (const auto& [signature, count] : g_d3d9_decl_cov) {
        std::fprintf(stderr, "[d3d9-decl] x%llu %s\n",
                     static_cast<unsigned long long>(count),
                     signature.c_str());
    }
    std::fflush(stderr);
}

struct D3d9StateCoverageReporter {
    ~D3d9StateCoverageReporter() {
        if (!d3d9_state_coverage_enabled()) return;
        const std::lock_guard<std::mutex> guard(g_d3d9_state_cov_mutex);
        dump_d3d9_state_coverage_locked();
    }
};
D3d9StateCoverageReporter g_d3d9_state_cov_reporter;
} // namespace

bool d3d9_state_coverage_enabled_for_declarations() noexcept {
    return d3d9_state_coverage_enabled();
}

void record_d3d9_vertex_declaration(const std::string& signature) noexcept {
    if (!d3d9_state_coverage_enabled()) return;
    const std::lock_guard<std::mutex> guard(g_d3d9_state_cov_mutex);
    ++g_d3d9_decl_cov[signature];
}

void record_d3d9_state_use(D3D9StateKind kind, u32 index,
                           u32 value) noexcept {
    if (!d3d9_state_coverage_enabled()) return;
    const u64 key = (static_cast<u64>(kind) << 40) |
                    (static_cast<u64>(index & 0xFFu) << 32) |
                    static_cast<u64>(value);
    const std::lock_guard<std::mutex> guard(g_d3d9_state_cov_mutex);
    ++g_d3d9_state_cov[key];
    // Also dump periodically: a guest that is force-quit never runs the
    // exit-time reporter, and a graphics investigation usually ends that way.
    const auto now = std::chrono::steady_clock::now();
    static auto last_dump = now;
    if (now - last_dump >= std::chrono::seconds(30)) {
        last_dump = now;
        dump_d3d9_state_coverage_locked();
    }
}

thread_local std::unique_lock<RecursiveLock>*
    D3D9Manager::t_active_lock = nullptr;

D3D9Manager::UnlockDuringBlockingCall::UnlockDuringBlockingCall()
    : m_lock(t_active_lock) {
    // owns_lock() is false when an outer impl_method frame holds the mutex and
    // this inner unique_lock was never the owner; releasing then would unlock
    // something we do not hold.
    if (m_lock != nullptr && m_lock->owns_lock()) {
        m_lock->unlock();
    } else {
        m_lock = nullptr;
    }
}

D3D9Manager::UnlockDuringBlockingCall::~UnlockDuringBlockingCall() {
    if (m_lock != nullptr) m_lock->lock();
}

/// What a draw reads from the device, for the line that names a refused one.
std::string D3D9Manager::draw_state_text(u32 device) {
    const ComObject* const entry = find(device, D3D9InterfaceId::Device);
    if (entry == nullptr || !entry->device_state) return {};
    const DeviceState& state = *entry->device_state;
    char text[160];
    std::snprintf(text, sizeof text, " scene=%d fvf=%x decl=%d vs=%d ps=%d", state.in_scene ? 1 : 0, state.fvf,
                  state.vertex_declaration != 0, state.vertex_shader != 0, state.pixel_shader != 0);
    std::string out = text;
    const ComObject* const indices = state.indices != 0 ? find_any(state.indices) : nullptr;
    std::snprintf(text, sizeof text, " indices=%lld",
                  indices != nullptr && indices->buffer ? static_cast<long long>(indices->buffer->length) : -1ll);
    out += text;
    std::array<u32, D3D9_MAX_STREAMS> declared{};
    if (const ComObject* const decl = state.vertex_declaration != 0 ? find_any(state.vertex_declaration) : nullptr;
        decl != nullptr && decl->vertex_declaration) {
        declared = decl->vertex_declaration->stream_strides;
    }
    for (u32 slot = 0; slot < D3D9_MAX_STREAMS; ++slot) {
        const DeviceState::StreamSource& stream = state.streams[slot];
        if (stream.buffer == 0 && declared[slot] == 0) continue;
        const ComObject* const buffer = stream.buffer != 0 ? find_any(stream.buffer) : nullptr;
        std::snprintf(text, sizeof text, " stream%u(length=%lld offset=%u stride=%u declared=%u freq=%x)", slot,
                      buffer != nullptr && buffer->buffer ? static_cast<long long>(buffer->buffer->length) : -1ll,
                      stream.offset, stream.stride, declared[slot], stream.frequency);
        out += text;
    }
    return out;
}

void D3D9Manager::log_invalid_call(Marshaler& m, D3D9InterfaceId iface, usize slot) {
    usize count = 0;
    const D3D9MethodDesc* methods = d3d9_interface_methods(iface, count);
    if (slot >= count) return;
    std::string objects, arguments;
    const usize arg_count = methods[slot].stdcall_bytes / 4;
    for (usize i = 1; i < arg_count && i < 10; ++i) {
        const u64 value = m.arg(i);
        char text[160];
        std::snprintf(text, sizeof text, " %llx", static_cast<unsigned long long>(value));
        arguments += text;
        const ComObject* object = value >> 32 == 0 ? find_any(static_cast<u32>(value)) : nullptr;
        if (object != nullptr && object->surface) {
            const SurfaceState& s = *object->surface;
            std::snprintf(text, sizeof text, " arg%zu=surface(%ux%u fmt=%u usage=%x pool=%u ms=%u kind=%d level=%u%s)",
                          i, s.width, s.height, s.format, s.usage, s.pool, s.multi_sample_type,
                          static_cast<int>(s.kind), s.level, s.locked ? " locked" : "");
            objects += text;
        } else if (object != nullptr && object->texture) {
            const TextureState& t = *object->texture;
            std::snprintf(text, sizeof text, " arg%zu=texture(%ux%u levels=%u fmt=%u usage=%x pool=%u%s)",
                          i, t.width, t.height, t.levels, t.format, t.usage, t.pool, t.cube ? " cube" : "");
            objects += text;
        } else if (object != nullptr && object->buffer) {
            std::snprintf(text, sizeof text, " arg%zu=buffer(%u bytes)", i,
                          static_cast<u32>(object->buffer->length));
            objects += text;
        }
    }
    if (iface == D3D9InterfaceId::Device && slot >= 81 && slot <= 84) {
        objects += draw_state_text(static_cast<u32>(m.arg_ptr(0)));
    }
    static std::mutex mutex;
    static std::map<std::string, u32> seen;
    const std::string what = std::string("IDirect3D") + d3d9_interface_name(iface) + "9::" + methods[slot].name;
    std::lock_guard<std::mutex> lock(mutex);
    if (seen[what] >= 8 || !seen.emplace(what + ":" + objects, 1).second) return;
    ++seen[what];
    std::fprintf(stderr, "[d3d9] %s -> D3DERR_INVALIDCALL args%s%s\n", what.c_str(), arguments.c_str(),
                 objects.c_str());
}

void D3D9Manager::impl_method(Marshaler& m, D3D9InterfaceId iface,
                              usize slot) {
    std::unique_lock<RecursiveLock> lock(m_mutex);
    // Publish this frame's lock so the Present path can drop it around the
    // vsync wait, and restore whatever an outer frame published on the way out.
    std::unique_lock<RecursiveLock>* const previous_lock = t_active_lock;
    t_active_lock = &lock;
    struct RestoreActiveLock {
        std::unique_lock<RecursiveLock>* previous;
        ~RestoreActiveLock() { t_active_lock = previous; }
    } restore_active_lock{previous_lock};
    // A program that checks its calls stops on this answer; the debug runtime
    // names the call, so do that here.
    struct ReportInvalidCall {
        D3D9Manager& manager;
        Marshaler& m;
        D3D9InterfaceId iface;
        usize slot;
        ~ReportInvalidCall() {
            if (static_cast<u32>(m.return_value()) == D3DERR_INVALIDCALL) [[unlikely]] {
                manager.log_invalid_call(m, iface, slot);
            }
        }
    } report_invalid_call{*this, m, iface, slot};
    const u32 self = static_cast<u32>(m.arg_ptr(0));
    if (d3d9_coverage_enabled()) {
        const u32 i = static_cast<u32>(iface);
        if (i < kCovIfaces && slot < kCovSlots) {
            g_d3d9_cov[i * kCovSlots + slot].fetch_add(
                1, std::memory_order_relaxed);
        }
    }

    const ComObject* entry = find(self, iface);
    if (entry == nullptr || slot >= d3d9_interface_method_count(iface)) {
        // AddRef/Release must never fault on an unknown pointer; every other
        // method reports an invalid call.
        m.set_return(slot == 1 || slot == 2 ? 0 : D3DERR_INVALIDCALL);
        return;
    }

    switch (iface) {
    case D3D9InterfaceId::Direct3D9:    dispatch_direct3d9(m, slot, self); return;
    case D3D9InterfaceId::Device:       dispatch_device(m, slot, self); return;
    case D3D9InterfaceId::SwapChain:    dispatch_swap_chain(m, slot, self); return;
    case D3D9InterfaceId::Surface:      dispatch_surface(m, slot, self); return;
    case D3D9InterfaceId::Texture:      dispatch_texture(m, slot, self); return;
    case D3D9InterfaceId::CubeTexture:  dispatch_cube_texture(m, slot, self); return;
    case D3D9InterfaceId::VertexBuffer: dispatch_vertex_buffer(m, slot, self); return;
    case D3D9InterfaceId::IndexBuffer:  dispatch_index_buffer(m, slot, self); return;
    case D3D9InterfaceId::VertexShader: dispatch_shader(m, slot, self, false); return;
    case D3D9InterfaceId::PixelShader:  dispatch_shader(m, slot, self, true); return;
    case D3D9InterfaceId::StateBlock:   dispatch_state_block(m, slot, self); return;
    case D3D9InterfaceId::VertexDeclaration:
        dispatch_vertex_declaration(m, slot, self);
        return;
    case D3D9InterfaceId::Query:
        dispatch_query(m, slot, self);
        return;
    case D3D9InterfaceId::VolumeTexture:
        dispatch_volume_texture(m, slot, self);
        return;
    case D3D9InterfaceId::Volume:
        dispatch_volume(m, slot, self);
        return;
    case D3D9InterfaceId::Count:        break;
    }
    m.set_return(D3DERR_INVALIDCALL);
}

// =============================================================================
// IDirect3D9
// =============================================================================

// IDirect3D9::GetAdapterIdentifier
[[gnu::always_inline]] void D3D9Manager::direct3d9_get_adapter_identifier(Marshaler& m) {
    const u32 adapter = static_cast<u32>(m.arg(1));
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr identifier = m.arg_ptr(3);
    // D3DENUM_NO_DRIVERVERSION is an IDirect3D9Ex flag (SDK d3d9.h, "D3D9Ex
    // only"): DriverVersion is left zero and is not mixed into the
    // DeviceIdentifier GUID (which Vitreo reports as zero anyway).
    const ComObject* factory = find(static_cast<u32>(m.arg_ptr(0)),
                                    D3D9InterfaceId::Direct3D9);
    const bool ex_factory = factory != nullptr && factory->ex;
    const u32 accepted_flags =
        D3DENUM_WHQL_LEVEL | (ex_factory ? sdk::D3DENUM_NO_DRIVERVERSION : 0u);
    if (!valid_adapter(adapter, D3DDEVTYPE_HAL) ||
        (flags & ~accepted_flags) != 0 || identifier == 0) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    std::array<u8, D3DADAPTER_IDENTIFIER9_SIZE> bytes{};
    copy_c_string(bytes, 0, 512, "vitreo-metal");
    // A fixed Description, not the host GPU name. Guests ship per-GPU
    // databases keyed on this string. A host name that substring-matches
    // a recognized card sizes loading pools for that card (about 2 GB of
    // committed blocks, more than a non-large-address-aware 2 GB window).
    // A name that matches nothing takes the unknown-card fallback (32 MB
    // texture budget). The identity here is already synthetic -- driver
    // "vitreo-metal", zero PCI ids -- so leaking the host name only makes
    // guest behaviour vary by host hardware. One consistent name puts
    // every host on the same path.
    copy_c_string(bytes, 512, 512, adapter_description());
    copy_c_string(bytes, 1024, 32, "\\\\.\\DISPLAY1");
    // The host Metal adapter does not expose a Windows PCI identity,
    // driver version, Windows device GUID, or WHQL level. Those fields
    // are zero unless an identity is configured -- see
    // adapter_pci_identity() for why a guest may need a real one.
    const auto [vendor_id, device_id] = adapter_pci_identity();
    const auto [subsystem_id, revision] = adapter_subsystem_revision();
    const u64 driver_version =
        (flags & sdk::D3DENUM_NO_DRIVERVERSION) != 0 ? 0 : adapter_driver_version();
    // D3DADAPTER_IDENTIFIER9: szDriver[512], szDescription[512],
    // szDeviceName[32], LARGE_INTEGER liDriverVersion at 1056.
    write_u32_at(bytes, 1056, static_cast<u32>(driver_version & 0xFFFFFFFFull));
    write_u32_at(bytes, 1060, static_cast<u32>(driver_version >> 32));
    write_u32_at(bytes, 1064, vendor_id);
    write_u32_at(bytes, 1068, device_id);
    write_u32_at(bytes, 1072, subsystem_id);
    write_u32_at(bytes, 1076, revision);
    if (m.memory().write_bytes(identifier, bytes.data(),
                               bytes.size()).is_err()) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    m.set_return(D3D_OK);
}

// IDirect3D9::GetAdapterModeCount
[[gnu::always_inline]] void D3D9Manager::direct3d9_get_adapter_mode_count(Marshaler& m) {
    // The list is the adapter's, built from the desktop: an exclusive
    // 800x600 in force must not shrink it to the modes that fit 800x600,
    // or a game can never pick a larger size again.
    u32 desktop_width = 0;
    u32 desktop_height = 0;
    const u32 adapter = static_cast<u32>(m.arg(1));
    const u32 format = static_cast<u32>(m.arg(2));
    if (adapter != 0 ||
        adapter_mode_format(format, m_low_color_modes_emulated) == D3DFMT_UNKNOWN ||
        !desktop_display_size(desktop_width, desktop_height)) {
        m.set_return(0);
        return;
    }
    m.set_return(count_adapter_modes(desktop_width, desktop_height));
}

// IDirect3D9::EnumAdapterModes
[[gnu::always_inline]] void D3D9Manager::direct3d9_enum_adapter_modes(Marshaler& m) {
    const u32 adapter = static_cast<u32>(m.arg(1));
    const u32 format = static_cast<u32>(m.arg(2));
    const u32 mode_index = static_cast<u32>(m.arg(3));
    const GuestAddr mode_out = m.arg_ptr(4);
    u32 desktop_width = 0;
    u32 desktop_height = 0;
    u32 width = 0;
    u32 height = 0;
    const u32 mode_format =
        adapter_mode_format(format, m_low_color_modes_emulated);
    if (adapter != 0 || mode_format == D3DFMT_UNKNOWN || mode_out == 0 ||
        !desktop_display_size(desktop_width, desktop_height) ||
        !resolve_adapter_mode(desktop_width, desktop_height, mode_index,
                              width, height)) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    const std::array<u32, 4> mode{width, height, 0, mode_format};
    if (m.memory()
            .write_bytes(mode_out,
                         reinterpret_cast<const Byte*>(mode.data()),
                         sizeof(mode))
            .is_err()) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    VITREO_TRACE("[d3d9] EnumAdapterModes(%u) -> %ux%u fmt=%u\n",
                 mode_index, width, height, mode_format);
    m.set_return(D3D_OK);
}

// IDirect3D9::GetAdapterDisplayMode
[[gnu::always_inline]] void D3D9Manager::direct3d9_get_adapter_display_mode(Marshaler& m) {
    const u32 adapter = static_cast<u32>(m.arg(1));
    const GuestAddr mode_out = m.arg_ptr(2);
    std::array<u32, 4> mode{};
    if (adapter != 0 || mode_out == 0 || !current_display_mode(mode) ||
        m.memory().write_bytes(
            mode_out, reinterpret_cast<const Byte*>(mode.data()),
            sizeof(mode)).is_err()) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    m.set_return(D3D_OK);
}

// IDirect3D9::CheckDeviceType
[[gnu::always_inline]] void D3D9Manager::direct3d9_check_device_type(Marshaler& m) {
    const u32 adapter = static_cast<u32>(m.arg(1));
    const u32 device_type = static_cast<u32>(m.arg(2));
    const u32 adapter_format = static_cast<u32>(m.arg(3));
    const u32 back_buffer_format = static_cast<u32>(m.arg(4));
    m.set_return(valid_adapter(adapter, device_type) &&
                         format_supported(adapter_format) &&
                         format_supported(back_buffer_format)
                     ? D3D_OK
                     : D3DERR_NOTAVAILABLE);
}

// IDirect3D9::CheckDeviceFormat
[[gnu::always_inline]] void D3D9Manager::direct3d9_check_device_format(Marshaler& m) {
    const u32 adapter = static_cast<u32>(m.arg(1));
    const u32 device_type = static_cast<u32>(m.arg(2));
    const u32 adapter_format = static_cast<u32>(m.arg(3));
    const u32 usage = static_cast<u32>(m.arg(4));
    const u32 resource_type = static_cast<u32>(m.arg(5));
    const u32 check_format = static_cast<u32>(m.arg(6));
    constexpr u32 D3DUSAGE_QUERY_VERTEXTEXTURE = 0x00100000u;
    constexpr u32 D3DUSAGE_QUERY_LEGACYBUMPMAP = 0x00008000u;
    const bool vertex_texture_query =
        (usage & D3DUSAGE_QUERY_VERTEXTEXTURE) != 0;
    const bool legacy_bump_query =
        (usage & D3DUSAGE_QUERY_LEGACYBUMPMAP) != 0;
    const ::vitreo::graphics::FormatInfo checked_format = ::vitreo::graphics::format_table(
        d3d9_backend_format(check_format));
    const bool vertex_texture_compatible =
        !vertex_texture_query ||
        ((resource_type == 3 || resource_type == 4 ||
          resource_type == 5) &&
         !checked_format.is_depth);
    // The fixed-function bump path consumes signed DU/DV from formats that
    // map exactly onto the shared signed-normalized texture contract.
    const bool legacy_bump_compatible =
        !legacy_bump_query ||
        (resource_type == 3 /* D3DRTYPE_TEXTURE */ &&
         (check_format == 60 /* D3DFMT_V8U8 */ ||
          check_format == 62 /* D3DFMT_X8L8V8U8 */ ||
          check_format == 63 /* D3DFMT_Q8W8V8U8 */ ||
          check_format == 64 /* D3DFMT_V16U16 */ ||
          check_format == 117 /* D3DFMT_CxV8U8 */));
    // Measured (d3d9_format_probe): DEPTHSTENCIL usage with a colour
    // format is rejected as an invalid call, before support is
    // considered.
    const bool depth_enum =
        check_format == 70 || check_format == 71 || check_format == 73 ||
        check_format == 75 || check_format == 77 || check_format == 79 ||
        check_format == 80 || check_format == 82 || check_format == 83 ||
        check_format == 84 || check_format == 85;
    // The FOURCCs the runtime itself defines (d3d9types.h: DXT1-5,
    // R8G8_B8G8, G8R8_G8B8, UYVY, YUY2, MULTI2_ARGB8) count as colour
    // formats; vendor FOURCCs (INTZ, ATI1, NULL, ...) are left to support.
    constexpr auto fourcc = [](char a, char b, char c, char d) {
        return static_cast<u32>(static_cast<u8>(a)) |
               (static_cast<u32>(static_cast<u8>(b)) << 8) |
               (static_cast<u32>(static_cast<u8>(c)) << 16) |
               (static_cast<u32>(static_cast<u8>(d)) << 24);
    };
    const bool runtime_colour_fourcc =
        check_format == fourcc('D', 'X', 'T', '1') ||
        check_format == fourcc('D', 'X', 'T', '2') ||
        check_format == fourcc('D', 'X', 'T', '3') ||
        check_format == fourcc('D', 'X', 'T', '4') ||
        check_format == fourcc('D', 'X', 'T', '5') ||
        check_format == fourcc('R', 'G', 'B', 'G') ||
        check_format == fourcc('G', 'R', 'G', 'B') ||
        check_format == fourcc('U', 'Y', 'V', 'Y') ||
        check_format == fourcc('Y', 'U', 'Y', '2') ||
        check_format == fourcc('M', 'E', 'T', '1');
    if ((usage & 0x00000002u /* D3DUSAGE_DEPTHSTENCIL */) != 0 && !depth_enum &&
        (check_format <= 0xFFu || runtime_colour_fourcc)) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    if (check_format > 0xFFu && !runtime_colour_fourcc) {
        // Vendor FOURCCs are how applications probe driver extensions
        // (INTZ, NULL, ATOC, A2M1, ...): name each one once.
        static std::mutex fourcc_mutex;
        static std::map<u32, bool> fourcc_seen;
        std::lock_guard<std::mutex> fourcc_lock(fourcc_mutex);
        if (fourcc_seen.emplace(check_format, true).second) {
            std::fprintf(stderr,
                         "[d3d9] CheckDeviceFormat vendor FOURCC '%c%c%c%c' "
                         "usage=0x%x rtype=%u\n",
                         static_cast<char>(check_format & 0xFF),
                         static_cast<char>((check_format >> 8) & 0xFF),
                         static_cast<char>((check_format >> 16) & 0xFF),
                         static_cast<char>((check_format >> 24) & 0xFF),
                         usage, resource_type);
        }
    }
    // Buffers keep the plain format check; images ask the table every
    // Create* also enforces.
    const bool buffer = resource_type == 6 || resource_type == 7;
    const u32 resource_answer =
        buffer ? (format_supported(check_format) ? D3D_OK
                                                 : D3DERR_NOTAVAILABLE)
               : d3d9_check_format_usage(check_format, resource_type,
                                         usage);
    const bool ok = valid_adapter(adapter, device_type) &&
                    format_supported(adapter_format) &&
                    resource_type >= 1 && resource_type <= 7 &&
                    resource_answer != D3DERR_NOTAVAILABLE &&
                    vertex_texture_compatible && legacy_bump_compatible;
    VITREO_TRACE("[d3d9] CheckDeviceFormat adapter=%u type=%u "
                 "afmt=0x%x usage=0x%x rtype=%u cfmt=0x%x -> %s\n",
                 adapter, device_type, adapter_format, usage,
                 resource_type, check_format,
                 ok ? "OK" : "NOTAVAILABLE");
    m.set_return(ok ? resource_answer : D3DERR_NOTAVAILABLE);
}

// IDirect3D9::CheckDeviceMultiSampleType
[[gnu::always_inline]] void D3D9Manager::direct3d9_check_device_multisample_type(Marshaler& m) {
    const u32 adapter = static_cast<u32>(m.arg(1));
    const u32 device_type = static_cast<u32>(m.arg(2));
    const u32 surface_format = static_cast<u32>(m.arg(3));
    const u32 sample_type = static_cast<u32>(m.arg(5));
    const GuestAddr quality_out = m.arg_ptr(6);
    const bool supported = valid_adapter(adapter, device_type) &&
                           format_supported(surface_format) &&
                           d3d9_multisample_supported(m_backend,
                                                      sample_type);
    const u32 levels =
        supported ? d3d9_multisample_quality_levels(m_backend, sample_type)
                  : 0u;
    if (quality_out != 0 && m.write_u32(quality_out, levels).is_err()) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    m.set_return(supported ? D3D_OK : D3DERR_NOTAVAILABLE);
}

// IDirect3D9::CheckDepthStencilMatch
[[gnu::always_inline]] void D3D9Manager::direct3d9_check_depth_stencil_match(Marshaler& m) {
    const u32 adapter = static_cast<u32>(m.arg(1));
    const u32 device_type = static_cast<u32>(m.arg(2));
    const u32 adapter_format = static_cast<u32>(m.arg(3));
    const u32 render_target_format = static_cast<u32>(m.arg(4));
    const u32 depth_format = static_cast<u32>(m.arg(5));
    m.set_return(valid_adapter(adapter, device_type) &&
                         format_supported(adapter_format) &&
                         format_supported(render_target_format) &&
                         format_supported(depth_format)
                     ? D3D_OK
                     : D3DERR_NOTAVAILABLE);
}

// IDirect3D9::CheckDeviceFormatConversion
[[gnu::always_inline]] void D3D9Manager::direct3d9_check_device_format_conversion(Marshaler& m) {
    const u32 adapter = static_cast<u32>(m.arg(1));
    const u32 device_type = static_cast<u32>(m.arg(2));
    const u32 source = static_cast<u32>(m.arg(3));
    const u32 target = static_cast<u32>(m.arg(4));
    // No D3D9 blit/conversion path is exposed yet. Identity conversion is
    // the only conversion contract that can be claimed.
    m.set_return(valid_adapter(adapter, device_type) &&
                         source == target && format_supported(source)
                     ? D3D_OK
                     : D3DERR_NOTAVAILABLE);
}

// IDirect3D9::GetDeviceCaps
[[gnu::always_inline]] void D3D9Manager::direct3d9_get_device_caps(Marshaler& m) {
    const u32 adapter = static_cast<u32>(m.arg(1));
    const u32 device_type = static_cast<u32>(m.arg(2));
    const GuestAddr caps_out = m.arg_ptr(3);
    if (!valid_adapter(adapter, device_type) || caps_out == 0) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    std::array<u8, D3DCAPS9_SIZE> caps{};
    fill_d3d9_device_caps(caps, D3DDEVTYPE_HAL, adapter);
    if (m.memory().write_bytes(caps_out, caps.data(),
                               caps.size()).is_err()) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    m.set_return(D3D_OK);
}

// IDirect3D9::GetAdapterMonitor
[[gnu::always_inline]] void D3D9Manager::direct3d9_get_adapter_monitor(Marshaler& m) {
    const u32 adapter = static_cast<u32>(m.arg(1));
    m.set_return(adapter == 0 ? PRIMARY_MONITOR_HANDLE : 0);
}

u32 d3d9_adapter_mode_format(u32 requested, bool low_color_emulated) noexcept {
    return adapter_mode_format(requested, low_color_emulated);
}

u32 D3D9Manager::write_display_mode_ex(Marshaler& m, GuestAddr mode_out,
                                       GuestAddr rotation_out,
                                       bool mode_required) {
    // D3DDISPLAYMODEEX {Size, Width, Height, RefreshRate, Format,
    // ScanLineOrdering}: 24 bytes on x86 and x64 (d3d9ex_sdk.hpp). Learn:
    // Size "should always be set to sizeof(D3DDISPLAYMODEEX)".
    static_assert(sdk::D3DDISPLAYMODEEX_SIZE_X86 == sdk::D3DDISPLAYMODEEX_SIZE_X64);
    if (mode_out == 0 && mode_required) return D3DERR_INVALIDCALL;
    std::array<u32, 4> mode{};
    if (!current_display_mode(mode)) return D3DERR_INVALIDCALL;
    if (mode_out != 0) {
        const auto size = m.read_u32(mode_out + sdk::D3DDISPLAYMODEEX_Size_X86);
        if (size.is_err() || size.value() != sdk::D3DDISPLAYMODEEX_SIZE_X86) {
            return D3DERR_INVALIDCALL;
        }
        if (m.write_u32(mode_out + sdk::D3DDISPLAYMODEEX_Width_X86, mode[0]).is_err() ||
            m.write_u32(mode_out + sdk::D3DDISPLAYMODEEX_Height_X86, mode[1]).is_err() ||
            m.write_u32(mode_out + sdk::D3DDISPLAYMODEEX_RefreshRate_X86, mode[2]).is_err() ||
            m.write_u32(mode_out + sdk::D3DDISPLAYMODEEX_Format_X86, mode[3]).is_err() ||
            m.write_u32(mode_out + sdk::D3DDISPLAYMODEEX_ScanLineOrdering_X86,
                        sdk::D3DSCANLINEORDERING_PROGRESSIVE).is_err()) {
            return D3DERR_INVALIDCALL;
        }
    }
    // The host desktop is never rotated.
    if (rotation_out != 0 &&
        m.write_u32(rotation_out, sdk::D3DDISPLAYROTATION_IDENTITY).is_err()) {
        return D3DERR_INVALIDCALL;
    }
    return D3D_OK;
}

namespace {
/// A D3DDISPLAYMODEFILTER the Ex enumeration accepts: Size must be the
/// structure's size; the format is matched like EnumAdapterModes' format.
/// Every Vitreo mode is progressive, so UNKNOWN and PROGRESSIVE select
/// them all and INTERLACED none.
struct ModeFilter {
    u32 format{D3DFMT_UNKNOWN};
    bool interlaced_only{false};
};
[[nodiscard]] bool read_mode_filter(Marshaler& m, GuestAddr address,
                                    bool low_color, ModeFilter& out) {
    if (address == 0) return false;
    const auto size = m.read_u32(address + sdk::D3DDISPLAYMODEFILTER_Size_X86);
    const auto format = m.read_u32(address + sdk::D3DDISPLAYMODEFILTER_Format_X86);
    const auto order =
        m.read_u32(address + sdk::D3DDISPLAYMODEFILTER_ScanLineOrdering_X86);
    if (size.is_err() || format.is_err() || order.is_err() ||
        size.value() != sdk::D3DDISPLAYMODEFILTER_SIZE_X86 ||
        order.value() > sdk::D3DSCANLINEORDERING_INTERLACED) {
        return false;
    }
    out.format = adapter_mode_format(format.value(), low_color);
    out.interlaced_only = order.value() == sdk::D3DSCANLINEORDERING_INTERLACED;
    return true;
}
} // namespace

void D3D9Manager::dispatch_direct3d9_ex(Marshaler& m, usize slot, u32 self) {
    const ComObject* entry = find(self, D3D9InterfaceId::Direct3D9);
    if (entry == nullptr || !entry->ex) {
        // Only an object Direct3DCreate9Ex made has these slots.
        m.set_return(slot == 17 ? 0u : D3DERR_INVALIDCALL);
        return;
    }
    const u32 adapter = static_cast<u32>(m.arg(1));
    switch (slot) {
    case 17: { // UINT GetAdapterModeCountEx(Adapter, CONST FILTER*)
        // Learn: zero means "no such display mode is supported or simply
        // this monitor is no longer available".
        ModeFilter filter;
        u32 desktop_width = 0;
        u32 desktop_height = 0;
        if (adapter != 0 ||
            !read_mode_filter(m, m.arg_ptr(2), m_low_color_modes_emulated,
                              filter) ||
            filter.format == D3DFMT_UNKNOWN || filter.interlaced_only ||
            !desktop_display_size(desktop_width, desktop_height)) {
            m.set_return(0u);
            return;
        }
        m.set_return(count_adapter_modes(desktop_width, desktop_height));
        return;
    }
    case 18: { // EnumAdapterModesEx(Adapter, FILTER*, Mode, MODEEX*)
        ModeFilter filter;
        const u32 mode_index = static_cast<u32>(m.arg(3));
        const GuestAddr mode_out = m.arg_ptr(4);
        u32 desktop_width = 0;
        u32 desktop_height = 0;
        u32 width = 0;
        u32 height = 0;
        if (adapter != 0 || mode_out == 0 ||
            !read_mode_filter(m, m.arg_ptr(2), m_low_color_modes_emulated,
                              filter) ||
            filter.format == D3DFMT_UNKNOWN || filter.interlaced_only ||
            !desktop_display_size(desktop_width, desktop_height) ||
            !resolve_adapter_mode(desktop_width, desktop_height, mode_index,
                                  width, height)) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        const auto size = m.read_u32(mode_out);
        if (size.is_err() || size.value() != sdk::D3DDISPLAYMODEEX_SIZE_X86) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        // RefreshRate is reported as EnumAdapterModes reports it.
        if (m.write_u32(mode_out + sdk::D3DDISPLAYMODEEX_Width_X86, width).is_err() ||
            m.write_u32(mode_out + sdk::D3DDISPLAYMODEEX_Height_X86, height).is_err() ||
            m.write_u32(mode_out + sdk::D3DDISPLAYMODEEX_RefreshRate_X86, 0).is_err() ||
            m.write_u32(mode_out + sdk::D3DDISPLAYMODEEX_Format_X86, filter.format).is_err() ||
            m.write_u32(mode_out + sdk::D3DDISPLAYMODEEX_ScanLineOrdering_X86,
                        sdk::D3DSCANLINEORDERING_PROGRESSIVE).is_err()) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
        return;
    }
    case 19: // GetAdapterDisplayModeEx(Adapter, MODEEX*, ROTATION*)
        // Learn: pMode "Can be set to NULL"; pRotation may be NULL.
        if (adapter != 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(write_display_mode_ex(m, m.arg_ptr(2), m.arg_ptr(3),
                                           false));
        return;
    case 20: // CreateDeviceEx(.., pPresentationParameters,
             //   pFullscreenDisplayMode, ppReturnedDeviceInterface)
        create_device_common(m, self, true, m.arg_ptr(6), 7);
        return;
    case 21: { // GetAdapterLUID(Adapter, LUID*)
        // Learn: the LUID maps the adapter across D3D9 and DXGI, so it is
        // the one IDXGIAdapter::GetDesc reports.
        const GuestAddr luid = m.arg_ptr(2);
        if (adapter != 0 || luid == 0 ||
            m.write_u32(luid, display_device_identity::ADAPTER_LUID_LOW).is_err() ||
            m.write_u32(luid + 4, display_device_identity::ADAPTER_LUID_HIGH).is_err()) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
        return;
    }
    default:
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
}

void D3D9Manager::dispatch_direct3d9(Marshaler& m, usize slot, u32 self) {
    usize method_count = 0;
    const D3D9MethodDesc* methods =
        d3d9_interface_methods(D3D9InterfaceId::Direct3D9, method_count);
    VITREO_TRACE("[d3d9] IDirect3D9::%s(this=0x%08x)\n",
                 methods[slot].name, self);

    if (dispatch_unknown(m, slot, self, D3D9InterfaceId::Direct3D9)) return;

    switch (slot) {
    case 3:
        // Vitreo does not expose a pluggable software rasterizer.
        m.set_return(E_NOTIMPL_D3D);
        return;
    case 4:
        m.set_return(m_backend != nullptr && m_backend->available() ? 1 : 0);
        return;
    case 5: // GetAdapterIdentifier
        direct3d9_get_adapter_identifier(m);
        return;
    case 6: // GetAdapterModeCount
        direct3d9_get_adapter_mode_count(m);
        return;
    case 7: // EnumAdapterModes
        direct3d9_enum_adapter_modes(m);
        return;
    case 8: // GetAdapterDisplayMode
        direct3d9_get_adapter_display_mode(m);
        return;
    case 9: // CheckDeviceType
        direct3d9_check_device_type(m);
        return;
    case 10: // CheckDeviceFormat
        direct3d9_check_device_format(m);
        return;
    case 11: // CheckDeviceMultiSampleType
        direct3d9_check_device_multisample_type(m);
        return;
    case 12: // CheckDepthStencilMatch
        direct3d9_check_depth_stencil_match(m);
        return;
    case 13: // CheckDeviceFormatConversion
        direct3d9_check_device_format_conversion(m);
        return;
    case 14: // GetDeviceCaps
        direct3d9_get_device_caps(m);
        return;
    case 15:
        direct3d9_get_adapter_monitor(m);
        return;
    case 16: // CreateDevice
        create_device(m, self);
        return;
    case 17: // GetAdapterModeCountEx
    case 18: // EnumAdapterModesEx
    case 19: // GetAdapterDisplayModeEx
    case 20: // CreateDeviceEx
    case 21: // GetAdapterLUID
        dispatch_direct3d9_ex(m, slot, self);
        return;
    default:
        m.set_return(E_NOTIMPL_D3D);
        return;
    }
}

// =============================================================================
// Thunk table
// =============================================================================

static void impl_Direct3DCreate9(Marshaler& m, D3D9Manager& manager) {
    m.set_return(manager.direct3d_create9(static_cast<u32>(m.arg(0))));
}

static void impl_Direct3DCreate9Ex(Marshaler& m, D3D9Manager& manager) {
    m.set_return(manager.direct3d_create9_ex(
        m, static_cast<u32>(m.arg(0)), m.arg_ptr(1)));
}

/// `IDirect3D9* WINAPI Direct3DCreate9On12(UINT SDKVersion,
///     D3D9ON12_ARGS* pOverrideList, UINT NumOverrideEntries)` (um\d3d9on12.h).
/// D3D9ON12_ARGS is { BOOL Enable9On12; IUnknown* pD3D12Device;
/// IUnknown* ppD3D12Queues[MAX_D3D9ON12_QUEUES = 2]; UINT NumQueues;
/// UINT NodeMask; } -- 24 bytes on x86, 40 on x64.
///
/// Measured on Windows 11: a null list, a disabled entry, and an enabled
/// entry with no device all return an ordinary working IDirect3D9 (9On12
/// then creates its own D3D12 device, invisibly to the caller). The one case
/// with observable interop is an entry that hands in the caller's own
/// ID3D12Device: the caller will QueryInterface for IDirect3DDevice9On12 and
/// share D3D12 resources, which this D3D9 (not layered on D3D12) cannot do.
/// Returns false when the factory must refuse, else true to continue as
/// Direct3DCreate9.
static bool d3d9on12_overrides_supported(Marshaler& m, GuestAddr list,
                                         u32 count) {
    const usize stride = m.cpu_is_64bit() ? 40 : 24;
    const usize device_offset = m.cpu_is_64bit() ? 8 : 4;
    for (u32 index = 0; index < count; ++index) {
        const GuestAddr entry = list + index * stride;
        const auto enable = m.read_u32(entry);
        const auto device = m.read_ptr(entry + device_offset);
        if (enable.is_err() || device.is_err()) return false;
        if (enable.value() != 0 && device.value() != 0) {
            d3d9_log_unimplemented_once("d3d9!Direct3DCreate9On12",
                                   "caller-supplied ID3D12Device interop");
            return false;
        }
    }
    return true;
}

static void impl_Direct3DCreate9On12(Marshaler& m, D3D9Manager& manager) {
    const u32 sdk_version = static_cast<u32>(m.arg(0));
    const GuestAddr list = m.arg_ptr(1);
    const u32 count = static_cast<u32>(m.arg(2));
    if (list != 0 && !d3d9on12_overrides_supported(m, list, count)) {
        m.set_return(0);
        return;
    }
    m.set_return(manager.direct3d_create9(sdk_version));
}

/// `HRESULT WINAPI Direct3DCreate9On12Ex(UINT SDKVersion, D3D9ON12_ARGS*
///     pOverrideList, UINT NumOverrideEntries, IDirect3D9Ex**)`: the Ex
/// factory with the same override rules as Direct3DCreate9On12.
static void impl_Direct3DCreate9On12Ex(Marshaler& m, D3D9Manager& manager) {
    const u32 sdk_version = static_cast<u32>(m.arg(0));
    const GuestAddr list = m.arg_ptr(1);
    const u32 count = static_cast<u32>(m.arg(2));
    const GuestAddr object_out = m.arg_ptr(3);
    if (object_out != 0) (void)m.write_ptr(object_out, 0);
    if (!d3d9_sdk_version_supported(sdk_version)) {
        m.set_return(D3DERR_NOTAVAILABLE);
        return;
    }
    if (list != 0 && !d3d9on12_overrides_supported(m, list, count)) {
        m.set_return(D3DERR_NOTAVAILABLE);
        return;
    }
    m.set_return(manager.direct3d_create9_ex(m, sdk_version, object_out));
}

/// Export signature: `void WINAPI DebugSetMute(void)` (DebugSetMute@0).
/// A mistaken 1-arg stdcall popped the return address and faulted at the
/// first call (unmapped branch target 0x1 after GetProcAddress succeeded).
static void impl_DebugSetMute(Marshaler& m) {
    m.set_return(0);
}

/// `IDirect3DShaderValidator9* WINAPI Direct3DShaderValidatorCreate9(void)`.
/// Measured on Windows 11 (d3d9_exports_probe): retail d3d9.dll returns a
/// validator object, x86 and x64. IDirect3DShaderValidator9 is undocumented,
/// so Vitreo returns NULL -- the factory's failure value, which callers
/// null-check before skipping validation -- and says so once.
static void impl_Direct3DShaderValidatorCreate9(Marshaler& m) {
    d3d9_log_unimplemented_once("d3d9!Direct3DShaderValidatorCreate9",
                           "IDirect3DShaderValidator9 (undocumented)");
    m.set_return(0);
}

/// `void WINAPI DebugSetLevel(void)`: the retail prologue is the same no-op
/// body as DebugSetMute with a plain `ret` (no argument bytes).
static void impl_DebugSetLevel(Marshaler& m) {
    m.set_return(0);
}

/// `Direct3D9EnableMaximizedWindowedModeShim(DWORD)`: undocumented, one
/// DWORD argument (retail `ret 4`). Measured: returns 0 for 0, 1 and 2 and
/// leaves last-error alone. It latches an application-compatibility shim
/// for maximized windowed presentation; Vitreo's presentation has no such
/// shim to switch, so nothing else is observable.
static void impl_Direct3D9EnableMaximizedWindowedModeShim(Marshaler& m) {
    (void)m.arg(0);
    m.set_return(0);
}

// PIX markers (SDK shared\d3d9.h). Ordinals from the SysWOW64 and
// System32 d3d9.dll export tables: 27 D3DPERF_BeginEvent, 28 EndEvent,
// 29 GetStatus, 30 QueryRepeatFrame, 31 SetMarker, 32 SetOptions,
// 33 SetRegion. All are WINAPI, so each must remove exactly its argument
// bytes: a missing export is bound to a fail stub that cannot know its
// arity, so it would leave the argument of SetOptions(1) on the stack and
// the caller's /GS check would fail.
// No profiler is attached, so GetStatus is 0 and the event calls do
// not record. BeginEvent/EndEvent return -1 in that case (the documented
// failure value of BeginEvent), QueryRepeatFrame returns FALSE, and
// SetOptions changes nothing observable. Last-error is left untouched.
// Measured: tools/oracle_probe/d3d9_perf_probe{32,64}.expected.
static void d3d9_D3DPERF_BeginEvent(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg_ptr(1);
    m.set_return(static_cast<u64>(static_cast<i64>(-1)));
}

static void d3d9_D3DPERF_EndEvent(Marshaler& m) {
    m.set_return(static_cast<u64>(static_cast<i64>(-1)));
}

static void d3d9_D3DPERF_GetStatus(Marshaler& m) { m.set_return(0); }

static void d3d9_D3DPERF_QueryRepeatFrame(Marshaler& m) { m.set_return(0); }  // FALSE

static void d3d9_D3DPERF_SetMarker(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg_ptr(1);
}

static void d3d9_D3DPERF_SetOptions(Marshaler& m) { (void)m.arg(0); }  // DWORD dwOptions

static void d3d9_D3DPERF_SetRegion(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg_ptr(1);
}

namespace {
// Ordinals from the Windows 11 SysWOW64 and System32 d3d9.dll export
// tables (tools/oracle_probe/d3d9_exports_probe{32,64}.winoracle-gpu
// .expected). Not exported here: PSGPError (25, throws a C++ exception
// carrying D3DERR_INVALIDCALL) and PSGPSampleTexture (26), private hooks
// of the old processor-specific geometry pipeline with no documented
// signature, and the unnamed private ordinals 16-19, 22 and 23.
constexpr ExportRow<D3D9Manager> kD3d9Exports[] = {
    row<D3D9Manager, impl_Direct3DCreate9On12>("Direct3DCreate9On12", 20, 12),
    row<D3D9Manager, impl_Direct3DCreate9On12Ex>("Direct3DCreate9On12Ex", 21, 16),
    row<D3D9Manager, impl_Direct3DShaderValidatorCreate9>("Direct3DShaderValidatorCreate9", 24, 0),
    row<D3D9Manager, impl_DebugSetLevel>("DebugSetLevel", 34, 0),
    row<D3D9Manager, impl_DebugSetMute>("DebugSetMute", 35, 0),
    row<D3D9Manager, impl_Direct3D9EnableMaximizedWindowedModeShim>(
        "Direct3D9EnableMaximizedWindowedModeShim", 36, 4),
    row<D3D9Manager, impl_Direct3DCreate9>("Direct3DCreate9", 37, 4),
    row<D3D9Manager, impl_Direct3DCreate9Ex>("Direct3DCreate9Ex", 38, 8),
    row<D3D9Manager, d3d9_D3DPERF_BeginEvent>("D3DPERF_BeginEvent", 27, 8),
    row<D3D9Manager, d3d9_D3DPERF_EndEvent>("D3DPERF_EndEvent", 28, 0),
    row<D3D9Manager, d3d9_D3DPERF_GetStatus>("D3DPERF_GetStatus", 29, 0),
    row<D3D9Manager, d3d9_D3DPERF_QueryRepeatFrame>("D3DPERF_QueryRepeatFrame", 30, 0),
    row<D3D9Manager, d3d9_D3DPERF_SetMarker>("D3DPERF_SetMarker", 31, 8),
    row<D3D9Manager, d3d9_D3DPERF_SetOptions>("D3DPERF_SetOptions", 32, 4),
    row<D3D9Manager, d3d9_D3DPERF_SetRegion>("D3DPERF_SetRegion", 33, 8),
};
}  // namespace

namespace {

/// DirectHandler::slot of a D3D9 COM method: its interface and vtable slot.
[[nodiscard]] constexpr u32 com_method_id(D3D9InterfaceId iface,
                                          usize slot) noexcept {
    return static_cast<u32>(iface) << 16 | static_cast<u32>(slot);
}

/// A COM method as its export's direct entry (DirectHandler).
void d3d9_com_method(void* context, Marshaler& m, u32 id) {
    static_cast<D3D9Manager*>(context)->impl_method(
        m, static_cast<D3D9InterfaceId>(id >> 16), id & 0xFFFFu);
}

[[nodiscard]] bool d3d9_brief_com_method(void* context, Marshaler& m, u32 id) {
    return static_cast<D3D9Manager*>(context)->brief_method(
        m, static_cast<D3D9InterfaceId>(id >> 16), id & 0xFFFFu);
}

}  // namespace

DllExports create_d3d9_thunks(D3D9Manager& manager) {
    DllExports exports;
    append_rows(exports, kD3d9Exports, manager);

    for (usize index = 0; index < D3D9_INTERFACE_COUNT; ++index) {
        const auto iface = static_cast<D3D9InterfaceId>(index);
        usize count = 0;
        const D3D9MethodDesc* methods = d3d9_interface_methods(iface, count);
        for (usize slot = 0; slot < count; ++slot) {
            const InChainClass in_chain = d3d9_method_in_chain_class(iface, slot);
            if (in_chain_eligible(in_chain)) {
                DirectHandler direct{&d3d9_com_method, &manager,
                                     com_method_id(iface, slot)};
                // The brief form skips what these two diagnostics record.
                if (d3d9_method_is_brief(iface, slot) &&
                    !d3d9_coverage_enabled() &&
                    !d3d9_resources_detail::d3d9_texture_lifetime_diag_enabled()) {
                    direct.brief = &d3d9_brief_com_method;
                    direct.leaf = d3d9_method_is_leaf(iface, slot);
                }
                exports.entries.push_back(make_direct_export(
                    d3d9_method_export_name(iface, slot), direct,
                    methods[slot].stdcall_bytes, in_chain));
                continue;
            }
            exports.entries.push_back(ExportEntry{
                d3d9_method_export_name(iface, slot), 0,
                [&manager, iface, slot](Marshaler& m) {
                    manager.impl_method(m, iface, slot);
                },
                methods[slot].stdcall_bytes,
            });
        }
    }
    return exports;
}

} // namespace vitreo::winapi::d3d9
