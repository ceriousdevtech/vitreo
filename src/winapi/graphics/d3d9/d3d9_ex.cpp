// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_ex.cpp
/// @brief Direct3D 9Ex: Direct3DCreate9Ex, the IDirect3DDevice9Ex slots
///        (119..133) and the IDirect3DSwapChain9Ex slots (10..12).
///
/// The Ex interfaces derive from IDirect3D9 / IDirect3DDevice9 /
/// IDirect3DSwapChain9 and only append methods (SDK shared\d3d9.h), so an
/// Ex object is the base object with ComObject::ex set; QueryInterface hands
/// out the Ex IIDs only then. Constants and structure layouts come from
/// d3d9ex_sdk.hpp, generated from the SDK headers. Undocumented results were
/// measured on an RTX 4080 by tools/oracle_probe/d3d9ex_probe.c. The
/// IDirect3D9Ex factory slots live with the other factory methods in
/// d3d9.cpp; PresentEx shares present_chain with Present
/// (d3d9_device_present.cpp).

#include "winapi/graphics/d3d9/d3d9_state.hpp"
#include "winapi/graphics/d3d9/d3d9ex_sdk.hpp"
#include "winapi/graphics/d3d9/d3d9_frame_dump.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include <vitreo/virtual_tsc.hpp>

#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

namespace vitreo::winapi::inline d3d9 {
namespace {

/// Every D3DPRESENT flag d3d9.h defines.
constexpr u32 kKnownPresentFlags =
    sdk::D3DPRESENT_DONOTWAIT | sdk::D3DPRESENT_LINEAR_CONTENT |
    sdk::D3DPRESENT_DONOTFLIP | sdk::D3DPRESENT_FLIPRESTART |
    sdk::D3DPRESENT_VIDEO_RESTRICT_TO_MONITOR |
    sdk::D3DPRESENT_UPDATEOVERLAYONLY | sdk::D3DPRESENT_HIDEOVERLAY |
    sdk::D3DPRESENT_UPDATECOLORKEY | sdk::D3DPRESENT_FORCEIMMEDIATE;
constexpr u32 kOverlayPresentFlags = sdk::D3DPRESENT_UPDATEOVERLAYONLY |
                                     sdk::D3DPRESENT_HIDEOVERLAY |
                                     sdk::D3DPRESENT_UPDATECOLORKEY;

/// Learn IDirect3DDevice9Ex::SetMaximumFrameLatency: "typically 3, but can
/// range from 1 to 20. A value of 0 will reset latency to the default."
constexpr u32 kMaxFrameLatencyEx = 20;
constexpr u32 kDefaultFrameLatencyEx = 3;
/// Learn Get/SetGPUThreadPriority: -7..7.
constexpr i32 kMinGpuThreadPriority = -7;
constexpr i32 kMaxGpuThreadPriority = 7;
/// Learn CheckResourceResidency: "up to a maximum of 65535".
constexpr u32 kMaxResidencyResources = 65535;

} // namespace

u32 d3d9ex_present_flags_rule(u32 flags, u32 swap_effect,
                              bool windowed) noexcept {
    if ((flags & ~kKnownPresentFlags) != 0) return D3DERR_INVALIDCALL;
    // Learn D3DPRESENT_FORCEIMMEDIATE: only with D3DSWAPEFFECT_FLIPEX; "An
    // invalid parameter error will be returned if this flag is improperly
    // specified."
    if ((flags & sdk::D3DPRESENT_FORCEIMMEDIATE) != 0 &&
        swap_effect != sdk::D3DSWAPEFFECT_FLIPEX) {
        return D3DERR_INVALIDCALL;
    }
    // Learn PresentEx: DONOTFLIP is available "only in full-screen mode or
    // when using D3DSWAPEFFECT_FLIPEX in windowed mode".
    if ((flags & sdk::D3DPRESENT_DONOTFLIP) != 0 && windowed &&
        swap_effect != sdk::D3DSWAPEFFECT_FLIPEX) {
        return D3DERR_INVALIDCALL;
    }
    // The overlay flags act on a D3DSWAPEFFECT_OVERLAY swap chain, which a
    // Vitreo device never has (validate_present_parameters).
    if ((flags & kOverlayPresentFlags) != 0 &&
        swap_effect != sdk::D3DSWAPEFFECT_OVERLAY) {
        return D3DERR_INVALIDCALL;
    }
    return D3D_OK;
}

u32 D3D9Manager::direct3d_create9_ex(Marshaler& m, u32 sdk_version,
                                     GuestAddr object_out) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    VITREO_TRACE("[d3d9] Direct3DCreate9Ex(SDKVersion=0x%x)\n", sdk_version);
    if (object_out != 0) (void)m.write_ptr(object_out, 0);
    // Learn Direct3DCreate9Ex: D3DERR_NOTAVAILABLE "if Direct3DEx features
    // are not supported (no WDDM driver is installed) or if the SDKVersion
    // does not match the version of the DLL". Measured: the SDK versions
    // Direct3DCreate9 accepts (31, 32, either with D3D_DEBUG_INFO).
    if (!d3d9_sdk_version_supported(sdk_version)) return D3DERR_NOTAVAILABLE;
    if (object_out == 0) return D3DERR_INVALIDCALL;
    if (m_backend == nullptr || !m_backend->available()) {
        return D3DERR_NOTAVAILABLE;
    }
    d3d9_frame_dump_init();
    const u32 object = alloc_com_object(D3D9InterfaceId::Direct3D9, 0);
    if (object == 0) return E_OUTOFMEMORY_D3D;
    find(object, D3D9InterfaceId::Direct3D9)->ex = true;
    if (m.write_ptr(object_out, object).is_err()) {
        destroy_object(object);
        return D3DERR_INVALIDCALL;
    }
    VITREO_TRACE("[d3d9] -> IDirect3D9Ex*=0x%08x\n", object);
    return D3D_OK;
}

