// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d9.hpp
/// @brief D3D9 (d3d9.dll) guest COM frontend and thunk definitions.
///
/// The frontend owns only Windows-visible behavior: guest COM object memory,
/// vtables, interface identity, reference counting, argument validation, and
/// the D3D9 state that a guest can read back. All GPU work goes through the
/// shared `graphics::GraphicsBackendDevice` contract that the DirectX, Vulkan,
/// and OpenGL frontends share; there is no D3D9-private backend.

#include <vitreo/common.hpp>
#include "core/sync/recursive_lock.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "winapi/core/thunk_registry.hpp"
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo {
class GuestMemory;
}

namespace vitreo::graphics {
struct FFPipelineState;
}

namespace vitreo::winapi::inline d3d9 {

struct D3d9DrawSnapshot;
struct D3d9StreamSource;
struct D3d9ClearSnapshot;
struct D3d9ColorFillSnapshot;
class D3d9SubmitQueue;

// =============================================================================
// D3D9 Constants
// =============================================================================

constexpr u32 D3D_SDK_VERSION = 32;

/// Whether a Direct3DCreate9* SDKVersion argument is accepted: 32
/// (D3D_SDK_VERSION) or 31 (D3D9b_SDK_VERSION), either optionally with the
/// D3D_DEBUG_INFO bit 0x80000000 (shared\d3d9.h). Measured by
/// tools/oracle_probe/d3d9_exports_probe.
[[nodiscard]] constexpr bool d3d9_sdk_version_supported(u32 sdk_version) {
    const u32 version = sdk_version & 0x7FFFFFFFu;
    return version == D3D_SDK_VERSION || version == 31u;
}

/// One `[vitreo] UNIMPLEMENTED <api>: <what>` line per distinct pair.
void d3d9_log_unimplemented_once(const char* api, const char* what);

constexpr u32 D3D_OK = 0;
constexpr u32 D3DERR_INVALIDCALL = 0x8876086C;
constexpr u32 D3DERR_NOTAVAILABLE = 0x8876086A;
/// Success code: the format is usable, without automatic mipmap generation.
constexpr u32 D3DOK_NOAUTOGEN = 0x0876086F;
constexpr u32 D3DERR_NOTFOUND_D3D = 0x88760866;
constexpr u32 D3DERR_MOREDATA = 0x88760867;
constexpr u32 D3DERR_DEVICELOST = 0x88760868;
constexpr u32 D3DERR_DEVICENOTRESET = 0x88760869;
constexpr u32 D3DERR_OUTOFVIDEOMEMORY = 0x8876017C;
constexpr u32 E_NOINTERFACE_D3D = 0x80004002;
constexpr u32 E_POINTER_D3D = 0x80004003;
constexpr u32 E_NOTIMPL_D3D = 0x80004001;
constexpr u32 E_INVALIDARG_D3D = 0x80070057;
constexpr u32 E_OUTOFMEMORY_D3D = 0x8007000E;

/// SetPrivateData flag: buffer at pData holds an IUnknown* (sizeof pointer).
/// Vitreo AddRefs known D3D9 ComObjects; unknown guest pointers → INVALIDCALL.
constexpr u32 D3DSPD_IUNKNOWN = 1;

constexpr u32 D3DDEVTYPE_HAL = 1;
constexpr u32 D3DFMT_UNKNOWN = 0;
constexpr u32 D3DFMT_A8R8G8B8 = 21;
constexpr u32 D3DFMT_X8R8G8B8 = 22;
constexpr u32 D3DFMT_A8P8 = 40; // 8-bit palette index + 8-bit alpha
constexpr u32 D3DFMT_P8 = 41;   // 8-bit palette index
constexpr u32 D3DFMT_INDEX16 = 101;
constexpr u32 D3DFMT_INDEX32 = 102;
constexpr u32 D3DMULTISAMPLE_NONE = 0;
constexpr u32 D3DMULTISAMPLE_NONMASKABLE = 1;
constexpr u32 D3DPRESENTFLAG_LOCKABLE_BACKBUFFER = 0x1;
constexpr u32 D3DSWAPEFFECT_DISCARD = 1;
constexpr u32 D3DPOOL_DEFAULT = 0;
constexpr u32 D3DPOOL_MANAGED = 1;
constexpr u32 D3DPOOL_SYSTEMMEM = 2;
constexpr u32 D3DPOOL_SCRATCH = 3;

constexpr u32 D3DCLEAR_TARGET = 0x1;
constexpr u32 D3DCLEAR_ZBUFFER = 0x2;
constexpr u32 D3DCLEAR_STENCIL = 0x4;

constexpr u32 D3DBACKBUFFER_TYPE_MONO = 0;

/// D3DRESOURCETYPE
constexpr u32 D3DRTYPE_SURFACE = 1;
constexpr u32 D3DRTYPE_VOLUME = 2;
constexpr u32 D3DRTYPE_TEXTURE = 3;
constexpr u32 D3DRTYPE_VOLUMETEXTURE = 4;
constexpr u32 D3DRTYPE_CUBETEXTURE = 5;
constexpr u32 D3DRTYPE_VERTEXBUFFER = 6;
constexpr u32 D3DRTYPE_INDEXBUFFER = 7;

constexpr u32 D3DCUBE_FACE_COUNT = 6;

/// Lock flags whose Windows-visible effect the frontend must honor.
constexpr u32 D3DLOCK_READONLY = 0x10;
constexpr u32 D3DLOCK_DISCARD = 0x2000;
constexpr u32 D3DLOCK_NOOVERWRITE = 0x1000;

/// IDirect3DDevice9::ProcessVertices -- skip copying elements the vertex
/// operation does not touch (Microsoft Learn).
constexpr u32 D3DPV_DONOTCOPYDATA = 0x00000001;

/// IDirect3DDevice9::SetStreamSourceFreq -- indexed / instance stream flags
/// (d3d9types.h). Low 30 bits carry the instance count or step rate.
constexpr u32 D3DSTREAMSOURCE_INDEXEDDATA = 1u << 30;
constexpr u32 D3DSTREAMSOURCE_INSTANCEDATA = 2u << 30;

// -----------------------------------------------------------------------------
// D3DCAPS9 field offsets
// -----------------------------------------------------------------------------
//
// D3DCAPS9 is 76 four-byte fields (304 bytes). Its tail is easy to miscount
// because two of the last fields are embedded structures rather than DWORDs:
// StretchRectFilterCaps at 244, D3DVSHADERCAPS2_0 at 248 (16 bytes), and
// D3DPSHADERCAPS2_0 at 264 (20 bytes). Writing an adapter-group field past
// offset 244 therefore lands inside the shader caps and leaves the intended
// field zero, so these offsets are named rather than written inline.

constexpr usize D3DCAPS9_SIZE = 304;
constexpr usize D3DCAPS9_OFFSET_DEVICE_TYPE = 0;
constexpr usize D3DCAPS9_OFFSET_ADAPTER_ORDINAL = 4;
constexpr usize D3DCAPS9_OFFSET_CAPS = 8;
constexpr usize D3DCAPS9_OFFSET_CAPS2 = 12;
constexpr usize D3DCAPS9_OFFSET_CAPS3 = 16;
constexpr usize D3DCAPS9_OFFSET_PRESENTATION_INTERVALS = 20;
constexpr usize D3DCAPS9_OFFSET_CURSOR_CAPS = 24;
constexpr usize D3DCAPS9_OFFSET_DEV_CAPS = 28;
constexpr usize D3DCAPS9_OFFSET_PRIMITIVE_MISC_CAPS = 32;
constexpr usize D3DCAPS9_OFFSET_RASTER_CAPS = 36;
constexpr usize D3DCAPS9_OFFSET_ZCMP_CAPS = 40;
constexpr usize D3DCAPS9_OFFSET_SRC_BLEND_CAPS = 44;
constexpr usize D3DCAPS9_OFFSET_DEST_BLEND_CAPS = 48;
constexpr usize D3DCAPS9_OFFSET_ALPHA_CMP_CAPS = 52;
constexpr usize D3DCAPS9_OFFSET_SHADE_CAPS = 56;
constexpr usize D3DCAPS9_OFFSET_TEXTURE_CAPS = 60;
constexpr usize D3DCAPS9_OFFSET_TEXTURE_FILTER_CAPS = 64;
constexpr usize D3DCAPS9_OFFSET_CUBE_TEXTURE_FILTER_CAPS = 68;
constexpr usize D3DCAPS9_OFFSET_VOLUME_TEXTURE_FILTER_CAPS = 72;
constexpr usize D3DCAPS9_OFFSET_TEXTURE_ADDRESS_CAPS = 76;
constexpr usize D3DCAPS9_OFFSET_VOLUME_TEXTURE_ADDRESS_CAPS = 80;
constexpr usize D3DCAPS9_OFFSET_LINE_CAPS = 84;
constexpr usize D3DCAPS9_OFFSET_MAX_TEXTURE_WIDTH = 88;
constexpr usize D3DCAPS9_OFFSET_MAX_TEXTURE_HEIGHT = 92;
constexpr usize D3DCAPS9_OFFSET_MAX_VOLUME_EXTENT = 96;
constexpr usize D3DCAPS9_OFFSET_MAX_TEXTURE_REPEAT = 100;
constexpr usize D3DCAPS9_OFFSET_MAX_TEXTURE_ASPECT_RATIO = 104;
constexpr usize D3DCAPS9_OFFSET_MAX_ANISOTROPY = 108;
constexpr usize D3DCAPS9_OFFSET_MAX_VERTEX_W = 112;
constexpr usize D3DCAPS9_OFFSET_GUARD_BAND_LEFT = 116;
constexpr usize D3DCAPS9_OFFSET_GUARD_BAND_TOP = 120;
constexpr usize D3DCAPS9_OFFSET_GUARD_BAND_RIGHT = 124;
constexpr usize D3DCAPS9_OFFSET_GUARD_BAND_BOTTOM = 128;
constexpr usize D3DCAPS9_OFFSET_EXTENTS_ADJUST = 132;
constexpr usize D3DCAPS9_OFFSET_STENCIL_CAPS = 136;
constexpr usize D3DCAPS9_OFFSET_FVF_CAPS = 140;
constexpr usize D3DCAPS9_OFFSET_TEXTURE_OP_CAPS = 144;
constexpr usize D3DCAPS9_OFFSET_MAX_TEXTURE_BLEND_STAGES = 148;
constexpr usize D3DCAPS9_OFFSET_MAX_SIMULTANEOUS_TEXTURES = 152;
constexpr usize D3DCAPS9_OFFSET_VERTEX_PROCESSING_CAPS = 156;
constexpr usize D3DCAPS9_OFFSET_MAX_ACTIVE_LIGHTS = 160;
constexpr usize D3DCAPS9_OFFSET_MAX_USER_CLIP_PLANES = 164;
constexpr usize D3DCAPS9_OFFSET_MAX_VERTEX_BLEND_MATRICES = 168;
constexpr usize D3DCAPS9_OFFSET_MAX_VERTEX_BLEND_MATRIX_INDEX = 172;
constexpr usize D3DCAPS9_OFFSET_MAX_POINT_SIZE = 176;
constexpr usize D3DCAPS9_OFFSET_MAX_PRIMITIVE_COUNT = 180;
constexpr usize D3DCAPS9_OFFSET_MAX_VERTEX_INDEX = 184;
constexpr usize D3DCAPS9_OFFSET_MAX_STREAMS = 188;
constexpr usize D3DCAPS9_OFFSET_MAX_STREAM_STRIDE = 192;
constexpr usize D3DCAPS9_OFFSET_VERTEX_SHADER_VERSION = 196;
constexpr usize D3DCAPS9_OFFSET_MAX_VERTEX_SHADER_CONST = 200;
constexpr usize D3DCAPS9_OFFSET_PIXEL_SHADER_VERSION = 204;
constexpr usize D3DCAPS9_OFFSET_PIXEL_SHADER_1X_MAX_VALUE = 208;
constexpr usize D3DCAPS9_OFFSET_DEV_CAPS2 = 212;
constexpr usize D3DCAPS9_OFFSET_MAX_NPATCH_TESSELLATION_LEVEL = 216;
constexpr usize D3DCAPS9_OFFSET_MASTER_ADAPTER_ORDINAL = 224;
constexpr usize D3DCAPS9_OFFSET_ADAPTER_ORDINAL_IN_GROUP = 228;
constexpr usize D3DCAPS9_OFFSET_NUMBER_OF_ADAPTERS_IN_GROUP = 232;
constexpr usize D3DCAPS9_OFFSET_DECL_TYPES = 236;
constexpr usize D3DCAPS9_OFFSET_NUM_SIMULTANEOUS_RTS = 240;
constexpr usize D3DCAPS9_OFFSET_STRETCH_RECT_FILTER_CAPS = 244;
constexpr usize D3DCAPS9_OFFSET_VS20_CAPS = 248;
constexpr usize D3DCAPS9_OFFSET_PS20_CAPS = 264;
constexpr usize D3DCAPS9_OFFSET_VERTEX_TEXTURE_FILTER_CAPS = 284;
constexpr usize D3DCAPS9_OFFSET_MAX_VSHADER_INSTRUCTIONS_EXECUTED = 288;
constexpr usize D3DCAPS9_OFFSET_MAX_PSHADER_INSTRUCTIONS_EXECUTED = 292;
constexpr usize D3DCAPS9_OFFSET_MAX_VERTEX_SHADER_30_INSTRUCTION_SLOTS = 296;
constexpr usize D3DCAPS9_OFFSET_MAX_PIXEL_SHADER_30_INSTRUCTION_SLOTS = 300;

/// Fill a zeroed `D3DCAPS9` buffer with the HAL capabilities Vitreo reports.
/// @p device_type and @p adapter become `DeviceType` / `AdapterOrdinal`.
void fill_d3d9_device_caps(std::array<u8, D3DCAPS9_SIZE>& caps,
                           u32 device_type, u32 adapter) noexcept;

/// Raster sample count for a D3DMULTISAMPLE_TYPE + quality pair. NONE is 1.
/// NONMASKABLE quality indexes the supported 2/4/8 modes in that order.
[[nodiscard]] unsigned d3d9_raster_sample_count(
    u32 multi_sample_type, u32 multi_sample_quality,
    const ::vitreo::graphics::GraphicsBackendDevice* backend = nullptr) noexcept;

/// Whether CheckDeviceMultiSampleType / CreateDevice may accept @p type.
[[nodiscard]] bool d3d9_multisample_supported(
    const ::vitreo::graphics::GraphicsBackendDevice* backend,
    u32 multi_sample_type) noexcept;

/// Quality levels written through CheckDeviceMultiSampleType's last argument.
[[nodiscard]] u32 d3d9_multisample_quality_levels(
    const ::vitreo::graphics::GraphicsBackendDevice* backend,
    u32 multi_sample_type) noexcept;

/// D3DVIEWPORT9: X, Y, Width, Height, MinZ, MaxZ.
constexpr usize D3DVIEWPORT9_SIZE = 24;

// =============================================================================
// Interface / method description
// =============================================================================

/// Every COM interface the D3D9 frontend maps into guest memory.
enum class D3D9InterfaceId : u32 {
    Direct3D9 = 0,
    Device,
    SwapChain,
    Surface,
    Texture,
    VertexBuffer,
    IndexBuffer,
    VertexShader,
    PixelShader,
    StateBlock,
    VertexDeclaration,
    CubeTexture,
    Query,
    VolumeTexture,
    Volume,
    Count,
};

constexpr usize D3D9_INTERFACE_COUNT =
    static_cast<usize>(D3D9InterfaceId::Count);

struct D3D9MethodDesc {
    const char* name;
    /// x86 stdcall callee-pop byte count, including the implicit `this`.
    u16 stdcall_bytes;
};

/// Methods of @p iface in vtable order.
[[nodiscard]] const D3D9MethodDesc* d3d9_interface_methods(
    D3D9InterfaceId iface, usize& count) noexcept;

/// Number of vtable slots in @p iface.
[[nodiscard]] usize d3d9_interface_method_count(D3D9InterfaceId iface) noexcept;

/// Short interface name used in export names and logs ("Device", "Surface").
[[nodiscard]] const char* d3d9_interface_name(D3D9InterfaceId iface) noexcept;

/// Which pipeline-state table a `record_d3d9_state_use()` sample came from.
enum class D3D9StateKind : u32 {
    RenderState = 0,
    TextureStageState = 1,
    SamplerState = 2,
};

/// VITREO_D3D9_STATE_COVERAGE=1: record every distinct (kind, index, value)
/// a guest sets, and dump the set at exit. The vtable-slot coverage dump says
/// *that* a guest called SetRenderState; this says *which* states and values,
/// which is what an oracle scene has to reproduce to be meaningful.
void record_d3d9_state_use(D3D9StateKind kind, u32 index, u32 value) noexcept;

/// VITREO_D3D9_STATE_COVERAGE=1: record one guest vertex declaration, as a
/// printable signature, and dump the distinct set alongside the state tables.
/// Vertex formats are the one part of the draw path that no render-state dump
/// can reach, and a mistranslated element type displaces geometry without
/// touching any state a guest sets.
void record_d3d9_vertex_declaration(const std::string& signature) noexcept;

/// True when the state-coverage probe is on. Callers use it to skip building
/// a signature string on a path that runs thousands of times per load.
[[nodiscard]] bool d3d9_state_coverage_enabled_for_declarations() noexcept;

/// Synthetic export name backing one vtable slot, e.g. "_D3D9_Device_Clear".
[[nodiscard]] std::string d3d9_method_export_name(D3D9InterfaceId iface,
                                                  usize slot);

// Kept for the IDirect3D9 factory interface, whose slots are addressed
// directly by the existing registry wiring and tests.
constexpr usize D3D9_METHOD_COUNT = 17;

/// First Ex slot of the IDirect3D9 / IDirect3DDevice9 / IDirect3DSwapChain9
/// tables: the Ex interfaces derive from these and only append (SDK
/// shared\d3d9.h), so slot numbers at and past these are Ex methods.
constexpr usize D3D9EX_FIRST_SLOT = 17;
constexpr usize D3D9EX_DEVICE_FIRST_SLOT = 119;
constexpr usize D3D9EX_SWAP_CHAIN_FIRST_SLOT = 10;

// =============================================================================
// Shared resources (d3d9_sharing.cpp)
// =============================================================================

/// Which creation API made a shared resource. Learn "Feature Summary
/// (Direct3D 9 for Windows Vista)": "The API that you use to open a shared
/// resource must match the API that you used to create the shared resource."
enum class D3d9SharedKind : u32 {
    Texture = 1,
    RenderTarget = 2,
    DepthStencil = 3,
    OffscreenPlain = 4,
    CubeTexture = 5,
    VolumeTexture = 6,
    VertexBuffer = 7,
    IndexBuffer = 8,
};

/// The creator's description, stored with the shared storage so that an
/// opening anywhere can check it is "identical" (Learn: references to a
/// cross-process shared resource must have the same dimensions).
struct D3d9SharedDesc {
    D3d9SharedKind kind{D3d9SharedKind::Texture};
    u32 width{0};
    u32 height{0};
    u32 levels{1};
    u32 format{0};
    u32 usage{0};
    u32 pool{0};
    u32 multisample{0};
    u32 multisample_quality{0};
    bool lockable{false};
};

/// The pSharedHandle of one Create* call.
struct D3d9ShareRequest {
    /// pSharedHandle was not NULL.
    bool requested{false};
    GuestAddr handle_address{0};
    /// *pSharedHandle: 0 creates a shared resource, anything else opens one.
    u64 handle{0};
    /// The opened storage (set when @p handle opened a resource).
    std::unique_ptr<::vitreo::graphics::BackendTexture2D> opened;
};

[[nodiscard]] std::vector<u8> d3d9_shared_metadata(const D3d9SharedDesc& desc);
[[nodiscard]] bool d3d9_parse_shared_metadata(const std::vector<u8>& bytes,
                                              D3d9SharedDesc& desc);
/// The guest HANDLE value of shared storage @p id (0 when it cannot carry
/// one), and back. The values are the global "KMT" form DXGI's
/// IDXGIResource::GetSharedHandle uses: bit 30 set, bit 31 clear.
[[nodiscard]] u64 d3d9_shared_handle_value(u64 id) noexcept;
[[nodiscard]] u64 d3d9_shared_handle_id(u64 handle) noexcept;

// =============================================================================
// D3D9Manager
// =============================================================================

/// Implements the guest-visible D3D9 COM object graph over Vitreo's shared
/// graphics backend.
///
/// Every method either performs the real Windows-visible effect or fails.
/// Two failure codes are used deliberately and mean different
/// things:
///
/// * `D3DERR_INVALIDCALL` -- the guest's arguments or device state are invalid,
///   exactly as Windows would report.
/// * `E_NOTIMPL_D3D` -- the arguments are valid but Vitreo has no
///   implementation of that contract yet. Each such return logs the specific
///   missing contract. No method returns success without the side effect.
class D3D9Manager {
public:
    /// Every IDirect3D9Ex slot (the IDirect3D9 table plus its Ex extension).
    using MethodThunks = std::array<GuestAddr, D3D9EX_FIRST_SLOT + 5>;
    using InterfaceThunks = std::vector<GuestAddr>;
    using DisplaySizeResolver = std::function<bool(u32&, u32&)>;
    /// Resolve a guest HWND to its client-area size (GetClientRect width/
    /// height). Used when windowed BackBufferWidth/Height are 0.
    using ClientSizeResolver = std::function<bool(u32 /*hwnd*/, u32& /*width*/,
                                                  u32& /*height*/)>;
    /// Resolve a guest top-level HWND to the native presentation view the
    /// shared backend can attach a swap chain to. Returns nullptr when the
    /// window has no presentable native view.
    using PresentationViewResolver = std::function<void*(u32)>;
    /// Optional AddRef for a guest IUnknown* that is not a Vitreo D3D9 object.
    /// Composition root wires this to ComCoreManager::guest_iunknown_addref.
    /// Return 0 to reject (Set/GetPrivateData → D3DERR_INVALIDCALL).
    using GuestIUnknownAddRefFn = std::function<u32(u32 /*punk*/)>;
    /// Optional Release for a guest IUnknown* that is not a Vitreo D3D9 object.
    using GuestIUnknownReleaseFn = std::function<void(u32 /*punk*/)>;
    /// Drive the host window into/out of borderless fullscreen covering the
    /// display (same contract DirectDraw exclusive mode uses).
    using FullscreenFn = std::function<void(u32 /*hwnd*/, bool /*enable*/)>;
    /// Restyle the device window for exclusive mode and back (enter=true:
    /// drop the overlapped frame, make it topmost; false: restore).
    using DeviceWindowFn = std::function<void(u32 /*hwnd*/, bool /*enter*/)>;
    /// Publish the exclusive-mode logical resolution into user32/gdi metrics.
    using DisplayModeFn =
        std::function<void(u32 /*hwnd*/, u32 /*width*/, u32 /*height*/,
                           u32 /*bits*/)>;
    /// Show/hide the host OS cursor (CocoaBridge::set_cursor_visible).
    using CursorVisibleFn = std::function<void(bool /*visible*/)>;
    /// Warp the host cursor in guest screen coordinates (SetCursorPos space).
    using CursorPositionFn = std::function<void(i32 /*x*/, i32 /*y*/)>;
    /// Apply a SetCursorProperties bitmap on the host. Pixels are tightly
    /// packed top-down RGBA8. Return false to reject the call (D3DERR_INVALIDCALL).
    using CursorImageFn = std::function<bool(
        u32 /*width*/, u32 /*height*/, u32 /*hotspot_x*/, u32 /*hotspot_y*/,
        const u8* /*rgba*/, usize /*byte_count*/)>;

    D3D9Manager();
    ~D3D9Manager();
    D3D9Manager(const D3D9Manager&) = delete;
    D3D9Manager& operator=(const D3D9Manager&) = delete;

    /// gdi32, for the DCs IDirect3DSurface9::GetDC lends.
    void set_gdi_manager(GdiManager* gdi) noexcept { m_gdi = gdi; }

    void set_memory(GuestMemory* mem, bool is_64bit) {
        m_memory = mem;
        m_is_64bit = is_64bit;
    }
    void set_backend(::vitreo::graphics::GraphicsBackendDevice* backend) {
        m_backend = backend;
    }
    void set_display_size_resolver(DisplaySizeResolver resolver) {
        m_display_size_resolver = std::move(resolver);
    }
    void set_presentation_view_resolver(PresentationViewResolver resolver) {
        m_presentation_view_resolver = std::move(resolver);
    }
    /// Wire guest IUnknown AddRef/Release for D3DSPD_IUNKNOWN private data
    /// that is not a Vitreo-managed D3D9 ComObject. Unset → INVALIDCALL for
    /// unknown pointers (Vitreo objects still use the local fast path).
    void set_guest_iunknown_refcount(GuestIUnknownAddRefFn addref,
                                     GuestIUnknownReleaseFn release) {
        m_guest_iunknown_addref = std::move(addref);
        m_guest_iunknown_release = std::move(release);
    }
    void set_client_size_resolver(ClientSizeResolver resolver) {
        m_client_size_resolver = std::move(resolver);
    }
    void set_fullscreen_callback(FullscreenFn cb) {
        m_fullscreen_cb = std::move(cb);
    }
    void set_display_mode_callback(DisplayModeFn cb) {
        m_display_mode_cb = std::move(cb);
    }
    void set_device_window_callback(DeviceWindowFn cb) {
        m_device_window_cb = std::move(cb);
    }
    /// An exclusive back buffer size the adapter enumerates (EnumAdapterModes
    /// over the desktop mode). Windows refuses any other with INVALIDCALL.
    [[nodiscard]] bool is_enumerated_fullscreen_size(u32 width, u32 height) const;
    /// CreateDevice/Reset parameters pass the exclusive-mode size check
    /// (always true for Windowed = TRUE). Logs the refusal once per size.
    [[nodiscard]] bool exclusive_size_allowed(const u8* parameters) const;
    void set_cursor_visible_callback(CursorVisibleFn cb) {
        m_cursor_visible_cb = std::move(cb);
    }
    void set_cursor_position_callback(CursorPositionFn cb) {
        m_cursor_position_cb = std::move(cb);
    }
    void set_cursor_image_callback(CursorImageFn cb) {
        m_cursor_image_cb = std::move(cb);
    }
    /// Called with every COM object's address as it is destroyed (its
    /// reference count reached zero, or its owner tore it down). The D3D8
    /// frontend, whose objects front D3D9 objects, drops its wrapper here.
    using ObjectDestroyedFn = std::function<void(u32 /*object*/)>;
    void set_object_destroyed_callback(ObjectDestroyedFn cb) {
        m_object_destroyed_cb = std::move(cb);
    }
    /// Learn (EnumDisplaySettings): Windows 8 and later emulate display
    /// modes below 32 bpp for an image whose manifest does not target
    /// Windows 8 or later. Set from the process image at startup.
    void set_low_color_modes_emulated(bool emulated) {
        m_low_color_modes_emulated = emulated;
    }
    /// The interface of a live D3D9 COM object; false for unknown pointers.
    [[nodiscard]] bool object_interface(u32 object, D3D9InterfaceId& iface);