double D3D9Manager::display_refresh_hz() const {
    const double hz = m_refresh_rate_resolver ? m_refresh_rate_resolver() : 0.0;
    return std::isfinite(hz) && hz >= 1.0 ? hz : 60.0;
}

u64 D3D9Manager::vblank_index_now() const {
    // The display's vertical blanks as a clock on the guest's monotonic time
    // base (the one QueryPerformanceCounter reads).
    const long double ns = static_cast<long double>(virtual_monotonic_ns());
    return static_cast<u64>(ns * display_refresh_hz() / 1e9L);
}

D3D9Manager::WindowPresentState D3D9Manager::present_window_state(
    const DeviceState& state, u32 dest_window) const {
    u32 window = dest_window;
    if (window == 0) window = state.present_field(PP_DEVICE_WINDOW);
    if (window == 0) window = state.focus_window;
    if (window == 0 || !m_window_present_state_resolver) {
        return WindowPresentState::Visible;
    }
    return m_window_present_state_resolver(window);
}

u32 D3D9Manager::validate_present_parameters(
    const std::array<u8, D3DPRESENT_PARAMETERS_SIZE>& parameters,
    bool ex_entry, GuestAddr fullscreen_mode, Marshaler& m) {
    const auto field = [&](usize offset) {
        u32 value = 0;
        std::memcpy(&value, parameters.data() + offset, sizeof(value));
        return value;
    };
    const u32 swap_effect = field(PP_SWAP_EFFECT);
    const u32 buffers = field(PP_BACK_BUFFER_COUNT);
    const u32 flags = field(PP_FLAGS);
    const bool windowed = field(PP_WINDOWED) != 0;
    if (swap_effect < sdk::D3DSWAPEFFECT_DISCARD ||
        swap_effect > sdk::D3DSWAPEFFECT_FLIPEX) {
        return D3DERR_INVALIDCALL;
    }
    // d3d9.h: D3DPRESENT_BACK_BUFFERS_MAX_EX (30) "when apps use
    // CreateDeviceEx"; Learn D3DSWAPEFFECT: COPY "may be specified only for
    // a swap chain comprising a single back buffer".
    if (buffers > sdk::D3DPRESENT_BACK_BUFFERS_MAX_EX ||
        (swap_effect == sdk::D3DSWAPEFFECT_COPY && buffers > 1)) {
        return D3DERR_INVALIDCALL;
    }
    if (swap_effect == sdk::D3DSWAPEFFECT_FLIPEX) {
        // Learn "Direct3D 9Ex improvements" / D3DPRESENTFLAG: LOCKABLE_
        // BACKBUFFER "cannot be set" and DEVICECLIP is "not valid" with
        // FLIPEX; D3DSWAPEFFECT: DISCARD is the only swap effect allowed
        // with multisampling.
        if ((flags & (sdk::D3DPRESENTFLAG_LOCKABLE_BACKBUFFER |
                      sdk::D3DPRESENTFLAG_DEVICECLIP)) != 0 ||
            field(PP_MULTI_SAMPLE_TYPE) != D3DMULTISAMPLE_NONE) {
            return D3DERR_INVALIDCALL;
        }
    }
    if (swap_effect == sdk::D3DSWAPEFFECT_OVERLAY) {
        // A hardware overlay plane is not something the host compositor
        // gives a window.
        d3d9_log_unimplemented_once("d3d9!CreateDeviceEx",
                                    "D3DSWAPEFFECT_OVERLAY (hardware overlay)");
        return sdk::D3DERR_UNSUPPORTEDOVERLAY;
    }
    if (!ex_entry) return D3D_OK;
    // Learn CreateDeviceEx / ResetEx: pFullscreenDisplayMode "must be NULL
    // for windowed mode" and "must be provided for fullscreen applications".
    if (windowed != (fullscreen_mode == 0)) return D3DERR_INVALIDCALL;
    if (fullscreen_mode == 0) return D3D_OK;
    const auto size = m.read_u32(fullscreen_mode + sdk::D3DDISPLAYMODEEX_Size_X86);
    const auto width = m.read_u32(fullscreen_mode + sdk::D3DDISPLAYMODEEX_Width_X86);
    const auto height = m.read_u32(fullscreen_mode + sdk::D3DDISPLAYMODEEX_Height_X86);
    const auto format = m.read_u32(fullscreen_mode + sdk::D3DDISPLAYMODEEX_Format_X86);
    if (size.is_err() || width.is_err() || height.is_err() || format.is_err() ||
        size.value() != sdk::D3DDISPLAYMODEEX_SIZE_X86 ||
        !is_enumerated_fullscreen_size(width.value(), height.value()) ||
        d3d9_adapter_mode_format(format.value(), m_low_color_modes_emulated) ==
            D3DFMT_UNKNOWN) {
        return D3DERR_INVALIDCALL;
    }
    return D3D_OK;
}