    /// Publish the guest-callable thunk address of every slot of @p iface.
    /// A vtable is only mapped once all of its slots are known.
    void set_interface_thunks(D3D9InterfaceId iface, InterfaceThunks thunks);

    /// Convenience overload for the IDirect3D9 factory interface.
    void set_method_thunks(MethodThunks thunks);

    [[nodiscard]] u32 direct3d_create9(u32 sdk_version);
    /// Direct3DCreate9Ex: an IDirect3D9Ex (an IDirect3D9 object of the Ex
    /// model) into *@p object_out; returns the HRESULT (d3d9_ex.cpp).
    [[nodiscard]] u32 direct3d_create9_ex(Marshaler& m, u32 sdk_version,
                                          GuestAddr object_out);

    /// Whether a top-level window is presentable now (D3D9Ex occlusion:
    /// S_PRESENT_OCCLUDED for a minimized or hidden window); Invalid for a
    /// handle that names no window.
    enum class WindowPresentState : u8 { Visible, Occluded, Invalid };
    using WindowPresentStateResolver =
        std::function<WindowPresentState(u32 /*hwnd*/)>;
    void set_window_present_state_resolver(WindowPresentStateResolver r) {
        m_window_present_state_resolver = std::move(r);
    }
    /// Where a window's client area lies in a native presentation view: the
    /// nearest self-or-ancestor window that has one (@p host_hwnd), the
    /// window's client origin in that host's client coordinates, and both
    /// client sizes. A windowed Present draws its destination rectangle
    /// there (Learn IDirect3DDevice9::Present: "in window client
    /// coordinates" of the destination window).
    struct PresentationHost {
        u32 host_hwnd{0};
        i32 offset_x{0};
        i32 offset_y{0};
        u32 host_client_width{0};
        u32 host_client_height{0};
        u32 client_width{0};
        u32 client_height{0};
    };
    using PresentationHostResolver =
        std::function<bool(u32 /*hwnd*/, PresentationHost& /*out*/)>;
    void set_presentation_host_resolver(PresentationHostResolver r) {
        m_presentation_host_resolver = std::move(r);
    }
    /// Refresh rate of the display the adapter drives, in Hz (0: unknown,
    /// 60 is used). Drives WaitForVBlank and the present statistics clock.
    using RefreshRateResolver = std::function<double()>;
    void set_refresh_rate_resolver(RefreshRateResolver r) {
        m_refresh_rate_resolver = std::move(r);
    }

    /// SetRenderState on the device itself, also while a state block is being
    /// recorded: for the states the D3D8 frontend sets of its own accord.
    void set_device_render_state(u32 device, u32 render_state, u32 value);

    /// Dispatch one vtable slot. `m.arg_ptr(0)` is the guest `this`.
    void impl_method(Marshaler& m, D3D9InterfaceId iface, usize slot);

    /// The same call on DirectThunk::brief's terms, for the slots
    /// d3d9_method_is_brief names: it makes the call and answers true, or
    /// answers false with nothing done when another thread is inside D3D9,
    /// or the call would destroy an object or has an error to report
    /// (d3d9_in_chain.cpp).
    [[nodiscard]] bool brief_method(Marshaler& m, D3D9InterfaceId iface,
                                    usize slot);

    /// Wait until queued D3D9 draws have been built into the open pass.
    void d3d9_cs_flush();
    /// Same wait; `clear_pipelines` drops the worker PSO cache (Reset/dtor).
    void d3d9_cs_drain(bool clear_pipelines = false);
    /// What became of draw `number` of the captured frame.
    static void draw_capture_outcome(u32 number, const char* dropped);

    // Retained name for the IDirect3D9 factory interface.
    void impl_D3D9Method(Marshaler& m, usize slot) {
        impl_method(m, D3D9InterfaceId::Direct3D9, slot);
    }

    // -------------------------------------------------------------------------
    // Guest COM object model
    // -------------------------------------------------------------------------
    //
    // The per-object state types are defined in the internal
    // `d3d9_state.hpp`, which the dispatch translation units share.

    struct SurfaceState;
    struct TextureState;
    struct VolumeState;
    struct BufferState;
    struct ShaderState;
    struct DeviceState;
    struct SwapChainState;
    struct StateBlockState;
    struct VertexDeclarationState;
    struct QueryState;

    /// One element of a vertex as an FVF or declaration describes it.
    struct FvfElement {
        u32 usage{0};
        u32 usage_index{0};
        u32 offset{0};
        ::vitreo::graphics::BackendVertexFormat format{
            ::vitreo::graphics::BackendVertexFormat::Float4};
        /// D3DVERTEXELEMENT9.Stream; FVF layouts always use stream 0.
        u32 stream{0};
    };

private:
    struct ComObject {
        D3D9InterfaceId iface{D3D9InterfaceId::Direct3D9};
        /// The object belongs to the Direct3D 9Ex model: an IDirect3D9 made
        /// by Direct3DCreate9Ex, a device made by one, and that device's swap
        /// chains. QueryInterface hands out the Ex IIDs only then.
        bool ex{false};
        u32 ref_count{1};
        u32 vtable{0};
        /// Owning device object address (0 for IDirect3D9 itself).
        u32 device{0};
        /// Application private data keyed by GUID.
        /// D3DSPD_IUNKNOWN entries store a guest IUnknown* and own one ref
        /// until replace, FreePrivateData, or object destroy.
        struct PrivateDataEntry {
            u32 flags{0};
            std::vector<u8> bytes;
        };
        std::map<std::array<u8, 16>, PrivateDataEntry> private_data;
        std::unique_ptr<SurfaceState> surface;
        std::unique_ptr<TextureState> texture;
        std::unique_ptr<VolumeState> volume;
        std::unique_ptr<BufferState> buffer;
        std::unique_ptr<ShaderState> shader;
        std::unique_ptr<DeviceState> device_state;
        /// Set for chains from CreateAdditionalSwapChain; implicit chain uses
        /// DeviceState presentation fields instead.
        std::unique_ptr<SwapChainState> swap_chain_state;
        std::unique_ptr<StateBlockState> state_block;
        std::unique_ptr<VertexDeclarationState> vertex_declaration;
        std::unique_ptr<QueryState> query;
    };