u32 D3D9Manager::state_fullscreen_mode_from_guest(Marshaler& m, GuestAddr mode,
                                                  DeviceState& state) {
    const auto width = m.read_u32(mode + sdk::D3DDISPLAYMODEEX_Width_X86);
    const auto height = m.read_u32(mode + sdk::D3DDISPLAYMODEEX_Height_X86);
    const auto refresh = m.read_u32(mode + sdk::D3DDISPLAYMODEEX_RefreshRate_X86);
    if (width.is_err() || height.is_err() || refresh.is_err()) {
        return D3DERR_INVALIDCALL;
    }
    state.fullscreen_mode_width = width.value();
    state.fullscreen_mode_height = height.value();
    state.fullscreen_mode_refresh = refresh.value();
    return D3D_OK;
}

void D3D9Manager::dispatch_device_ex(Marshaler& m, usize slot, u32 self,
                                     DeviceState& state) {
    if (!state.ex) {
        // These slots exist only behind IDirect3DDevice9Ex.
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    switch (slot) {
    case 119: { // SetConvolutionMonoKernel(width, height, rows, columns)
        // Learn: width and height are 1..D3DCONVOLUTIONMONO_MAXWIDTH/HEIGHT;
        // NULL weights set the default box filter (all 1.0). The kernel
        // filters D3DFMT_A1 textures sampled with D3DTEXF_CONVOLUTIONMONO.
        const u32 width = static_cast<u32>(m.arg(1));
        const u32 height = static_cast<u32>(m.arg(2));
        const GuestAddr rows = m.arg_ptr(3);
        const GuestAddr columns = m.arg_ptr(4);
        if (width < 1 || width > sdk::D3DCONVOLUTIONMONO_MAXWIDTH ||
            height < 1 || height > sdk::D3DCONVOLUTIONMONO_MAXHEIGHT ||
            ((rows == 0) != (columns == 0))) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        std::vector<float> row_weights;
        std::vector<float> column_weights;
        if (rows != 0) {
            row_weights.resize(width);
            column_weights.resize(height);
            if (m.memory().read_bytes(rows, reinterpret_cast<Byte*>(row_weights.data()),
                                      width * sizeof(float)).is_err() ||
                m.memory().read_bytes(columns,
                                      reinterpret_cast<Byte*>(column_weights.data()),
                                      height * sizeof(float)).is_err()) {
                m.set_return(D3DERR_INVALIDCALL);
                return;
            }
        }
        state.convolution_width = width;
        state.convolution_height = height;
        state.convolution_rows = std::move(row_weights);
        state.convolution_columns = std::move(column_weights);
        m.set_return(D3D_OK);
        return;
    }
    case 120: { // ComposeRects(pSrc, pDst, pSrcRectDescs, NumRects,
                //   pDstRectDescs, Operation, Xoffset, Yoffset)
        // Learn: both surfaces are D3DFMT_A1 (pSrc with D3DUSAGE_TEXTAPI),
        // the descriptors are D3DPOOL_DEFAULT vertex buffers, NumRects is
        // 0..D3DCOMPOSERECTS_MAXNUMRECTS, src != dst. Vitreo exposes no
        // D3DFMT_A1 surface (CheckDeviceFormat answers NOTAVAILABLE), so no
        // valid source can exist; every call fails at the surface check.
        const u32 src = static_cast<u32>(m.arg(1));
        const u32 dst = static_cast<u32>(m.arg(2));
        const u32 src_descs = static_cast<u32>(m.arg(3));
        const u32 count = static_cast<u32>(m.arg(4));
        const u32 dst_descs = static_cast<u32>(m.arg(5));
        const u32 op = static_cast<u32>(m.arg(6));
        ComObject* src_entry = find(src, D3D9InterfaceId::Surface);
        ComObject* dst_entry = find(dst, D3D9InterfaceId::Surface);
        if (src_entry != nullptr && dst_entry != nullptr && src != dst &&
            find(src_descs, D3D9InterfaceId::VertexBuffer) != nullptr &&
            find(dst_descs, D3D9InterfaceId::VertexBuffer) != nullptr &&
            count <= sdk::D3DCOMPOSERECTS_MAXNUMRECTS &&
            op >= sdk::D3DCOMPOSERECTS_COPY && op <= sdk::D3DCOMPOSERECTS_NEG) {
            d3d9_log_unimplemented_once(
                "d3d9!IDirect3DDevice9Ex::ComposeRects",
                "D3DFMT_A1 one-bit surfaces are not exposed");
        }
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    case 121: { // PresentEx(pSourceRect, pDestRect, hDestWindowOverride,
                //   pDirtyRegion, dwFlags)
        const PresentTarget target{state.swap_chain.get(),
                                   &state.present_parameters,
                                   &state.implicit_present_stats,
                                   state.presentation_host};
        m.set_return(present_chain(m, self, state, target, m.arg_ptr(1),
                                   m.arg_ptr(2), static_cast<u32>(m.arg(3)),
                                   m.arg_ptr(4), static_cast<u32>(m.arg(5)),
                                   "PresentEx"));
        return;
    }
    case 122: { // GetGPUThreadPriority(INT*)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0 ||
            m.write_u32(out, static_cast<u32>(state.gpu_thread_priority))
                .is_err()) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
        return;
    }
    case 123: { // SetGPUThreadPriority(INT)
        const i32 priority = static_cast<i32>(static_cast<u32>(m.arg(1)));
        if (priority < kMinGpuThreadPriority ||
            priority > kMaxGpuThreadPriority) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        // The priority orders this device's GPU work against other
        // processes'; the host GPU queue has no per-process priority, so the
        // value is kept (GetGPUThreadPriority reports it) without changing
        // scheduling.
        if (priority != 0) {
            d3d9_log_unimplemented_once(
                "d3d9!IDirect3DDevice9Ex::SetGPUThreadPriority",
                "non-zero priority has no host GPU-queue equivalent (stored)");
        }
        state.gpu_thread_priority = priority;
        m.set_return(D3D_OK);
        return;
    }
    case 124: { // WaitForVBlank(iSwapChain)
        // Learn: "This method will always return D3D_OK." Wait for the start
        // of the next refresh interval of the clock present statistics use.
        const double hz = display_refresh_hz();
        const auto period = std::chrono::nanoseconds(
            static_cast<i64>(1'000'000'000.0 / hz));
        const u64 next = vblank_index_now() + 1;
        const auto target_ns = std::chrono::nanoseconds(static_cast<i64>(
            static_cast<long double>(next) * 1e9L / static_cast<long double>(hz)));
        const auto now_ns =
            std::chrono::nanoseconds(static_cast<i64>(virtual_monotonic_ns()));
        auto wait = target_ns - now_ns;
        if (wait < std::chrono::nanoseconds(0) || wait > period) wait = period;
        {
            UnlockDuringBlockingCall unlocked;
            std::this_thread::sleep_for(wait);
        }
        m.set_return(D3D_OK);
        return;
    }
    case 125: { // CheckResourceResidency(IDirect3DResource9**, UINT32)
        // Learn: S_OK when every resource is in GPU-accessible memory. The
        // host GPU shares system memory, so every live resource is.
        const GuestAddr array = m.arg_ptr(1);
        const u32 count = static_cast<u32>(m.arg(2));
        if (count > kMaxResidencyResources || (count != 0 && array == 0)) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        const usize pointer_size = m.cpu_is_64bit() ? 8 : 4;
        for (u32 index = 0; index < count; ++index) {
            const auto resource = m.read_ptr(array + index * pointer_size);
            const ComObject* entry =
                resource.is_ok() ? find_any(static_cast<u32>(resource.value()))
                                 : nullptr;
            const bool is_resource =
                entry != nullptr &&
                (entry->iface == D3D9InterfaceId::Surface ||
                 entry->iface == D3D9InterfaceId::Texture ||
                 entry->iface == D3D9InterfaceId::CubeTexture ||
                 entry->iface == D3D9InterfaceId::VolumeTexture ||
                 entry->iface == D3D9InterfaceId::VertexBuffer ||
                 entry->iface == D3D9InterfaceId::IndexBuffer);
            if (!is_resource) {
                m.set_return(D3DERR_INVALIDCALL);
                return;
            }
        }
        m.set_return(D3D_OK);
        return;
    }
    case 126: { // SetMaximumFrameLatency(UINT)
        u32 latency = static_cast<u32>(m.arg(1));
        if (latency > kMaxFrameLatencyEx) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        if (latency == 0) latency = kDefaultFrameLatencyEx;
        state.maximum_frame_latency = latency;
        m.set_return(D3D_OK);
        return;
    }
    case 127: { // GetMaximumFrameLatency(UINT*)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0 || m.write_u32(out, state.maximum_frame_latency).is_err()) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
        return;
    }
    case 128: { // CheckDeviceState(HWND hDestinationWindow)
        // Learn: after a failed ResetEx, DEVICELOST; a hung device,
        // DEVICEHUNG. NULL: S_PRESENT_OCCLUDED "when another device has
        // fullscreen ownership"; a window: occluded when it cannot be seen.
        if (state.lost) {
            m.set_return(D3DERR_DEVICELOST);
            return;
        }
        if (state.hung) {
            m.set_return(sdk::D3DERR_DEVICEHUNG);
            return;
        }
        const u32 window = static_cast<u32>(m.arg(1));
        if (window == 0) {
            u32 own = state.present_field(PP_DEVICE_WINDOW);
            if (own == 0) own = state.focus_window;
            m.set_return(m_fullscreen_hwnd != 0 && m_fullscreen_hwnd != own
                             ? sdk::S_PRESENT_OCCLUDED
                             : D3D_OK);
            return;
        }
        const WindowPresentState window_state =
            m_window_present_state_resolver
                ? m_window_present_state_resolver(window)
                : WindowPresentState::Visible;
        m.set_return(window_state == WindowPresentState::Occluded
                         ? sdk::S_PRESENT_OCCLUDED
                         : window_state == WindowPresentState::Invalid
                               ? D3DERR_INVALIDCALL
                               : D3D_OK);
        return;
    }
    case 129: // CreateRenderTargetEx
        create_render_target(m, self, true);
        return;
    case 130: // CreateOffscreenPlainSurfaceEx
        create_offscreen_plain_surface(m, self, true);
        return;
    case 131: // CreateDepthStencilSurfaceEx
        create_depth_stencil_surface(m, self, true);
        return;
    case 132: // ResetEx(pPresentationParameters, pFullscreenDisplayMode)
        device_reset_common(m, self, state, m.arg_ptr(1), true, m.arg_ptr(2));
        return;
    case 133: // GetDisplayModeEx(iSwapChain, MODEEX*, ROTATION*)
        // Learn: pMode "Can be set to NULL"; one implicit swap chain.
        if (static_cast<u32>(m.arg(1)) != 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(write_display_mode_ex(m, m.arg_ptr(2), m.arg_ptr(3),
                                           false));
        return;
    default:
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
}

void D3D9Manager::dispatch_swap_chain_ex(Marshaler& m, usize slot, u32 self,
                                         DeviceState& state,
                                         const PresentTarget& target) {
    const ComObject* entry = find(self, D3D9InterfaceId::SwapChain);
    if (entry == nullptr || !entry->ex) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    PresentStatsState& stats = *target.stats;
    switch (slot) {
    case 10: { // GetLastPresentCount(UINT*)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0 || m.write_u32(out, stats.present_count).is_err()) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
        return;
    }
    case 11: { // GetPresentStats(D3DPRESENTSTATS*)
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        const bool x64 = m.cpu_is_64bit();
        const usize size = x64 ? sdk::D3DPRESENTSTATS_SIZE_X64
                               : sdk::D3DPRESENTSTATS_SIZE_X86;
        const usize qpc_offset = x64 ? sdk::D3DPRESENTSTATS_SyncQPCTime_X64
                                     : sdk::D3DPRESENTSTATS_SyncQPCTime_X86;
        const usize gpu_offset = x64 ? sdk::D3DPRESENTSTATS_SyncGPUTime_X64
                                     : sdk::D3DPRESENTSTATS_SyncGPUTime_X86;
        std::array<u8, sdk::D3DPRESENTSTATS_SIZE_X64> bytes{};
        const auto put32 = [&](usize offset, u32 value) {
            std::memcpy(bytes.data() + offset, &value, sizeof(value));
        };
        const auto put64 = [&](usize offset, u64 value) {
            std::memcpy(bytes.data() + offset, &value, sizeof(value));
        };
        u32 swap_effect = 0;
        u32 windowed = 0;
        std::memcpy(&swap_effect, target.present_parameters->data() + PP_SWAP_EFFECT, 4);
        std::memcpy(&windowed, target.present_parameters->data() + PP_WINDOWED, 4);
        // Learn GetPresentStatistics: the data needs D3DCREATE_ENABLE_
        // PRESENTSTATS; a windowed Blt-model (non-FLIPEX) chain reports all
        // zeros; a FLIPEX or full-screen chain starts each sequence with
        // D3DERR_PRESENT_STATISTICS_DISJOINT.
        const bool live = (state.behavior_flags &
                           sdk::D3DCREATE_ENABLE_PRESENTSTATS) != 0 &&
                          (swap_effect == sdk::D3DSWAPEFFECT_FLIPEX ||
                           windowed == 0);
        u32 hr = D3D_OK;
        if (live && !stats.stats_sequence_started) {
            stats.stats_sequence_started = true;
            hr = sdk::D3DERR_PRESENT_STATISTICS_DISJOINT;
        } else if (live) {
            const u64 sync_refresh = vblank_index_now();
            const long double sync_ns = static_cast<long double>(sync_refresh) *
                                        1e9L / display_refresh_hz();
            put32(sdk::D3DPRESENTSTATS_PresentCount_X86, stats.shown_present_id);
            put32(sdk::D3DPRESENTSTATS_PresentRefreshCount_X86,
                  stats.shown_refresh_count);
            put32(sdk::D3DPRESENTSTATS_SyncRefreshCount_X86,
                  static_cast<u32>(sync_refresh));
            // QueryPerformanceCounter units (kQpcHz) on the same time base.
            put64(qpc_offset, static_cast<u64>(sync_ns / (kNsPerSecond / kQpcHz)));
            // Learn D3DPRESENTSTATS: SyncGPUTime "is not used".
            put64(gpu_offset, 0);
        }
        if (m.memory().write_bytes(out, bytes.data(), size).is_err()) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(hr);
        return;
    }
    case 12: // GetDisplayModeEx(MODEEX*, ROTATION*)
        m.set_return(write_display_mode_ex(m, m.arg_ptr(1), m.arg_ptr(2),
                                           false));
        return;
    default:
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
}

} // namespace vitreo::winapi::d3d9