    [[nodiscard]] bool ensure_storage();
    [[nodiscard]] bool map_vtable(D3D9InterfaceId iface);
    [[nodiscard]] u32 alloc_com_object(D3D9InterfaceId iface, u32 device);
    friend class D3d9SubmitQueue;

    [[nodiscard]] ComObject* find(u32 object, D3D9InterfaceId iface);
    /// Say which method answered D3DERR_INVALIDCALL, with its arguments and
    /// the surfaces and textures among them: once per method and shape.
    void log_invalid_call(Marshaler& m, D3D9InterfaceId iface, usize slot);
    [[nodiscard]] std::string draw_state_text(u32 device);
    [[nodiscard]] ComObject* find_any(u32 object);
    [[nodiscard]] u32 add_ref(u32 object);
    [[nodiscard]] u32 release(u32 object);
    void destroy_object(u32 object);

    // -------------------------------------------------------------------------
    // Per-interface dispatch (one translation unit each)
    // -------------------------------------------------------------------------

    void dispatch_direct3d9(Marshaler& m, usize slot, u32 self);
    /// dispatch_direct3d9's slots (d3d9.cpp only).
    void direct3d9_get_adapter_identifier(Marshaler& m);
    void direct3d9_get_adapter_mode_count(Marshaler& m);
    void direct3d9_enum_adapter_modes(Marshaler& m);
    void direct3d9_get_adapter_display_mode(Marshaler& m);
    void direct3d9_check_device_type(Marshaler& m);
    void direct3d9_check_device_format(Marshaler& m);
    void direct3d9_check_device_multisample_type(Marshaler& m);
    void direct3d9_check_depth_stencil_match(Marshaler& m);
    void direct3d9_check_device_format_conversion(Marshaler& m);
    void direct3d9_get_device_caps(Marshaler& m);
    void direct3d9_get_adapter_monitor(Marshaler& m);
    void dispatch_device(Marshaler& m, usize slot, u32 self);
    /// Slot @p slot (3 or higher) of the device @p self, whose state is
    /// @p state.
    void device_method(Marshaler& m, usize slot, u32 self, DeviceState& state);
    /// The object binding method @p slot is about to give up its reference
    /// to, or 0 (d3d9_in_chain.cpp).
    [[nodiscard]] u32 binding_replaced_by(const Marshaler& m, usize slot,
                                          const DeviceState& state) const;
    /// dispatch_device's own slots (d3d9_device_dispatch.cpp only).
    void device_get_direct3d(Marshaler& m, DeviceState& state);
    void device_get_device_caps(Marshaler& m, DeviceState& state);
    void device_get_display_mode(Marshaler& m);
    void device_get_creation_parameters(Marshaler& m, DeviceState& state);
    void device_validate_device(Marshaler& m, usize slot, DeviceState& state,
                                const D3D9MethodDesc* methods);

    /// IDirect3DDevice9 slot groups `dispatch_device` routes to, one
    /// translation unit each (d3d9_device_*.cpp, d3d9_state_block.cpp,
    /// d3d9_vertex_input.cpp, d3d9_query.cpp).
    void dispatch_device_display(Marshaler& m, usize slot, DeviceState& state);
    void dispatch_device_swap_chain(Marshaler& m, usize slot, u32 self,
                                    DeviceState& state);
    /// dispatch_device_swap_chain's slots (d3d9_device_present.cpp only).
    void device_create_additional_swap_chain(Marshaler& m, u32 self,
                                             DeviceState& state);
    void device_get_swap_chain(Marshaler& m, DeviceState& state);
    void device_reset(Marshaler& m, u32 self, DeviceState& state);
    void device_present(Marshaler& m, u32 self, DeviceState& state);
    void device_get_back_buffer(Marshaler& m, DeviceState& state);
    void dispatch_device_create(Marshaler& m, usize slot, u32 self);
    void dispatch_device_scene(Marshaler& m, usize slot, DeviceState& state);
    /// dispatch_device_scene's per-call context and one phase per slot
    /// (d3d9_device_scene.cpp only).
    struct SceneDispatch;
    void dispatch_device_state(Marshaler& m, usize slot, DeviceState& state);
    void dispatch_device_state_blocks(Marshaler& m, usize slot, u32 self,
                                      DeviceState& state);
    /// Hand @p block to the guest as a new IDirect3DStateBlock9 at @p out.
    void return_state_block(Marshaler& m, u32 self, GuestAddr out,
                            std::unique_ptr<StateBlockState> block);
    void capture_state_block(StateBlockState& block, const DeviceState& state);
    void apply_state_block(const StateBlockState& block, DeviceState& state);
    void release_state_block(StateBlockState& block);
    /// Let @p slot name @p object (or 0) and own a reference to it.
    void set_reference(u32& slot, u32 object);
    /// SetStreamSource's part of @p stream, a device's or a state block's.
    void set_stream(D3d9StreamSource& stream, u32 buffer, u32 offset,
                    u32 stride);
    void dispatch_device_texture_state(Marshaler& m, usize slot,
                                       DeviceState& state);
    /// dispatch_device_texture_state's slots (d3d9_device_texture_state.cpp
    /// only).
    void device_get_texture(Marshaler& m, DeviceState& state);
    void device_set_texture(Marshaler& m, DeviceState& state);
    void device_get_texture_stage_state(Marshaler& m, DeviceState& state);
    void device_set_texture_stage_state(Marshaler& m, DeviceState& state);
    void device_get_sampler_state(Marshaler& m, DeviceState& state);
    void device_set_sampler_state(Marshaler& m, DeviceState& state);
    void device_set_palette_entries(Marshaler& m, DeviceState& state);
    void device_get_palette_entries(Marshaler& m, DeviceState& state);
    void device_set_current_texture_palette(Marshaler& m, DeviceState& state);
    void device_get_current_texture_palette(Marshaler& m, DeviceState& state);
    void dispatch_device_vertex_input(Marshaler& m, usize slot, u32 self,
                                      DeviceState& state);
    /// dispatch_device_vertex_input's arms (d3d9_vertex_input.cpp only).
    void device_create_vertex_declaration(Marshaler& m, u32 self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void device_set_vertex_declaration(Marshaler& m, DeviceState& state);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void device_get_vertex_declaration(Marshaler& m, DeviceState& state);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void device_set_stream_source(Marshaler& m, DeviceState& state);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void device_get_stream_source(Marshaler& m, DeviceState& state);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void device_set_stream_source_freq(Marshaler& m, DeviceState& state);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void device_set_indices(Marshaler& m, DeviceState& state);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void device_get_indices(Marshaler& m, DeviceState& state);
    void dispatch_device_shaders(Marshaler& m, usize slot, u32 self,
                                 DeviceState& state);
    void dispatch_device_query(Marshaler& m, usize slot, u32 self);

    /// IDirect3D9::CreateDevice.
    void create_device(Marshaler& m, u32 factory);
    /// CreateDevice / CreateDeviceEx body. @p fullscreen_mode is the
    /// CreateDeviceEx D3DDISPLAYMODEEX* (0 for CreateDevice); @p out_arg the
    /// marshaler index of the device out pointer.
    void create_device_common(Marshaler& m, u32 factory, bool ex_call,
                              GuestAddr fullscreen_mode, usize out_arg);

    // -------------------------------------------------------------------------
    // Direct3D 9Ex (d3d9_ex.cpp)
    // -------------------------------------------------------------------------

    /// Per swap chain present bookkeeping: IDirect3DSwapChain9Ex
    /// GetLastPresentCount / GetPresentStats.
    struct PresentStatsState {
        /// Present ID of the last successful Present (Learn
        /// GetLastPresentCount), counting every successful present call.
        u32 present_count{0};
        /// Present ID and vblank count of the last present that reached
        /// the screen (D3DPRESENTSTATS PresentCount / PresentRefreshCount).
        u32 shown_present_id{0};
        u32 shown_refresh_count{0};
        /// GetPresentStats has been called since the sequence began; the
        /// first call of a sequence is D3DERR_PRESENT_STATISTICS_DISJOINT.
        bool stats_sequence_started{false};
    };
    /// What one Present* call presents.
    struct PresentTarget {
        ::vitreo::graphics::BackendSwapChain* backend{nullptr};
        const std::array<u8, 56>* present_parameters{nullptr};
        PresentStatsState* stats{nullptr};
        /// The native-view window @p backend was built on (0: unknown).
        u32 presentation_host{0};
    };
    /// The native view to build a swap chain for @p window on: the view of
    /// its presentation host (the window itself, or the nearest ancestor
    /// with a native view). @p host_out receives that host.
    [[nodiscard]] void* presentation_view_for(u32 window, u32& host_out);
    /// A windowed present's source and destination: the source rectangle
    /// clipped to the back buffer, the destination clipped to the target
    /// client area, the source shrunk with it. False for an empty result.
    struct PresentRects {
        ::vitreo::graphics::BackendSwapChain::PresentRegion region;
        ::vitreo::graphics::BackendSwapChain::PresentPlacement placement;
    };
    [[nodiscard]] bool resolve_present_rects(Marshaler& m, GuestAddr source_rect,
                                             GuestAddr dest_rect,
                                             u32 buffer_width, u32 buffer_height,
                                             const PresentationHost& host,
                                             PresentRects& out, bool& valid);
    /// The shared body of IDirect3DDevice9::Present, IDirect3DDevice9Ex::
    /// PresentEx and IDirect3DSwapChain9::Present. Returns the HRESULT.
    [[nodiscard]] u32 present_chain(Marshaler& m, u32 device,
                                    DeviceState& state,
                                    const PresentTarget& target,
                                    GuestAddr source_rect, GuestAddr dest_rect,
                                    u32 dest_window, GuestAddr dirty_region,
                                    u32 flags, const char* api);
    void dispatch_direct3d9_ex(Marshaler& m, usize slot, u32 self);
    void dispatch_device_ex(Marshaler& m, usize slot, u32 self,
                            DeviceState& state);
    void dispatch_swap_chain_ex(Marshaler& m, usize slot, u32 self,
                                DeviceState& state, const PresentTarget& target);
    /// Write one D3DDISPLAYMODEEX (checking its Size) and, when non-null,
    /// a D3DDISPLAYROTATION. Returns the HRESULT.
    [[nodiscard]] u32 write_display_mode_ex(Marshaler& m, GuestAddr mode_out,
                                            GuestAddr rotation_out,
                                            bool mode_required);
    /// IDirect3DDevice9Ex::ResetEx / IDirect3DDevice9::Reset body.
    void device_reset_common(Marshaler& m, u32 self, DeviceState& state,
                             GuestAddr parameters_in, bool ex_call,
                             GuestAddr fullscreen_mode);
    /// The present parameters an Ex device accepts beyond the plain-D3D9
    /// rules (swap effects, back-buffer counts, FLIPEX flags) and, for the
    /// Ex entry points (@p ex_entry: CreateDeviceEx / ResetEx), the
    /// pFullscreenDisplayMode rules. D3D_OK or the HRESULT to fail with.
    [[nodiscard]] u32 validate_present_parameters(
        const std::array<u8, 56>& parameters, bool ex_entry,
        GuestAddr fullscreen_mode, Marshaler& m);
    /// Read pSharedHandle of a Create* call (@p pool is the call's pool) and,
    /// for an opening, open and check the storage against @p desc.
    [[nodiscard]] u32 read_share_request(Marshaler& m, u32 device,
                                         GuestAddr handle_address, u32 pool,
                                         const D3d9SharedDesc& desc,
                                         D3d9ShareRequest& request);
    /// Give a render-target surface its shared storage: the opened one, or
    /// a new shareable texture whose handle is written to pSharedHandle.
    [[nodiscard]] u32 attach_shared_surface(Marshaler& m,
                                            SurfaceState& surface,
                                            D3d9ShareRequest& request,
                                            const D3d9SharedDesc& desc);
    /// Publish a new shareable texture's handle through pSharedHandle.
    [[nodiscard]] u32 publish_shared_handle(
        Marshaler& m, const D3d9ShareRequest& request,
        ::vitreo::graphics::BackendTexture2D& texture);
    /// A shared resource of a kind Vitreo cannot share: the one-time
    /// UNIMPLEMENTED line and D3DERR_NOTAVAILABLE.
    [[nodiscard]] u32 refuse_shared_kind(const char* api);
    /// The device object @p device is a Direct3D 9Ex device.
    [[nodiscard]] bool is_ex_device(u32 device);
    /// IDirect3DDevice9(Ex)::CreateRenderTarget(Ex) /
    /// CreateDepthStencilSurface(Ex) / CreateOffscreenPlainSurface(Ex): the
    /// Ex forms add a trailing DWORD Usage (@p ex_usage, 0 for the plain
    /// forms) after pSharedHandle (d3d9_device_create.cpp).
    void create_render_target(Marshaler& m, u32 device, bool ex_call);
    void create_depth_stencil_surface(Marshaler& m, u32 device, bool ex_call);
    void create_offscreen_plain_surface(Marshaler& m, u32 device,
                                        bool ex_call);
    /// Store a validated pFullscreenDisplayMode on @p state.
    [[nodiscard]] u32 state_fullscreen_mode_from_guest(Marshaler& m,
                                                       GuestAddr mode,
                                                       DeviceState& state);
    /// Index of the display refresh interval the clock is in.
    [[nodiscard]] u64 vblank_index_now() const;
    [[nodiscard]] double display_refresh_hz() const;
    /// The device's window as presentation sees it.
    [[nodiscard]] WindowPresentState present_window_state(
        const DeviceState& state, u32 dest_window) const;

    /// Build the swap chain, back buffer, and depth stencil described by the
    /// present parameters already stored on @p device. Returns false when the
    /// shared backend could not produce a presentable surface.
    [[nodiscard]] bool build_presentation(u32 device);

    /// Reset every state store on @p device to its documented initial value.
    void reset_device_state(u32 device);

    [[nodiscard]] u32 create_surface_object(u32 device, u32 width, u32 height,
                                            u32 format, u32 usage, u32 pool,
                                            int kind, u32 container,
                                            u32 level, u32 face = 0,
                                            u32 multi_sample_type = 0);

    /// IDirect3DDevice9::CreateTexture.
    void create_texture(Marshaler& m, u32 device);
    /// IDirect3DDevice9::CreateVolumeTexture.
    void create_volume_texture(Marshaler& m, u32 device);
    /// IDirect3DDevice9::CreateCubeTexture.
    void create_cube_texture(Marshaler& m, u32 device);
    /// IDirect3DDevice9::CreateVertexBuffer / CreateIndexBuffer.
    void create_buffer(Marshaler& m, u32 device, bool index_buffer);

    /// One mip level of an IDirect3DVolumeTexture9 (IDirect3DVolume9).
    [[nodiscard]] u32 create_volume_object(u32 device, u32 width, u32 height,
                                           u32 depth, u32 format, u32 usage,
                                           u32 pool, u32 container,
                                           u32 level);

    /// IDirect3DDevice9::DrawPrimitive / DrawIndexedPrimitive.
    void draw_primitive(Marshaler& m, u32 self, bool indexed);
    /// draw_primitive's per-call state and phases (d3d9_draw.cpp only).
    struct DrawPrimitiveFrame;
    /// IDirect3DDevice9::DrawPrimitiveUP / DrawIndexedPrimitiveUP.
    void draw_primitive_up(Marshaler& m, u32 self, bool indexed);
    /// IDirect3DDevice9::ProcessVertices -- CPU FF or subset VS into a dest VB.
    void process_vertices(Marshaler& m, u32 self);
    /// Append vertices or indices (of the D3DFORMAT `index_format`) to the
    /// device's transient buffer of that kind. Returns the buffer object,
    /// which the device owns, and the byte offset they start at, or 0.
    [[nodiscard]] u32 append_transient(u32 device, DeviceState& state,
                                       bool index_buffer, u32 index_format,
                                       const void* data, u32 length,
                                       u32& offset);

    /// Submit the scene's render pass, if one is open.
    /// End the open pass and start a new occlusion counter interval shared by
    /// every building occlusion query (d3d9_query.cpp).
    /// IDirect3DSurface9::UnlockRect's work (texture-level upload), shared
    /// with ReleaseDC. Returns the HRESULT.
    [[nodiscard]] u32 unlock_surface_rect(Marshaler& m, u32 self,
                                          SurfaceState& surface);
    /// A lockable back buffer or render target lives on the GPU; its Lock
    /// reads that image into the guest-visible pixels and its Unlock
    /// writes them back (d3d9_transfers.cpp). False when the surface has
    /// no GPU colour image (its guest pixels are then the only copy).
    bool read_render_target_to_guest(Marshaler& m, u32 self,
                                     SurfaceState& surface);
    bool write_render_target_from_guest(Marshaler& m, u32 self,
                                        SurfaceState& surface);
    /// IDirect3DSurface9::GetDC / ReleaseDC (d3d9_resources.cpp).
    [[nodiscard]] u32 surface_get_dc(Marshaler& m, SurfaceState& surface,
                                     GuestAddr hdc_out);
    [[nodiscard]] u32 surface_release_dc(Marshaler& m, u32 self,
                                         SurfaceState& surface, u32 hdc);
    /// One-frame draw capture for oracle replay (d3d9_draw_capture.cpp):
    /// armed by /tmp/vitreo-d3d9-capture, checked once per Present.
    void draw_capture_on_present();
    /// One line of the captured frame's text; nothing while none is captured.
    [[gnu::format(printf, 1, 2)]] static void draw_capture_note(const char* format, ...);
    void draw_capture_dump_target(u32 surface_id);
    void draw_capture_dump_stencil(u32 surface_id);
    /// The draw's number in the capture, from 1; 0 when it is not in one.
    u32 draw_capture_record(Marshaler& m, DeviceState& state, bool indexed,
                             u32 primitive_type, i32 base_vertex, u32 min_index,
                             u32 num_vertices, u32 index_start,
                             u32 primitive_count);
    void restart_occlusion_interval(DeviceState& state);
    void flush_render_pass(DeviceState& state);
    /// Hand the recorded passes to a GPU that is about to run out of work,
    /// instead of keeping the whole frame until Present: the results the
    /// frame asks for (occlusion queries above all) are then ready when the
    /// next frame reads them. A driver may submit at any time.
    void submit_early(DeviceState& state);

    /// Worker entry: pipeline / constant pack / BackendDrawCall. Must not
    /// find() COM objects, read live DeviceState, or wait on the Metal CS.
    /// Null once the draw is recorded, otherwise why there is none.
    [[nodiscard]] const char* execute_recorded_draw(D3d9DrawSnapshot& snap);
    /// Worker entry: EndPass (record only) then GPU clear. No wait_encoded.
    void execute_recorded_clear(D3d9ClearSnapshot& snap);
    /// Worker entry: EndPass (record only) then GPU ColorFill.
    void execute_recorded_color_fill(D3d9ColorFillSnapshot& snap);
    /// Open the scene pass on T1 (may wait_encoded). Worker must not do this.
    [[nodiscard]] bool ensure_draw_render_pass(DeviceState& state,
                                              D3d9DrawSnapshot& snap);

    /// Resolve the shared-core colour target for a bound render-target
    /// surface. Returns null for the implicit back buffer (caller should use
    /// the swap-chain pass) or when the surface has no backend texture yet.
    [[nodiscard]] ::vitreo::graphics::BackendTexture2D*
    resolve_render_target_color(u32 surface, u32 back_buffer_surface);

    /// The texture (and mip level and cube face of it) behind the bound depth
    /// stencil surface. Every surface has exactly one, whatever it is used
    /// with; the automatic one's is the swap chain's.
    struct DepthAttachment {
        ::vitreo::graphics::BackendTexture2D* texture{nullptr};
        unsigned level{0};
        unsigned slice{0};
        u32 width{0};
        u32 height{0};
        bool has_stencil{false};
    };
    [[nodiscard]] DepthAttachment depth_attachment(const DeviceState& state);

    /// Enumerate an FVF's elements in memory order. On failure, @p rejection
    /// names the part Vitreo cannot express.
    [[nodiscard]] static bool enumerate_fvf_elements(
        u32 fvf, std::vector<FvfElement>& elements, u32& stride,
        const char*& rejection);

    /// Vertex layout for the fixed-function pipeline, whose generated shader
    /// numbers attributes in FVF order.
    [[nodiscard]] static bool build_vertex_layout(
        u32 fvf, std::vector<::vitreo::graphics::BackendVertexAttribute>& attributes,
        u32& stride, const char*& rejection);

    /// Translate the device's D3D9 state into the shared fixed-function state
    /// the MSL generator consumes.
    [[nodiscard]] bool build_ff_state(const D3d9DrawSnapshot& snap,
                                      ::vitreo::graphics::FFPipelineState& ff) const;

    /// Lay out the uniform buffers exactly as the generated MSL declares them.
    void pack_vertex_uniforms(const D3d9DrawSnapshot& snap,
                              const ::vitreo::graphics::FFPipelineState& ff,
                              std::vector<u8>& out) const;
    void pack_fragment_uniforms(const D3d9DrawSnapshot& snap,
                                const ::vitreo::graphics::FFPipelineState& ff,
                                std::vector<u8>& out) const;

    /// Shared implementation of the four float shader-constant accessors.
    /// Constants are guest-visible state: a setter without a matching getter
    /// would report values the guest never wrote.
    void get_shader_constant_f(Marshaler& m,
                               const std::array<float, 1024>& store);
    void get_shader_constant_i(Marshaler& m, const std::array<i32, 64>& store);
    void get_shader_constant_b(Marshaler& m, const std::array<u32, 16>& store);

    /// Surface transfer APIs (UpdateSurface / UpdateTexture / StretchRect /
    /// ColorFill / GetRenderTargetData / GetFrontBufferData). Prefer host GPU
    /// blit when both sides have backend textures; otherwise copy through
    /// guest lockable memory.
    void update_surface(Marshaler& m, u32 device);
    void update_texture(Marshaler& m, u32 device);
    /// UpdateTexture for a pair of volume textures (d3d9_volume.cpp).
    void update_volume_texture(Marshaler& m, u32 device, u32 src_obj, u32 dst_obj);
    void get_render_target_data(Marshaler& m, u32 device);
    void get_front_buffer_data(Marshaler& m, u32 device, u32 swap_chain_index,
                               u32 dest_surface);
    /// Shared Device / SwapChain GetFrontBufferData body. `chain` and
    /// `back_buffer_surface` identify the presentable source for this call.
    void get_front_buffer_data(Marshaler& m, DeviceState& state,
                               ::vitreo::graphics::BackendSwapChain* chain,
                               u32 back_buffer_surface, u32 dest_surface);

    /// Shared IDirect3DDevice9 / IDirect3DSwapChain9::GetRasterStatus.
    void get_raster_status(Marshaler& m, u32 swap_chain_index, GuestAddr out);
    void log_transfer(Marshaler& m, const char* name, u32 src_arg, u32 dst_arg);
    void stretch_rect(Marshaler& m, u32 device);
    void color_fill(Marshaler& m, u32 device);

    /// Backend colour texture for a surface (own RT/DS backend, or the parent
    /// 2D/cube texture's shared texture). Null when only guest pixels exist.
    [[nodiscard]] ::vitreo::graphics::BackendTexture2D*
    resolve_surface_color_backend(SurfaceState& surface);

    /// DeviceState for a device COM object, or null.
    [[nodiscard]] DeviceState* device_state_for(u32 device);

    /// Owning TextureState for a texture-level surface, or null.
    [[nodiscard]] TextureState* texture_state_for_surface(
        const SurfaceState& surface);
    void dispatch_swap_chain(Marshaler& m, usize slot, u32 self);
    void dispatch_surface(Marshaler& m, usize slot, u32 self);
    void dispatch_texture(Marshaler& m, usize slot, u32 self);
    void dispatch_cube_texture(Marshaler& m, usize slot, u32 self);
    void dispatch_volume_texture(Marshaler& m, usize slot, u32 self);
    void dispatch_volume(Marshaler& m, usize slot, u32 self);
    void dispatch_vertex_buffer(Marshaler& m, usize slot, u32 self);
    void dispatch_index_buffer(Marshaler& m, usize slot, u32 self);
    void dispatch_shader(Marshaler& m, usize slot, u32 self, bool pixel);
    void dispatch_state_block(Marshaler& m, usize slot, u32 self);
    void dispatch_vertex_declaration(Marshaler& m, usize slot, u32 self);
    void dispatch_query(Marshaler& m, usize slot, u32 self);

    /// Parse a guest D3DVERTEXELEMENT9 array into @p out (END excluded).
    [[nodiscard]] bool parse_vertex_declaration(
        GuestAddr elements_addr, VertexDeclarationState& out,
        const char*& rejection) const;

    /// IDirect3DDevice9::CreateVertexShader / CreatePixelShader.
    void create_shader(Marshaler& m, u32 device, bool pixel);

    /// Vertex and index buffers share every method but their descriptor.
    void dispatch_buffer(Marshaler& m, usize slot, u32 self,
                         bool index_buffer);

    /// IDirect3DResource9 slots 0..10, shared by every resource interface.
    /// Returns false when the slot is not part of the shared base.
    [[nodiscard]] bool dispatch_resource_base(Marshaler& m, usize slot,
                                              u32 self, u32 resource_type);

    /// SetPrivateData / GetPrivateData / FreePrivateData (slots 4..6).
    void dispatch_private_data(Marshaler& m, usize slot, ComObject& entry);

    /// Release a D3DSPD_IUNKNOWN private-data entry (no-op for raw blobs).
    void release_private_data_iunknown(const ComObject::PrivateDataEntry& data);

    /// Drop all private data on @p entry, Release-ing IUNKNOWN payloads.
    /// Skips Release of @p self to avoid re-entrancy during destroy.
    void clear_private_data(ComObject& entry, u32 self);

    /// AddRef a D3DSPD_IUNKNOWN payload: Vitreo ComObject fast path, else
    /// optional guest callback. Returns 0 when the pointer cannot be retained.
    [[nodiscard]] u32 retain_private_iunknown(u32 punk);

    /// Release a D3DSPD_IUNKNOWN payload: Vitreo ComObject fast path, else
    /// optional guest callback.
    void release_private_iunknown(u32 punk);

    /// IUnknown slots 0..2 for any interface. Returns false for other slots.
    [[nodiscard]] bool dispatch_unknown(Marshaler& m, usize slot, u32 self,
                                        D3D9InterfaceId iface);

    // -------------------------------------------------------------------------
    // Helpers
    // -------------------------------------------------------------------------

    [[nodiscard]] bool read_guid(GuestAddr address,
                                 std::array<u8, 16>& guid) const;
    [[nodiscard]] bool valid_adapter(u32 adapter, u32 device_type) const;
    [[nodiscard]] bool current_display_mode(std::array<u32, 4>& mode) const;
    /// Desktop size the adapter mode list is built from; unaffected by an
    /// exclusive mode in force.
    [[nodiscard]] bool desktop_display_size(u32& width, u32& height) const;

    /// Resolve BackBufferWidth/Height/Format per D3DPRESENT_PARAMETERS:
    /// windowed zeros take the device/focus window client area; unknown
    /// format (and any still-zero size) falls back to the display mode.
    void resolve_present_back_buffer(bool windowed, u32 window, u32& width,
                                     u32& height, u32& format) const;

    /// Apply or clear exclusive fullscreen for the presentation HWND after
    /// CreateDevice / Reset. Mirrors DirectDraw's cooperative-level path.
    void apply_exclusive_fullscreen(const DeviceState& state);
    void clear_exclusive_fullscreen();

    /// Opaque white 1×1 texture for NULL SetTexture slots (Windows samples
    /// white when a stage/sampler has no texture bound).
    [[nodiscard]] ::vitreo::graphics::BackendTexture2D* default_white_texture();

    /// Learn: palettized textures sample through the current device palette.
    /// Expand guest P8/A8P8 indices into the BGRA8 backend when @p force or
    /// the texture's upload serial lags `state.texture_palette_serial`.
    void sync_palettized_texture(TextureState& texture, DeviceState& state,
                                 bool force);

    /// Regenerate AUTOGENMIPMAP sublevels using `auto_gen_filter`.
    /// LINEAR uses the backend blit; POINT uses CPU nearest-neighbor.
    /// @p device / @p container identify the texture COM object so missing
    /// mip level surfaces/volumes can be materialized.
    void generate_autogen_mips(Marshaler& m, TextureState& texture, u32 device,
                               u32 container);

    /// Re-expand every bound palettized texture after palette state changes.
    void sync_bound_palettized_textures(DeviceState& state);

    /// Map @p bytes of guest-writable memory for a lockable resource.
    [[nodiscard]] GuestAddr map_lock_region(usize bytes);
    void unmap_lock_region(GuestAddr base, usize bytes);

    GuestMemory* m_memory = nullptr;
    bool m_is_64bit = false;
    WindowPresentStateResolver m_window_present_state_resolver;
    PresentationHostResolver m_presentation_host_resolver;
    RefreshRateResolver m_refresh_rate_resolver;
    GdiManager* m_gdi{nullptr};
    ::vitreo::graphics::GraphicsBackendDevice* m_backend = nullptr;
    DisplaySizeResolver m_display_size_resolver;
    ClientSizeResolver m_client_size_resolver;
    PresentationViewResolver m_presentation_view_resolver;
    GuestIUnknownAddRefFn m_guest_iunknown_addref;
    GuestIUnknownReleaseFn m_guest_iunknown_release;
    FullscreenFn m_fullscreen_cb;
    DisplayModeFn m_display_mode_cb;
    DeviceWindowFn m_device_window_cb;
    CursorVisibleFn m_cursor_visible_cb;
    CursorPositionFn m_cursor_position_cb;
    CursorImageFn m_cursor_image_cb;
    ObjectDestroyedFn m_object_destroyed_cb;
    bool m_low_color_modes_emulated{false};
    u32 m_fullscreen_hwnd{0};
    u32 m_exclusive_mode_width{0};
    u32 m_exclusive_mode_height{0};
    std::unique_ptr<::vitreo::graphics::BackendTexture2D> m_default_white_texture;

    std::array<InterfaceThunks, D3D9_INTERFACE_COUNT> m_thunks{};
    std::array<GuestAddr, D3D9_INTERFACE_COUNT> m_vtables{};

    GuestAddr m_region_base = 0;
    u32 m_next_obj_addr = 0;
    bool m_storage_ready = false;
    /// Addresses returned by Release/destroy; reused before bumping
    /// `m_next_obj_addr` so create/destroy churn cannot exhaust storage.
    std::vector<u32> m_free_obj_addrs;

    std::unordered_map<u32, ComObject> m_objects;
    /// Where the objects of the last lookups are: most calls name the device
    /// or one of a few dozen others. An object stays where it is in m_objects
    /// until it is erased, and then its entry here goes, too.
    struct Lookup {
        u32 id{0};  ///< 0: none
        ComObject* object{nullptr};
    };
    static constexpr usize kLookups = 512;
    std::array<Lookup, kLookups> m_lookups{};
    [[nodiscard]] Lookup& lookup_of(u32 object) noexcept {
        return m_lookups[(object >> 3 ^ object >> 12) % kLookups];
    }
    RecursiveLock m_mutex;

public:
    /// Temporarily drops the manager lock around a call that BLOCKS.
    ///
    /// `impl_method` holds `m_mutex` for the whole of every D3D9 call, and for
    /// Present that call ends in MetalSubmitQueue::submit(), which waits for
    /// vblank / GPU backpressure. Holding the process's only D3D9 lock while
    /// asleep on the GPU stalls every other guest thread that touches D3D9 --
    /// measured at ~84% of wall on the render thread, with the guest pinned to
    /// Reduced host CPU usage in the measured workload.
    ///
    /// Only the blocking call belongs inside this guard, and nothing inside it
    /// may touch manager state: capture what you need first.
    ///
    /// Safe under re-entry. A nested impl_method (a guest callback that calls
    /// back into D3D9) leaves an outer frame still holding the recursive
    /// mutex, so releasing one level simply does not free it -- correct, just
    /// without the benefit.
    class UnlockDuringBlockingCall {
    public:
        UnlockDuringBlockingCall();
        ~UnlockDuringBlockingCall();
        UnlockDuringBlockingCall(const UnlockDuringBlockingCall&) = delete;
        UnlockDuringBlockingCall& operator=(const UnlockDuringBlockingCall&) = delete;
    private:
        std::unique_lock<RecursiveLock>* m_lock = nullptr;
    };

private:
    /// The unique_lock `impl_method` is holding on this thread, if any.
    static thread_local std::unique_lock<RecursiveLock>* t_active_lock;

};

/// Create d3d9.dll export thunks.
DllExports create_d3d9_thunks(D3D9Manager& mgr);

} // namespace vitreo::winapi::d3d9
