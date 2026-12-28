// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_swapchain.cpp
/// @brief IDXGISwapChain4 on an ID3D12CommandQueue.
///
/// DXGI creates a chain for D3D12 on a command queue, not on the device
/// (Learn, IDXGIFactory2::CreateSwapChainForHwnd: "For Direct3D 12 this is a
/// pointer to a direct command queue"). Only the flip model exists for D3D12
/// (Learn, "DXGI flip model": the bitblt effects are INVALID_CALL). The
/// buffers are ordinary committed ID3D12Resource textures of the queue's
/// device; GetCurrentBackBufferIndex names the one to render next, and
/// Present shows it on the window in the queue's order, after every command
/// list executed on the queue before it. A composition chain has no HWND
/// (Learn, CreateSwapChainForComposition): Present makes the current buffer
/// available to the DirectComposition visual whose content it is. Until
/// Commit binds that visual the frame is retained and the call still
/// succeeds, matching the D3D11 composition chains; the index still advances
/// because each buffer is its own resource.
///
/// Every rule below is a line of tools/oracle_probe/d3d12_a08_swapchain_probe
/// .expected (Windows 11, WARP) unless it cites Learn. Exclusive full-screen
/// (SetFullscreenState, GetFullscreenState, ResizeTarget, Windowed=FALSE
/// creation and the Present / ResizeBuffers rules around a transition) is
/// d3d12_a73_swapchain_fullscreen_probe (.winoracle-gpu.expected), on the
/// state machine the D3D11 chains share (dxgi_exclusive_fullscreen.hpp): the
/// display mode through user32's exclusive owner, the host as a macOS Space.

#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"
#include "winapi/graphics/common/gpu_event_signaler.hpp"
#include "core/sync/wait_attrib.hpp"
#include "winapi/graphics/dxgi/dxgi.hpp"
#include "core/memory/guest_memory.hpp"
#include "graphics/common/present_rate.hpp"
#include "vitreo/virtual_tsc.hpp"
#include "vitreo/ab_cycle.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <pthread.h>

namespace vitreo::winapi::inline d3d12 {
namespace {

// DXGI_SWAP_EFFECT (dxgi.h).
constexpr u32 kSwapEffectFlipSequential = 3;
constexpr u32 kSwapEffectFlipDiscard = 4;
// DXGI_SCALING / DXGI_ALPHA_MODE (dxgi1_2.h).
constexpr u32 kScalingStretch = 0;
constexpr u32 kScalingNone = 1;
constexpr u32 kAlphaUnspecified = 0;
constexpr u32 kAlphaPremultiplied = 1;
constexpr u32 kAlphaIgnore = 3;
// DXGI_USAGE (dxgi.h).
constexpr u32 kUsageShaderInput = 0x10;
constexpr u32 kUsageRenderTargetOutput = 0x20;
constexpr u32 kUsageBackBuffer = 0x40;
// DXGI_SWAP_CHAIN_FLAG (dxgi.h).
constexpr u32 kFlagNonPrerotated = 0x1;
constexpr u32 kFlagAllowModeSwitch = 0x2;
constexpr u32 kFlagFrameLatencyWaitable = 0x40;
constexpr u32 kFlagAllowTearing = 0x800;
// DXGI_PRESENT (dxgi.h).
constexpr u32 kPresentTest = 0x1;
constexpr u32 kPresentDoNotSequence = 0x2;
constexpr u32 kPresentRestart = 0x4;
constexpr u32 kPresentDoNotWait = 0x8;
constexpr u32 kPresentStereoPreferRight = 0x10;
constexpr u32 kPresentStereoTemporaryMono = 0x20;
constexpr u32 kPresentRestrictToOutput = 0x40;
constexpr u32 kPresentUseDuration = 0x100;
constexpr u32 kPresentAllowTearing = 0x200;
constexpr u32 kPresentDefined =
    kPresentTest | kPresentDoNotSequence | kPresentRestart | kPresentDoNotWait |
    kPresentStereoPreferRight | kPresentStereoTemporaryMono |
    kPresentRestrictToOutput | kPresentUseDuration | kPresentAllowTearing;
// DXGI_COLOR_SPACE_TYPE (dxgicommon.h).
constexpr u32 kColorSpaceSrgb = 0;        // RGB_FULL_G22_NONE_P709
constexpr u32 kColorSpaceScRgb = 1;       // RGB_FULL_G10_NONE_P709
constexpr u32 kColorSpaceHdr10 = 12;      // RGB_FULL_G2084_NONE_P2020
constexpr u32 kColorSpaceBt2020G22 = 22;  // RGB_FULL_G22_NONE_P2020
// DXGI_HDR_METADATA_TYPE.
constexpr u32 kHdrMetadataNone = 0;
constexpr u32 kHdrMetadataHdr10 = 1;
constexpr u32 kHdr10MetadataBytes = 28;
// D3D12 heap flags a swap-chain buffer reports (measured: 0x8d =
// ALLOW_ONLY_RT_DS_TEXTURES | ALLOW_DISPLAY | SHARED).
constexpr u32 kBufferHeapFlags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES |
                                 D3D12_HEAP_FLAG_ALLOW_DISPLAY |
                                 D3D12_HEAP_FLAG_SHARED;

/// The flip model's back-buffer formats (Learn, "DXGI flip model").
[[nodiscard]] bool flip_format(u32 format) {
    return format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
           format == DXGI_FORMAT_R10G10B10A2_UNORM ||
           format == DXGI_FORMAT_R8G8B8A8_UNORM ||
           format == DXGI_FORMAT_B8G8R8A8_UNORM;
}

[[nodiscard]] ::vitreo::graphics::BackendColorSpace backend_color_space(u32 space) {
    switch (space) {
    case kColorSpaceScRgb: return ::vitreo::graphics::BackendColorSpace::ExtendedLinearSrgb;
    case kColorSpaceHdr10: return ::vitreo::graphics::BackendColorSpace::Bt2100Pq;
    case kColorSpaceBt2020G22: return ::vitreo::graphics::BackendColorSpace::Bt2020SrgbGamma;
    default: return ::vitreo::graphics::BackendColorSpace::Srgb;
    }
}

/// The colour space, background, rotation and HDR metadata the guest set
/// belong to the chain, not to one presenter: a presenter created (or
/// re-created after a resize) takes them all.
void apply_presentation_state(SwapChain& chain) {
    if (!chain.backend) return;
    if (!chain.backend->set_color_space(backend_color_space(chain.color_space))) {
        unimplemented("IDXGISwapChain3::SetColorSpace1",
                      "the presenter cannot tag this colour space (shown as sRGB)");
    }
    if (chain.background != std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f} &&
        !chain.backend->set_background_color(chain.background)) {
        unimplemented("IDXGISwapChain1::SetBackgroundColor",
                      "the presenter keeps its own background");
    }
    if (!chain.backend->set_rotation(chain.rotation - 1)) {
        unimplemented("IDXGISwapChain1::SetRotation",
                      "the presenter does not rotate the image");
    }
    if (chain.hdr_metadata_type == kHdrMetadataHdr10) {
        (void)chain.backend->set_hdr10_metadata(chain.hdr_metadata);
    }
}

}  // namespace

// =============================================================================
// Creation
// =============================================================================

u32 Frontend::validate_swap_chain(const SwapChain& c, SwapChainApi api) const {
    const bool composition = api == SwapChainApi::Composition;
    if (c.swap_effect != kSwapEffectFlipSequential &&
        c.swap_effect != kSwapEffectFlipDiscard) {
        return DXGI_ERROR_INVALID_CALL;
    }
    if (c.buffer_count < 2 || c.buffer_count > 16 || !flip_format(c.format)) {
        return DXGI_ERROR_INVALID_CALL;
    }
    if ((c.buffer_usage &
         ~(kUsageShaderInput | kUsageRenderTargetOutput | kUsageBackBuffer)) != 0) {
        return DXGI_ERROR_INVALID_CALL;
    }
    if ((c.flags & ~(kFlagNonPrerotated | kFlagAllowModeSwitch |
                     kFlagFrameLatencyWaitable | kFlagAllowTearing)) != 0) {
        return DXGI_ERROR_INVALID_CALL;
    }
    // A window chain stretches or does not scale; a composition chain only
    // stretches. Premultiplied / straight alpha needs composition.
    if (composition ? c.scaling != kScalingStretch
                    : c.scaling != kScalingStretch && c.scaling != kScalingNone) {
        return DXGI_ERROR_INVALID_CALL;
    }
    // Measured (a08 ALPHA_MODE_PREMULTIPLIED on a window: INVALID_CALL);
    // the D3D11 chains' measured rule: straight alpha nowhere, premultiplied
    // on composition chains only.
    if (!(c.alpha_mode == kAlphaUnspecified || c.alpha_mode == kAlphaIgnore ||
          (c.alpha_mode == kAlphaPremultiplied && composition))) {
        return DXGI_ERROR_INVALID_CALL;
    }
    if (c.stereo != 0) {
        // Windows accepts a stereo flip chain on an adapter with a stereo
        // path (WARP has one); the host has no stereo presentation and
        // IDXGIFactory2::IsWindowedStereoEnabled reports FALSE, as for the
        // D3D11 chains.
        unimplemented("IDXGIFactory2::CreateSwapChainForHwnd",
                      "Stereo = TRUE (no stereo presentation)");
        return DXGI_ERROR_INVALID_CALL;
    }
    return S_OK;
}

void Frontend::create_swap_chain(Marshaler& m, SwapChainApi api) {
    std::optional<DxgiManager::ApiLock> dxgi_lock;
    if (m_presentation.dxgi != nullptr) dxgi_lock.emplace(*m_presentation.dxgi);
    FrontendLock lock(*this);
    // CreateSwapChain(pDevice, DXGI_SWAP_CHAIN_DESC *, ppSwapChain);
    // CreateSwapChainForHwnd(pDevice, hWnd, DESC1 *, FULLSCREEN_DESC *,
    //     pRestrictToOutput, ppSwapChain);
    // CreateSwapChainForComposition(pDevice, DESC1 *, pRestrictToOutput,
    //     ppSwapChain). Argument 0 is the factory.
    const GuestAddr factory = m.arg_ptr(0);
    CommandQueue* queue = find<CommandQueue>(m.arg_ptr(1), Kind::CommandQueue);
    const usize out_index =
        api == SwapChainApi::Legacy ? 3 : api == SwapChainApi::Hwnd ? 6 : 4;
    const GuestAddr out = m.arg_ptr(out_index);
    // Measured (a08): every failure leaves *ppSwapChain NULL.
    if (out != 0) (void)write_pointer(out, 0);
    auto chain = std::make_unique<SwapChain>();
    chain->composition = api == SwapChainApi::Composition;
    GuestAddr restrict_output = 0;
    bool fullscreen_requested = false;
    if (api == SwapChainApi::Legacy) {
        // DXGI_SWAP_CHAIN_DESC: BufferDesc (DXGI_MODE_DESC, 28 bytes),
        // SampleDesc, BufferUsage, BufferCount, OutputWindow (pointer),
        // Windowed, SwapEffect, Flags.
        const GuestAddr desc = m.arg_ptr(2);
        if (desc == 0 || out == 0 || queue == nullptr) {
            m.set_return(DXGI_ERROR_INVALID_CALL);
            return;
        }
        const u32 window_offset = m_is_64bit ? 48u : 44u;
        const u32 after = window_offset + (m_is_64bit ? 8u : 4u);
        chain->width = read_u32(desc + 0);
        chain->height = read_u32(desc + 4);
        chain->refresh_numerator = read_u32(desc + 8);
        chain->refresh_denominator = read_u32(desc + 12);
        chain->format = read_u32(desc + 16);
        chain->scanline_ordering = read_u32(desc + 20);
        chain->fullscreen_scaling = read_u32(desc + 24);
        if (read_u32(desc + 28) != 1 || read_u32(desc + 32) != 0) {
            m.set_return(DXGI_ERROR_INVALID_CALL);
            return;
        }
        chain->buffer_usage = read_u32(desc + 36);
        chain->buffer_count = read_u32(desc + 40);
        GuestAddr window = 0;
        (void)read_pointer(desc + window_offset, window);
        chain->hwnd = window;
        fullscreen_requested = read_u32(desc + after) == 0;
        chain->swap_effect = read_u32(desc + after + 4);
        chain->flags = read_u32(desc + after + 8);
        chain->scaling = kScalingStretch;
        chain->alpha_mode = kAlphaUnspecified;
        if (chain->hwnd == 0) {
            m.set_return(DXGI_ERROR_INVALID_CALL);
            return;
        }
    } else {
        const GuestAddr desc = m.arg_ptr(api == SwapChainApi::Hwnd ? 3 : 2);
        if (api == SwapChainApi::Hwnd) {
            chain->hwnd = m.arg_ptr(2);
            restrict_output = m.arg_ptr(5);
        } else {
            restrict_output = m.arg_ptr(3);
        }
        if (desc == 0 || out == 0 || queue == nullptr ||
            (api == SwapChainApi::Hwnd && chain->hwnd == 0) ||
            (restrict_output != 0 && m_presentation.dxgi != nullptr &&
             !m_presentation.dxgi->is_output_object(restrict_output))) {
            m.set_return(DXGI_ERROR_INVALID_CALL);
            return;
        }
        // DXGI_SWAP_CHAIN_DESC1.
        chain->width = read_u32(desc + 0);
        chain->height = read_u32(desc + 4);
        chain->format = read_u32(desc + 8);
        chain->stereo = read_u32(desc + 12);
        if (read_u32(desc + 16) != 1 || read_u32(desc + 20) != 0) {
            m.set_return(DXGI_ERROR_INVALID_CALL);
            return;
        }
        chain->buffer_usage = read_u32(desc + 24);
        chain->buffer_count = read_u32(desc + 28);
        chain->scaling = read_u32(desc + 32);
        chain->swap_effect = read_u32(desc + 36);
        chain->alpha_mode = read_u32(desc + 40);
        chain->flags = read_u32(desc + 44);
        if (api == SwapChainApi::Hwnd) {
            if (const GuestAddr fs = m.arg_ptr(4); fs != 0) {
                // DXGI_SWAP_CHAIN_FULLSCREEN_DESC.
                chain->refresh_numerator = read_u32(fs + 0);
                chain->refresh_denominator = read_u32(fs + 4);
                chain->scanline_ordering = read_u32(fs + 8);
                chain->fullscreen_scaling = read_u32(fs + 12);
                fullscreen_requested = read_u32(fs + 16) == 0;
            }
        }
        if (chain->composition && (chain->width == 0 || chain->height == 0)) {
            m.set_return(DXGI_ERROR_INVALID_CALL);
            return;
        }
    }
    // Learn: a D3D12 chain is created on a direct command queue.
    if (queue->type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    if (u32 error = validate_swap_chain(*chain, api); error != S_OK) {
        m.set_return(error);
        return;
    }
    // Learn (DXGI_SWAP_CHAIN_DESC1): a zero Width or Height takes both from
    // the window's client area.
    if (!chain->composition) {
        const auto client = m_presentation.client_size
                                ? m_presentation.client_size(chain->hwnd)
                                : std::nullopt;
        if (!client) {
            d3d12_diag("CreateSwapChain: hwnd 0x%llx is not a window; every "
                       "Present is occluded",
                       static_cast<unsigned long long>(chain->hwnd));
        }
        if (chain->width == 0 || chain->height == 0) {
            if (!client) {
                m.set_return(DXGI_ERROR_INVALID_CALL);
                return;
            }
            chain->width = std::max(1u, client->first);
            chain->height = std::max(1u, client->second);
        }
        // A window has at most one flip-model chain (Learn; measured
        // E_ACCESSDENIED).
        for (const auto& [address, object] : m_objects) {
            if (object->kind != Kind::SwapChain) continue;
            const auto& other = static_cast<const SwapChain&>(*object);
            if (!other.composition && other.hwnd == chain->hwnd) {
                m.set_return(E_ACCESSDENIED);
                return;
            }
        }
    }
    chain->device = queue->device;
    chain->queue = queue->address;
    // The chain holds the queue (measured: "swap chain holds the queue"),
    // its factory and restrict-to output.
    add_ref(*queue);
    if (m_presentation.dxgi != nullptr) {
        if (factory != 0 && m_presentation.dxgi->retain_object(factory)) {
            chain->factory = factory;
        }
        if (restrict_output != 0 &&
            m_presentation.dxgi->retain_object(restrict_output)) {
            chain->restrict_output = restrict_output;
        }
    }
    if ((chain->flags & kFlagFrameLatencyWaitable) != 0) {
        chain->latency = std::make_shared<SwapChain::Latency>();
    }
    if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        std::fprintf(stderr, "[d3d12-profile] swap chain flags=0x%x buffers=%zu max-latency=%u\n",
                     chain->flags, chain->buffers.size(), chain->max_frame_latency);
    }
    SwapChain* raw = chain.get();
    const GuestAddr address = publish(std::move(chain));
    if (address == 0) {
        m.set_return(E_OUTOFMEMORY);
        return;
    }
    if (raw->device != 0) add_device_ref(raw->device);
    if (u32 error = create_swap_chain_buffers(*raw); error != S_OK) {
        (void)release(address);
        m.set_return(error);
        return;
    }
    (void)write_pointer(out, address);
    // Learn (CreateSwapChain): "If you attempt to create a swap chain in
    // full-screen mode, and full-screen mode is unavailable, the swap chain
    // will be created in windowed mode and DXGI_STATUS_OCCLUDED will be
    // returned." Measured (a73 rules12, D3D12 ForHwnd and CreateSwapChain
    // with Windowed=FALSE): S_OK and full-screen with the desktop's focus,
    // DXGI_STATUS_OCCLUDED and windowed without it. The transition releases
    // the locks, so the chain is looked up again after it.
    if (!fullscreen_requested) {
        m.set_return(S_OK);
        return;
    }
    const u64 serial = raw->serial;
    const bool entered = enter_fullscreen(address, 0) == S_OK;
    // Buffers made at creation are the full-screen ones: no ResizeBuffers
    // is owed (ExclusiveState::needs_resize_buffers).
    if (SwapChain* created = find_serial<SwapChain>(address, serial, Kind::SwapChain)) {
        created->exclusive.needs_resize_buffers = false;
    }
    m.set_return(entered ? S_OK : DXGI_STATUS_OCCLUDED);
}

// =============================================================================
// Exclusive full-screen (dxgi_exclusive_fullscreen.hpp)
// =============================================================================

void Frontend::run_unlocked(const std::function<void()>& transition) {
    // The frontend lock first, the DXGI API lock (held when the call came
    // through an IDXGIFactory method) second, so they are taken back in the
    // creation order: DXGI, then the frontend.
    FrontendUnlock frontend(*this);
    if (m_presentation.dxgi != nullptr) {
        DxgiManager::ApiUnlock api(*m_presentation.dxgi);
        transition();
        return;
    }
    transition();
}

u32 Frontend::enter_fullscreen(GuestAddr address, GuestAddr target) {
    SwapChain* chain = find<SwapChain>(address, Kind::SwapChain);
    if (chain == nullptr) return DXGI_ERROR_INVALID_CALL;
    if (m_presentation.dxgi == nullptr) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    DxgiManager& dxgi = *m_presentation.dxgi;
    const u64 serial = chain->serial;
    dxgi::ExclusiveRequest request;
    request.hwnd = chain->hwnd;
    request.buffer_width = chain->width;
    request.buffer_height = chain->height;
    request.flags = chain->flags;
    request.flip_model = true;  // a D3D12 chain is always flip model
    request.window_missing =
        !(m_presentation.client_size &&
          m_presentation.client_size(chain->hwnd).has_value());
    // Every device is created on DXGI's one display adapter.
    const GuestAddr adapter = dxgi.create_default_adapter();
    request.adapter = adapter;
    const u32 result = dxgi::enter_exclusive(
        dxgi, m_presentation.exclusive, address, request, target,
        [this, address, serial]() -> dxgi::ExclusiveState* {
            SwapChain* c = find_serial<SwapChain>(address, serial, Kind::SwapChain);
            return c != nullptr ? &c->exclusive : nullptr;
        },
        [this](const std::function<void()>& transition) {
            run_unlocked(transition);
        },
        [this](GuestAddr output) { release_dxgi_unlocked(output); },
        &d3d12_diag);
    if (adapter != 0) dxgi.release_adapter(adapter);
    return result;
}

void Frontend::leave_fullscreen(GuestAddr address, bool leave_host_space) {
    SwapChain* chain = find<SwapChain>(address, Kind::SwapChain);
    if (chain == nullptr || m_presentation.dxgi == nullptr) return;
    const u64 serial = chain->serial;
    dxgi::leave_exclusive(
        *m_presentation.dxgi, m_presentation.exclusive, address, chain->hwnd,
        true,
        [this, address, serial]() -> dxgi::ExclusiveState* {
            SwapChain* c = find_serial<SwapChain>(address, serial, Kind::SwapChain);
            return c != nullptr ? &c->exclusive : nullptr;
        },
        leave_host_space,
        [this](const std::function<void()>& transition) {
            run_unlocked(transition);
        },
        [this](GuestAddr output) { release_dxgi_unlocked(output); },
        &d3d12_diag);
}

u32 Frontend::resize_fullscreen_target(GuestAddr address, u32 width,
                                       u32 height) {
    SwapChain* chain = find<SwapChain>(address, Kind::SwapChain);
    if (chain == nullptr) return DXGI_ERROR_INVALID_CALL;
    if (m_presentation.dxgi == nullptr) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    const u64 serial = chain->serial;
    return dxgi::resize_exclusive_target(
        *m_presentation.dxgi, m_presentation.exclusive, address, chain->hwnd,
        chain->flags, width, height,
        [this, address, serial]() -> dxgi::ExclusiveState* {
            SwapChain* c = find_serial<SwapChain>(address, serial, Kind::SwapChain);
            return c != nullptr ? &c->exclusive : nullptr;
        },
        [this](const std::function<void()>& transition) {
            run_unlocked(transition);
        },
        &d3d12_diag);
}

u32 Frontend::create_swap_chain_buffers(SwapChain& chain) {
    release_swap_chain_buffers(chain);
    for (u32 index = 0; index < chain.buffer_count; ++index) {
        auto resource = std::make_unique<Resource>();
        resource->device = chain.device;
        ResourceDescription& d = resource->desc;
        d.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        d.width = chain.width;
        d.height = chain.height;
        d.depth_or_array_size = 1;
        d.mip_levels = 1;
        d.format = chain.format;
        d.sample_count = 1;
        d.sample_quality = 0;
        d.layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d.flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        resource->committed = true;
        resource->heap_properties.type = D3D12_HEAP_TYPE_DEFAULT;
        resource->heap_properties.creation_node_mask = 1;
        resource->heap_properties.visible_node_mask = 1;
        resource->heap_flags = kBufferHeapFlags;
        resource->initial_state = D3D12_RESOURCE_STATE_COMMON;  // PRESENT
        resource->swap_chain = chain.address;
        if (u32 error = create_resource_backend(*resource, nullptr, 0, false);
            error != S_OK) {
            release_swap_chain_buffers(chain);
            return error;
        }
        const GuestAddr device = resource->device;
        const GuestAddr address = publish(std::move(resource));
        if (address == 0) {
            release_swap_chain_buffers(chain);
            return E_OUTOFMEMORY;
        }
        if (device != 0) add_device_ref(device);
        chain.buffers.push_back(address);
    }
    chain.current = 0;
    return S_OK;
}

void Frontend::release_swap_chain_buffers(SwapChain& chain) {
    std::vector<GuestAddr> buffers = std::move(chain.buffers);
    chain.buffers.clear();
    for (const GuestAddr buffer : buffers) (void)release(buffer);
}

// =============================================================================
// Present
// =============================================================================

// A Present the submission worker can show after the lists submitted before
// it, returning S_OK now: what present() would return for it is known at the
// call (SyncInterval 0, no TEST / DO_NOT_WAIT / DO_NOT_SEQUENCE, no pending
// ResizeBuffers, not occluded), and show() runs the same on either thread.
//
// FRAME_LATENCY_WAITABLE_OBJECT chains take it too. Learn
// (IDXGISwapChain2::GetFrameLatencyWaitableObject, SetMaximumFrameLatency):
// the object is signalled once per frame as a queued frame retires, starting
// at the maximum latency, and Present does not wait for the backlog; the
// application waits on the object. show() releases the object when the
// frame's GPU work completes, on whichever thread shows it. Synchronous, a
// waitable chain's Present would wait for every list replayed before it, each
// frame, on the thread an application submits its rendering from.
//
// An exclusive full-screen chain takes it while it is in the foreground;
// a background one keeps present() (DXGI_STATUS_OCCLUDED).
//
// A waitable chain queues its Presents in order, however many the worker
// has not reached yet, and with any SyncInterval: Present never blocks for
// frame latency there (the application waits on the object), and the
// worker shows each frame after the work queued before it, at its own
// SyncInterval. Refusing while one is still queued would send every Present
// that arrives during a long replay to present()'s full drain, so the
// submitting thread would wait for the replay each frame, with the fence calls
// of the other threads queued behind the exclusive hold.
//
// A chain without the object keeps DXGI's blocking Present, at any
// SyncInterval: it returns at once until three accepted frames are not
// finished (PresentBacklog), then waits for the oldest, with no frontend lock
// held. The interval paces the worker's show, not the call. Sent to present()
// instead, every Present of an application with VSync on would wait for the
// whole replay behind it and then for the exclusive lock.
namespace {
constexpr u32 kHostPresentQueueCap = 16;
void note_sync_present(const char* reason) {
    if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        ::vitreo::graphics::frame_profile::note_internal(reason);
    }
}
}  // namespace

bool Frontend::try_async_present(GuestAddr address, u32 sync_interval, u32 flags,
                                 std::shared_ptr<PresentBacklog>& full) {
    if (flags != 0 && flags != kPresentAllowTearing) {
        note_sync_present("d3d12-present-sync:flags");
        return false;
    }
    // SyncInterval past 4 is DXGI_ERROR_INVALID_CALL, and ALLOW_TEARING
    // needs SyncInterval 0 (present() answers both).
    if (sync_interval > 4 || (sync_interval != 0 && flags != 0)) {
        note_sync_present("d3d12-present-sync:interval");
        return false;
    }
    auto* chain = find<SwapChain>(address, Kind::SwapChain);
    const bool waitable = chain != nullptr && (chain->flags & kFlagFrameLatencyWaitable) != 0;
    if (chain != nullptr && chain->exclusive.fullscreen) {
        // ALLOW_TEARING is INVALID_CALL in exclusive full-screen (present()).
        if (flags != 0) return false;
        const auto& exclusive = m_presentation.exclusive;
        const bool background =
            exclusive.application_active && !exclusive.application_active() &&
            (!exclusive.window_occluded || exclusive.window_occluded(chain->hwnd));
        if (background) return false;
    }
    if (chain == nullptr || chain->composition ||
        chain->exclusive.needs_resize_buffers ||
        (flags == kPresentAllowTearing && (chain->flags & kFlagAllowTearing) == 0) ||
        chain->source_width != 0 || chain->source_height != 0 ||
        chain->rotation != 1 || chain->color_space != 0 ||
        chain->background != std::array{0.0f, 0.0f, 0.0f, 1.0f} ||
        chain->hdr_metadata_type != 0 || !chain->backend ||
        !chain->backend->valid() || chain->buffers.size() < 2 ||
        m_stage_capturing || !m_presentation.client_size) {
        note_sync_present("d3d12-present-sync:chain-state");
        return false;
    }
    const auto size = m_presentation.client_size(chain->hwnd);
    if (!size || size->first == 0 || size->second == 0) {
        note_sync_present("d3d12-present-sync:no-window");
        return false;
    }
    std::lock_guard lock(chain->present_mutex);
    if (waitable) {
        if (chain->host_presents_unrun.load(std::memory_order_acquire) >= kHostPresentQueueCap) {
            note_sync_present("d3d12-present-sync:queue-cap");
            return false;
        }
    } else if (chain->backlog->full()) {
        full = chain->backlog;
        return false;
    }
    const GuestAddr buffer = chain->buffers[chain->current];
    const Resource* resource = find<Resource>(buffer, Kind::Resource);
    if (resource == nullptr || !resource->texture) {
        note_sync_present("d3d12-present-sync:buffer");
        return false;
    }
    CommandQueue::Pending op{};
    op.op = CommandQueue::Pending::Op::Present;
    op.chain = address;
    op.chain_serial = chain->serial;
    op.buffer = buffer;
    op.buffer_serial = resource->serial;
    op.sync_interval = sync_interval;
    op.present_flags = flags;
    op.present_backend = chain->backend;
    op.present_texture = resource->texture;
    op.present_frame = std::make_shared<PresentBacklog::Frame>(chain->backlog);
    chain->host_presents_unrun.fetch_add(1, std::memory_order_acq_rel);
    m_host_presents.fetch_add(1);
    // Shown under the shared and the replay lock. The replay lock covers what
    // show() changes: the backend's stream, the queues' held work, the query
    // resolves and the chain's frames in flight. The shared lock keeps the
    // chain, its presenter and its buffers, which only exclusive calls resize
    // or release; the back buffer index and the present count changed at
    // acceptance, under present_mutex. An exclusive hold would make each frame
    // wait for every list translation in flight, and would shut out all other
    // calls until the frame is handed over.
    auto needs_exclusive = [this, address, serial = chain->serial] {
        if (tidy_due() || dump_requested()) return true;
        const auto* current = find_serial<SwapChain>(address, serial, Kind::SwapChain);
        if (current == nullptr) return false;
        // Making the presenter, or a composition's state, is the chain's own.
        if (!current->backend || current->composition) return true;
        // Behind a wait of its queue it becomes exclusive queue work.
        const auto* queue = find<CommandQueue>(current->queue, Kind::CommandQueue);
        return queue != nullptr && !queue->pending.empty();
    };
    submit_async([this, op = std::move(op)]() mutable {
        if (m_lock.mode() == FrontendRwLock::Mode::Exclusive) tidy();
        if (auto* current = find_serial<SwapChain>(op.chain, op.chain_serial, Kind::SwapChain)) {
            current->host_presents_unrun.fetch_sub(1, std::memory_order_acq_rel);
            auto* queue = find<CommandQueue>(current->queue, Kind::CommandQueue);
            if (queue != nullptr && !queue->pending.empty()) {
                queue->pending.push_back(std::move(op));
                m_exclusive_queue_ops.fetch_add(1);
            } else {
                show(*current, op.buffer, op.buffer_serial, op.sync_interval,
                     op.present_flags, true, std::move(op.present_frame));
            }
        }
        m_host_presents.fetch_sub(1);
    }, std::move(needs_exclusive));
    chain->current = (chain->current + 1) % static_cast<u32>(chain->buffers.size());
    ++chain->present_count;
    m_build_pool.note_present();
    chain->last_present_qpc = virtual_qpc_ticks();
    return true;
}

u32 Frontend::present(SwapChain& chain, u32 sync_interval, u32 flags,
                      GuestAddr dirty_rects, u32 dirty_count) {
    // Measured (a08 present): SyncInterval 0..4; ALLOW_TEARING needs the
    // chain flag and interval 0; undefined bits, STEREO_* on a mono chain
    // and RESTRICT_TO_OUTPUT without an output are refused; TEST stands
    // alone and DO_NOT_SEQUENCE takes neither RESTART nor DO_NOT_WAIT
    // (Learn, DXGI_PRESENT).
    if (sync_interval > 4 || (flags & ~kPresentDefined) != 0 ||
        (flags & (kPresentStereoPreferRight | kPresentStereoTemporaryMono)) != 0 ||
        ((flags & kPresentRestrictToOutput) != 0 && chain.restrict_output == 0) ||
        ((flags & kPresentAllowTearing) != 0 &&
         ((chain.flags & kFlagAllowTearing) == 0 || sync_interval != 0 ||
          // Learn DXGI_PRESENT_ALLOW_TEARING: not in exclusive full-screen
          // (measured a73: INVALID_CALL, Present and Present1).
          chain.exclusive.fullscreen)) ||
        ((flags & kPresentTest) != 0 && flags != kPresentTest) ||
        ((flags & kPresentDoNotSequence) != 0 &&
         (flags & (kPresentRestart | kPresentDoNotWait)) != 0) ||
        chain.buffers.empty()) {
        return DXGI_ERROR_INVALID_CALL;
    }
    // Learn SetFullscreenState: after a full-screen / windowed transition
    // "you must call ResizeBuffers to ensure that your call to
    // IDXGISwapChain1::Present1 succeeds" (measured a73: INVALID_CALL in both
    // directions, DXGI_PRESENT_TEST included, until ResizeBuffers).
    if (chain.exclusive.needs_resize_buffers) return DXGI_ERROR_INVALID_CALL;
    // A full-screen chain keeps full-screen when another application takes
    // the foreground (measured a73 focus12: GetFullscreenState TRUE); its
    // Presents are DXGI_STATUS_OCCLUDED and DXGI_PRESENT_TEST is
    // INVALID_CALL until it is foreground again. The host Space stays (a
    // Cmd-Tab away from a Mac full-screen app); once the host shows the
    // window again the chain is not occluded, even before the activation
    // reaches the guest.
    const auto& exclusive = m_presentation.exclusive;
    const bool background =
        chain.exclusive.fullscreen && exclusive.application_active &&
        !exclusive.application_active() &&
        (!exclusive.window_occluded || exclusive.window_occluded(chain.hwnd));
    if (background && (flags & kPresentTest) != 0) {
        return DXGI_ERROR_INVALID_CALL;
    }
    if (dirty_count != 0) {
        // Learn (DXGI_PRESENT_PARAMETERS): dirty rectangles are for the
        // sequential flip model (measured INVALID_CALL on FLIP_DISCARD), and
        // lie inside the buffer.
        if (chain.swap_effect != kSwapEffectFlipSequential || dirty_rects == 0) {
            return DXGI_ERROR_INVALID_CALL;
        }
        for (u32 index = 0; index < dirty_count; ++index) {
            const GuestAddr r = dirty_rects + index * 16u;
            const i32 left = static_cast<i32>(read_u32(r));
            const i32 top = static_cast<i32>(read_u32(r + 4));
            const i32 right = static_cast<i32>(read_u32(r + 8));
            const i32 bottom = static_cast<i32>(read_u32(r + 12));
            if (left < 0 || top < 0 || right < left || bottom < top ||
                right > static_cast<i32>(chain.width) ||
                bottom > static_cast<i32>(chain.height)) {
                return DXGI_ERROR_INVALID_CALL;
            }
        }
    }
    const bool window_missing =
        !chain.composition &&
        !(m_presentation.client_size &&
          m_presentation.client_size(chain.hwnd).has_value());
    if ((flags & kPresentTest) != 0) {
        return window_missing ? DXGI_STATUS_OCCLUDED : S_OK;
    }
    // DXGI_PRESENT_DO_NOT_WAIT: WAS_STILL_DRAWING when the present queue is
    // full, i.e. the GPU has not finished as many frames as the latency
    // allows (Learn, IDXGIDevice1::SetMaximumFrameLatency: 3 by default; a
    // waitable chain's is its own).
    while (!chain.frames_in_flight.empty() &&
           std::visit([](const auto& frame) { return frame->ready(); },
                      chain.frames_in_flight.front())) {
        chain.frames_in_flight.pop_front();
    }
    const u32 latency_limit =
        (chain.flags & kFlagFrameLatencyWaitable) != 0 ? chain.max_frame_latency
                                                       : 3u;
    if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        // How far the CPU runs ahead: presented frames whose GPU work has
        // not completed, seen at each Present (averaged over 120).
        static thread_local u64 presents = 0;
        static thread_local u64 in_flight_sum = 0;
        in_flight_sum += chain.frames_in_flight.size();
        if (++presents == 120) {
            std::fprintf(stderr, "[d3d12-profile] present frames-in-flight avg=%.2f limit=%u\n",
                         static_cast<double>(in_flight_sum) / 120.0, latency_limit);
            presents = 0;
            in_flight_sum = 0;
        }
    }
    if ((flags & kPresentDoNotWait) != 0 &&
        chain.frames_in_flight.size() >= latency_limit) {
        return DXGI_ERROR_WAS_STILL_DRAWING;
    }
    // DO_NOT_SEQUENCE: the frame already shown stays; the ring does not
    // move (as the D3D11 chains apply it).
    if ((flags & kPresentDoNotSequence) != 0) {
        if (chain.present_count == 0) return S_OK;
        ++chain.present_count;
        chain.last_present_qpc = virtual_qpc_ticks();
        return S_OK;
    }
    const GuestAddr buffer = chain.buffers[chain.current];
    const Resource* resource = find<Resource>(buffer, Kind::Resource);
    const u64 buffer_serial = resource != nullptr ? resource->serial : 0;
    // The present runs in the queue's order: after the lists executed on it
    // before, which may still be held behind a fence wait.
    CommandQueue* queue = find<CommandQueue>(chain.queue, Kind::CommandQueue);
    if (queue != nullptr && !queue->pending.empty()) {
        CommandQueue::Pending op{};
        op.op = CommandQueue::Pending::Op::Present;
        op.chain = chain.address;
        op.chain_serial = chain.serial;
        op.buffer = buffer;
        op.buffer_serial = buffer_serial;
        op.sync_interval = sync_interval;
        op.present_flags = flags;
        queue->pending.push_back(op);
        m_exclusive_queue_ops.fetch_add(1);
    } else {
        show(chain, buffer, buffer_serial, sync_interval, flags, true);
        // A composition chain whose visual is bound but cannot be shown
        // fails the present (D3D11: DXGI_ERROR_INVALID_CALL) and the ring
        // does not move. An unbound chain deferred the frame and succeeded.
        if (chain.composition_present_failed) {
            chain.composition_present_failed = false;
            return DXGI_ERROR_INVALID_CALL;
        }
    }
    chain.current = (chain.current + 1) % static_cast<u32>(chain.buffers.size());
    ++chain.present_count;
    m_build_pool.note_present();
    chain.last_present_qpc = virtual_qpc_ticks();
    return window_missing || background ? DXGI_STATUS_OCCLUDED : S_OK;
}

bool Frontend::present_swap_chain_texture(SwapChain& chain,
                                         ::vitreo::graphics::BackendTexture2D* texture,
                                         u32 sync_interval, u32 flags) {
    // The DXGI_PRESENT flags are this frontend's: Present validated and
    // applied them (TEST, DO_NOT_WAIT, DO_NOT_SEQUENCE; ALLOW_TEARING is
    // SyncInterval 0; RESTART, USE_DURATION and RESTRICT_TO_OUTPUT change
    // nothing shown). None reach the backend, which refuses any (as for the
    // D3D11 chains, BackendSwapChain::present_texture): passing them through
    // dropped every ALLOW_TEARING or DO_NOT_WAIT frame while Present still
    // reported S_OK.
    (void)flags;
    constexpr u32 kBackendFlags = 0;
    // IDXGISwapChain2::SetSourceSize: only [0, 0, w, h] is shown.
    const bool region = chain.source_width != 0 && chain.source_height != 0 &&
                        (chain.source_width < chain.width ||
                         chain.source_height < chain.height);
    if (region) {
        ::vitreo::graphics::BackendSwapChain::PresentRegion r{};
        r.width = chain.source_width;
        r.height = chain.source_height;
        return chain.backend->present_texture_region(texture, r, sync_interval,
                                                      kBackendFlags);
    }
    return chain.backend->present_texture(texture, sync_interval, kBackendFlags);
}

bool Frontend::apply_composition_layer(SwapChain& chain) {
    if (!chain.composition || !chain.composition_layer || !chain.backend) {
        return false;
    }
    // IDXGISwapChain2::SetMatrixTransform scales and translates the chain's
    // content inside its visual, before the visual's own transform. Both are
    // Direct2D row-vector 3x2 matrices, so the combined transform is
    // chain x visual (the D3D11 composition chains apply it the same way).
    ::vitreo::graphics::BackendCompositionLayerDesc layer = *chain.composition_layer;
    const auto& a = chain.matrix;
    const auto b = layer.transform;
    layer.transform = {
        a[0] * b[0] + a[1] * b[2],
        a[0] * b[1] + a[1] * b[3],
        a[2] * b[0] + a[3] * b[2],
        a[2] * b[1] + a[3] * b[3],
        a[4] * b[0] + a[5] * b[2] + b[4],
        a[4] * b[1] + a[5] * b[3] + b[5],
    };
    return chain.backend->configure_composition_layer(layer);
}

bool Frontend::ensure_composition_backend(SwapChain& chain) {
    if (chain.composition_hwnd == 0 || !chain.composition_layer) return false;
    if (!chain.backend || !chain.backend->valid()) {
        void* view = m_presentation.presentation_view
                         ? m_presentation.presentation_view(chain.composition_hwnd)
                         : nullptr;
        if (view == nullptr) {
            d3d12_diag("composition chain 0x%llx: no presentation view for "
                       "hwnd 0x%llx",
                       static_cast<unsigned long long>(chain.address),
                       static_cast<unsigned long long>(chain.composition_hwnd));
            return false;
        }
        ::vitreo::graphics::BackendSwapChainDesc desc{};
        desc.native_view = view;
        desc.width = chain.width;
        desc.height = chain.height;
        desc.pixel_format = texture_format_for(
            chain.format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        desc.buffer_count = chain.buffer_count;
        desc.vsync = true;
        // DXGI_ALPHA_MODE_PREMULTIPLIED: the layer honours per-pixel alpha.
        // Straight alpha is refused at creation, as on the D3D11 chains.
        desc.premultiplied_alpha = chain.alpha_mode == kAlphaPremultiplied;
        chain.backend = m_backend.create_swap_chain(desc);
        if (!chain.backend || !chain.backend->valid()) {
            chain.backend.reset();
            return false;
        }
        apply_presentation_state(chain);
    }
    return apply_composition_layer(chain);
}

bool Frontend::bind_composition_swap_chain(
    GuestAddr address, GuestAddr hwnd,
    const ::vitreo::graphics::BackendCompositionLayerDesc& layer) {
    SwapChain* chain = find<SwapChain>(address, Kind::SwapChain);
    if (chain == nullptr || !chain->composition || hwnd == 0) return false;
    if (chain->composition_hwnd != hwnd) {
        chain->backend.reset();
        chain->composition_hwnd = hwnd;
    }
    chain->composition_layer =
        std::make_shared<::vitreo::graphics::BackendCompositionLayerDesc>(layer);
    if (!ensure_composition_backend(*chain)) return false;
    if (!chain->deferred_present) return true;
    const SwapChain::DeferredPresent deferred = *chain->deferred_present;
    Resource* resource = find_serial<Resource>(deferred.buffer, deferred.serial,
                                               Kind::Resource);
    if (resource == nullptr || !resource->texture) {
        chain->deferred_present.reset();
        return true;
    }
    const QueueWork work(*this, find<CommandQueue>(chain->queue, Kind::CommandQueue));
    if (!present_swap_chain_texture(*chain, resource->texture.get(),
                                    deferred.sync_interval, deferred.flags)) {
        d3d12_diag("Present: the presenter refused the deferred composition "
                   "frame");
        return false;
    }
    chain->deferred_present.reset();
    d3d12_diag("Flush deferred composition present chain=0x%llx",
               static_cast<unsigned long long>(address));
    return true;
}

void Frontend::show(SwapChain& chain, GuestAddr buffer, u64 buffer_serial,
                    u32 sync_interval, u32 flags, bool immediate_present,
                    std::shared_ptr<PresentBacklog::Frame> frame) {
    if (m_lock.mode() == FrontendRwLock::Mode::Exclusive) {
        maybe_rt_dump();
        maybe_present_dump(buffer, buffer_serial);
    }
    // A bound composition chain whose presenter cannot be created has not
    // accepted the frame (D3D11 returns DXGI_ERROR_INVALID_CALL and does not
    // count it). Check that before recording a frame in flight.
    if (chain.composition) chain.composition_present_failed = false;
    if (chain.composition && chain.composition_hwnd != 0 &&
        !ensure_composition_backend(chain)) {
        chain.composition_present_failed = true;
        return;
    }
    const auto* queue = find<CommandQueue>(chain.queue, Kind::CommandQueue);
    const QueueWork work(*this, queue);
    // Nothing of the shared stream holds back a frame of an independent queue,
    // save query values that a signal it waited for follows: who sees the
    // frame done may read them.
    const auto order = queue != nullptr && queue->independent() && !signal_follows_resolves()
                           ? GpuEventSignaler::Order::Independent
                           : GpuEventSignaler::Order::Requests;
    // A program that paces itself on the chain alone never signals a fence.
    if (!m_deferred_resolves.empty()) finish_resolves(m_backend.flush_completion());
    // The frame is the GPU work queued before this present: a point after
    // it (the present queue DO_NOT_WAIT tests), submitted now.
    std::shared_ptr<::vitreo::graphics::GpuCompletion> frame_done;
    if (switches::d3d12::d3d12_present_poll_completion.enabled()) {
        frame_done = m_backend.flush_pollable_completion();
    }
    // Neither a waitable chain's Presents nor the queued ones pass present(),
    // which drops the finished ones.
    while (!chain.frames_in_flight.empty() &&
           std::visit([](const auto& point) { return point->ready(); },
                      chain.frames_in_flight.front())) {
        chain.frames_in_flight.pop_front();
    }
    if (frame_done) {
        if (!frame_done->ready()) chain.frames_in_flight.emplace_back(frame_done);
    } else {
        if (auto frame = m_backend.record_timestamp()) {
            chain.frames_in_flight.emplace_back(std::move(frame));
        }
        frame_done = m_backend.flush_completion();
    }
    if (frame && frame_done && !frame_done->ready()) {
        GpuEventSignaler::instance().run_after(
            frame_done, [frame = std::move(frame)]() mutable { frame.reset(); }, order);
    }
    // FRAME_LATENCY_WAITABLE_OBJECT: the object gains a frame once that work
    // has retired, never past the latency.
    if (chain.latency && m_presentation.release_semaphore) {
        auto latency = chain.latency;
        auto release_semaphore = m_presentation.release_semaphore;
        GpuEventSignaler::instance().run_after(
            std::move(frame_done), [latency, release_semaphore] {
                std::lock_guard<std::mutex> hold(latency->mutex);
                if (latency->alive && latency->handle != 0) {
                    const ntsync::wait_attrib::RoleScope role(
                        ntsync::wait_attrib::Role::SwapchainWaitable);
                    release_semaphore(latency->handle, 1,
                                      static_cast<i32>(latency->cap));
                }
            },
            order);
    }
    // An HWND that is not a window shows nothing (Present reported
    // DXGI_STATUS_OCCLUDED).
    if (!chain.composition &&
        !(m_presentation.client_size &&
          m_presentation.client_size(chain.hwnd).has_value())) {
        return;
    }
    // Learn (CreateSwapChainForComposition / DirectComposition): Present
    // makes the buffer available to the visual. With no visual committed
    // yet, keep this frame and succeed; Commit shows it.
    if (chain.composition && chain.composition_hwnd == 0) {
        chain.deferred_present = SwapChain::DeferredPresent{
            buffer, buffer_serial, sync_interval, flags};
        d3d12_diag("Queue deferred composition present chain=0x%llx sync=%u "
                   "flags=0x%x",
                   static_cast<unsigned long long>(chain.address),
                   sync_interval, flags);
        return;
    }
    Resource* resource = find_serial<Resource>(buffer, buffer_serial, Kind::Resource);
    if (resource == nullptr || !resource->texture) {
        if (chain.composition) chain.composition_present_failed = true;
        return;
    }
    ::vitreo::graphics::note_present_api(::vitreo::graphics::PresentApi::Direct3D12);
    if (!chain.composition && !chain.backend) {
        void* view = m_presentation.presentation_view
                         ? m_presentation.presentation_view(chain.hwnd)
                         : nullptr;
        if (view == nullptr) {
            unimplemented("IDXGISwapChain::Present",
                          "a window with no presentation view in this process");
            return;
        }
        ::vitreo::graphics::BackendSwapChainDesc desc{};
        desc.native_view = view;
        desc.width = chain.width;
        desc.height = chain.height;
        desc.pixel_format = texture_format_for(chain.format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        desc.buffer_count = chain.buffer_count;
        desc.vsync = true;
        std::unique_ptr<::vitreo::graphics::BackendSwapChain> backend =
            m_backend.create_swap_chain(desc);
        if (!backend || !backend->valid()) {
            unimplemented("IDXGISwapChain::Present",
                          "a presenter the backend refused");
            return;
        }
        chain.backend = std::move(backend);
        apply_presentation_state(chain);
    }
    // Under the exclusive lock, keep the writer reservation: the chain, source
    // resource, and backend cannot be resized or released while Present waits
    // for GPU backpressure. (The shared lock keeps them too, and needs no
    // window.) Only independent command-list recording may overlap this call; replay
    // remains excluded. Deferred/composition and main-run-loop paths retain
    // full exclusion, as do nested frontend calls.
    const bool allow_recording =
        switches::d3d12::d3d12_present_recording.enabled();
    struct RecordingWindow {
        FrontendRwLock& lock;
        ~RecordingWindow() { lock.end_recording_window(); }
    };
    bool shown = false;
    {
        RecordingWindow window{m_lock};
        if (allow_recording && immediate_present && !chain.composition &&
            pthread_main_np() == 0 &&
            !diagnostics::ab_cycle_off("d3d12-present-recording")) {
            const bool opened = m_lock.begin_recording_window();
            const bool diagnose =
                switches::d3d12::d3d12_present_recording_diag.enabled();
            static thread_local bool reported = false;
            if (opened && diagnose && !reported) {
                reported = true;
                std::fprintf(stderr, "[d3d12-present-recording] recording window active\n");
            }
        }
        shown = present_swap_chain_texture(
            chain, resource->texture.get(), sync_interval, flags);
    }
    if (!shown) d3d12_diag("Present: the presenter refused the frame");
    if (chain.composition) {
        if (!shown) chain.composition_present_failed = true;
        else chain.deferred_present.reset();
    }
}

// =============================================================================
// IDXGISwapChain4
// =============================================================================

void Frontend::swap_chain_query_interface(Marshaler& m, SwapChain& chain) {
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    Guid iid{};
    const bool known =
        read_guid(m.arg_ptr(1), iid) &&
        (iid == kIID_IUnknown || iid == IID_IDXGIOBJECT ||
         iid == IID_IDXGIDEVICESUBOBJECT ||
         iid == IID_IDXGISWAPCHAIN ||
         iid == IID_IDXGISWAPCHAIN1 ||
         iid == IID_IDXGISWAPCHAIN2 ||
         iid == IID_IDXGISWAPCHAIN3 ||
         iid == IID_IDXGISWAPCHAIN4);
    (void)write_pointer(out, known ? chain.address : 0);
    if (known) add_ref(chain);
    m.set_return(known ? S_OK : E_NOINTERFACE);
}

void Frontend::swap_chain_release(Marshaler& m, SwapChain& chain) {
    // Learn (DXGI Overview, Destroying a Swap Chain) asks applications to
    // leave full-screen before the last Release. One that does not still
    // gets the desktop mode, its window and the host Space back.
    const GuestAddr address = chain.address;
    if (chain.ref_count == 1 &&
        (chain.exclusive.fullscreen || chain.exclusive.host_space)) {
        const u64 serial = chain.serial;
        leave_fullscreen(address, true);
        if (find_serial<SwapChain>(address, serial, Kind::SwapChain) ==
            nullptr) {
            m.set_return(0);
            return;
        }
    }
    m.set_return(release(address));
}

void Frontend::swap_chain_get_parent(Marshaler& m, SwapChain& chain) {
    // GetParent(riid, ppParent): the factory that created the chain.
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    if (chain.factory == 0 || m_presentation.dxgi == nullptr) {
        (void)write_pointer(out, 0);
        m.set_return(E_NOINTERFACE);
        return;
    }
    m.set_return(m_presentation.dxgi->query_object_interface(
        chain.factory, m.arg_ptr(1), out));
}

void Frontend::swap_chain_get_device(Marshaler& m, SwapChain& chain) {
    // IDXGIDeviceSubObject::GetDevice(riid, ppDevice): the queue's device
    // (measured: ID3D12Device yes, the queue and IDXGIDevice no).
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) {
        m.set_return(E_POINTER);
        return;
    }
    Device* device = find<Device>(chain.device, Kind::Device);
    Guid iid{};
    const GuestAddr answer =
        device != nullptr && read_guid(m.arg_ptr(1), iid)
            ? query_interface(*device, iid)
            : 0;
    (void)write_pointer(out, answer);
    m.set_return(answer != 0 ? S_OK : E_NOINTERFACE);
}

void Frontend::swap_chain_present1(Marshaler& m, SwapChain& chain) {
    // Present1(SyncInterval, PresentFlags,
    //     const DXGI_PRESENT_PARAMETERS *: {UINT DirtyRectsCount;
    //     RECT *pDirtyRects; RECT *pScrollRect; POINT *pScrollOffset}).
    const GuestAddr params = m.arg_ptr(3);
    u32 count = 0;
    GuestAddr rects = 0;
    if (params != 0) {
        count = read_u32(params);
        (void)read_pointer(params + (m_is_64bit ? 8u : 4u), rects);
    }
    m.set_return(present(chain, m.arg32(1), m.arg32(2), rects, count));
}

void Frontend::swap_chain_get_buffer(Marshaler& m, SwapChain& chain) {
    // GetBuffer(UINT Buffer, REFIID riid, void **ppSurface): an
    // ID3D12Resource (measured: IUnknown / Resource1 too; IDXGISurface,
    // IDXGIResource and ID3D12Heap are E_NOINTERFACE; a NULL
    // ppSurface or an index past the count is INVALID_CALL).
    const u32 index = m.arg32(1);
    const GuestAddr out = m.arg_ptr(3);
    if (out == 0) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    (void)write_pointer(out, 0);
    Resource* resource =
        index < chain.buffers.size()
            ? find<Resource>(chain.buffers[index], Kind::Resource)
            : nullptr;
    Guid iid{};
    if (resource == nullptr || !read_guid(m.arg_ptr(2), iid)) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    const GuestAddr answer = query_interface(*resource, iid);
    (void)write_pointer(out, answer);
    m.set_return(answer != 0 ? S_OK : E_NOINTERFACE);
}

bool Frontend::try_shared_get_buffer(Marshaler& m) {
    // The success path of swap_chain_get_buffer for an interface the
    // resource answers itself (ID3D12Resource, IUnknown, ...). A tear-off
    // (ID3DDestructionNotifier) creates state, and every failure has its
    // own answer: both go to the exclusive call.
    if (m_tearoffs.contains(m.arg_ptr(0))) return false;
    auto* chain = find<SwapChain>(m.arg_ptr(0), Kind::SwapChain);
    const u32 index = m.arg32(1);
    const GuestAddr out = m.arg_ptr(3);
    if (chain == nullptr || out == 0 || index >= chain->buffers.size()) return false;
    Resource* resource = find<Resource>(chain->buffers[index], Kind::Resource);
    Guid iid{};
    if (resource == nullptr || !read_guid(m.arg_ptr(2), iid) ||
        iid == IID_ID3DDESTRUCTIONNOTIFIER ||
        tearoff_table(*resource, iid) != INTERFACE_TABLE_COUNT ||
        !answers(*resource, iid)) {
        return false;
    }
    if (!write_pointer(out, resource->address)) return false;
    add_ref(*resource);
    m.set_return(S_OK);
    return true;
}

void Frontend::swap_chain_set_fullscreen_state(Marshaler& m, SwapChain& chain) {
    // SetFullscreenState(BOOL Fullscreen, IDXGIOutput *pTarget). Learn:
    // S_OK, DXGI_ERROR_NOT_CURRENTLY_AVAILABLE or
    // DXGI_STATUS_MODE_CHANGE_IN_PROGRESS; never on a composition chain.
    // Unlike a D3D11 chain, a FRAME_LATENCY_WAITABLE_OBJECT D3D12 chain
    // goes full-screen (DXGI_SWAP_CHAIN_FLAG: "unless the render API is
    // Direct3D 12"; measured a73 for every flag set, both flip effects,
    // pTarget NULL and an output).
    const bool fullscreen = m.arg32(1) != 0;
    const GuestAddr target = m.arg_ptr(2);
    if (chain.composition) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    if (m_presentation.dxgi != nullptr &&
        m_presentation.dxgi->exclusive_fullscreen().transition) {
        m.set_return(DXGI_STATUS_MODE_CHANGE_IN_PROGRESS);
        return;
    }
    if (fullscreen) {
        const GuestAddr address = chain.address;
        const u32 result = enter_fullscreen(address, target);
        d3d12_diag("IDXGISwapChain::SetFullscreenState(TRUE, 0x%llx) "
                   "chain=0x%llx -> 0x%08x",
                   static_cast<unsigned long long>(target),
                   static_cast<unsigned long long>(address), result);
        m.set_return(result);
        return;
    }
    // Learn: with FALSE pTarget "must" be NULL (measured a73:
    // INVALID_CALL on a full-screen chain, S_OK on a windowed one).
    if (dxgi::windowed_target_refused(chain.exclusive, target)) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    // The host Space is left only when the application is foreground: a
    // FALSE issued from the background must not pull the window out of
    // the Space the user Cmd-Tabbed away from (as for the D3D11 chains).
    const auto& active = m_presentation.exclusive.application_active;
    leave_fullscreen(chain.address, !active || active());
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_fullscreen_state(Marshaler& m, SwapChain& chain) {
    // GetFullscreenState(BOOL *pFullscreen, IDXGIOutput **ppTarget),
    // both optional: TRUE and the output (one new reference) while
    // full-screen, else FALSE and NULL.
    const GuestAddr state = m.arg_ptr(1);
    const GuestAddr output = m.arg_ptr(2);
    if (m_presentation.dxgi == nullptr) {
        if (state != 0) (void)m_memory.write_u32(state, 0);
        if (output != 0) (void)write_pointer(output, 0);
        m.set_return(S_OK);
        return;
    }
    std::function<void(u32)> write_state;
    if (state != 0) {
        write_state = [this, state](u32 value) {
            (void)m_memory.write_u32(state, value);
        };
    }
    std::function<bool(GuestAddr)> write_output;
    if (output != 0) {
        write_output = [this, output](GuestAddr value) {
            return write_pointer(output, value);
        };
    }
    dxgi::report_fullscreen_state(*m_presentation.dxgi, chain.exclusive,
                                  write_state, write_output,
                                  [this](GuestAddr target) {
                                      release_dxgi_unlocked(target);
                                  });
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_desc(Marshaler& m, SwapChain& chain) {
    // DXGI_SWAP_CHAIN_DESC.
    const GuestAddr desc = m.arg_ptr(1);
    if (desc == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const u32 window_offset = m_is_64bit ? 48u : 44u;
    const u32 after = window_offset + (m_is_64bit ? 8u : 4u);
    std::vector<u8> zero(m_is_64bit ? 72u : 60u, 0u);
    (void)m_memory.write_bytes(desc, zero.data(), zero.size());
    (void)m_memory.write_u32(desc + 0, chain.width);
    (void)m_memory.write_u32(desc + 4, chain.height);
    (void)m_memory.write_u32(desc + 8, chain.refresh_numerator);
    (void)m_memory.write_u32(desc + 12, chain.refresh_denominator);
    (void)m_memory.write_u32(desc + 16, chain.format);
    (void)m_memory.write_u32(desc + 20, chain.scanline_ordering);
    (void)m_memory.write_u32(desc + 24, chain.fullscreen_scaling);
    (void)m_memory.write_u32(desc + 28, 1);
    (void)m_memory.write_u32(desc + 32, 0);
    (void)m_memory.write_u32(desc + 36, chain.buffer_usage);
    (void)m_memory.write_u32(desc + 40, chain.buffer_count);
    (void)write_pointer(desc + window_offset, chain.hwnd);
    (void)m_memory.write_u32(desc + after,  // Windowed
                             chain.exclusive.fullscreen ? 0u : 1u);
    (void)m_memory.write_u32(desc + after + 4, chain.swap_effect);
    (void)m_memory.write_u32(desc + after + 8, chain.flags);
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_desc1(Marshaler& m, SwapChain& chain) {
    const GuestAddr desc = m.arg_ptr(1);
    if (desc == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const u32 values[12] = {chain.width,       chain.height,
                            chain.format,      chain.stereo,
                            1,                 0,
                            chain.buffer_usage, chain.buffer_count,
                            chain.scaling,     chain.swap_effect,
                            chain.alpha_mode,  chain.flags};
    for (u32 i = 0; i < 12; ++i) (void)m_memory.write_u32(desc + i * 4u, values[i]);
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_fullscreen_desc(Marshaler& m, SwapChain& chain) {
    const GuestAddr desc = m.arg_ptr(1);
    if (desc == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (chain.composition) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    (void)m_memory.write_u32(desc + 0, chain.refresh_numerator);
    (void)m_memory.write_u32(desc + 4, chain.refresh_denominator);
    (void)m_memory.write_u32(desc + 8, chain.scanline_ordering);
    (void)m_memory.write_u32(desc + 12, chain.fullscreen_scaling);
    (void)m_memory.write_u32(desc + 16, chain.exclusive.fullscreen ? 0u : 1u);
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_hwnd(Marshaler& m, SwapChain& chain) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (chain.composition) {
        (void)write_pointer(out, 0);
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    (void)write_pointer(out, chain.hwnd);
    m.set_return(S_OK);
}

void Frontend::swap_chain_resize_buffers(Marshaler& m, SwapChain& chain, usize slot) {
    using S = SwapChainSlot;
    // ResizeBuffers(BufferCount, Width, Height, NewFormat,
    //     SwapChainFlags); ResizeBuffers1 adds const UINT
    //     *pCreationNodeMask and IUnknown *const *ppPresentQueue.
    u32 count = m.arg32(1);
    u32 width = m.arg32(2);
    u32 height = m.arg32(3);
    u32 format = m.arg32(4);
    const u32 flags = m.arg32(5);
    // Measured: while the application holds a buffer, INVALID_CALL.
    for (const GuestAddr buffer : chain.buffers) {
        const Resource* r = find<Resource>(buffer, Kind::Resource);
        if (r != nullptr && r->ref_count > 1) {
            m.set_return(DXGI_ERROR_INVALID_CALL);
            return;
        }
    }
    if (count == 0) count = chain.buffer_count;
    if (format == DXGI_FORMAT_UNKNOWN) format = chain.format;
    // Measured: one buffer, an sRGB format, or adding ALLOW_TEARING /
    // FRAME_LATENCY_WAITABLE_OBJECT is E_INVALIDARG.
    if (count < 2 || count > 16 || !flip_format(format) ||
        ((flags ^ chain.flags) &
         (kFlagAllowTearing | kFlagFrameLatencyWaitable)) != 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (slot == S::ResizeBuffers1) {
        const GuestAddr masks = m.arg_ptr(6);
        const GuestAddr queues = m.arg_ptr(7);
        if (masks == 0 || queues == 0) {
            m.set_return(DXGI_ERROR_INVALID_CALL);
            return;
        }
        const usize pointer_size = m_is_64bit ? 8u : 4u;
        for (u32 index = 0; index < count; ++index) {
            GuestAddr q = 0;
            (void)read_pointer(queues + index * pointer_size, q);
            const CommandQueue* present_queue =
                find<CommandQueue>(q, Kind::CommandQueue);
            if (read_u32(masks + index * 4u) != 1 || present_queue == nullptr ||
                present_queue->device != chain.device) {
                m.set_return(DXGI_ERROR_INVALID_CALL);
                return;
            }
        }
    }
    if ((width == 0 || height == 0) && !chain.composition) {
        const auto client = m_presentation.client_size
                                ? m_presentation.client_size(chain.hwnd)
                                : std::nullopt;
        if (client) {
            width = std::max(1u, client->first);
            height = std::max(1u, client->second);
        }
    }
    if (width == 0 || height == 0) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    chain.width = width;
    chain.height = height;
    chain.format = format;
    chain.buffer_count = count;
    chain.flags = flags;
    chain.source_width = 0;
    chain.source_height = 0;
    // Resize releases the buffers, so a frame retained for a visual that
    // is not bound yet no longer names a resource.
    chain.deferred_present.reset();
    if (u32 error = create_swap_chain_buffers(chain); error != S_OK) {
        m.set_return(error);
        return;
    }
    if (chain.backend &&
        !chain.backend->resize(width, height,
                               texture_format_for(format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
                               count)) {
        chain.backend.reset();  // re-created at the next Present
    }
    // The ResizeBuffers a full-screen transition asks for (Present).
    chain.exclusive.needs_resize_buffers = false;
    m.set_return(S_OK);
}

void Frontend::swap_chain_resize_target(Marshaler& m, SwapChain& chain) {
    // ResizeTarget(const DXGI_MODE_DESC *): a windowed chain resizes its
    // window's client area; a full-screen one "changes the display mode
    // on the target output" (measured a73: without ALLOW_MODE_SWITCH
    // S_OK and the desktop mode and window stay; NULL is INVALID_CALL).
    const GuestAddr mode = m.arg_ptr(1);
    if (mode == 0 || chain.composition) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    if (m_presentation.dxgi != nullptr &&
        m_presentation.dxgi->exclusive_fullscreen().transition) {
        m.set_return(DXGI_STATUS_MODE_CHANGE_IN_PROGRESS);
        return;
    }
    if (chain.exclusive.fullscreen) {
        m.set_return(resize_fullscreen_target(chain.address, read_u32(mode),
                                              read_u32(mode + 4)));
        return;
    }
    const auto resize_client = m_presentation.resize_client;
    if (!resize_client) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    const u64 hwnd = chain.hwnd;
    const u32 width = read_u32(mode);
    const u32 height = read_u32(mode + 4);
    bool resized = false;
    // The window thread handles these synchronous resize messages and may
    // call back into DXGI or D3D12 while this thread waits for its reply.
    run_unlocked([&] { resized = resize_client(hwnd, width, height); });
    m.set_return(resized ? S_OK : DXGI_ERROR_INVALID_CALL);
}

void Frontend::swap_chain_get_containing_output(Marshaler& m, SwapChain& chain) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    (void)write_pointer(out, 0);
    std::optional<std::array<i32, 4>> rect;
    if (!chain.composition && m_presentation.window_rect) {
        rect = m_presentation.window_rect(chain.hwnd);
    }
    DxgiManager* dxgi = m_presentation.dxgi;
    GuestAddr output = 0;
    if (dxgi != nullptr && rect) {
        run_unlocked([&] {
            const GuestAddr adapter = dxgi->create_default_adapter();
            if (adapter == 0) return;
            output = dxgi->create_containing_output(
                adapter, (*rect)[0], (*rect)[1], (*rect)[2], (*rect)[3]);
            dxgi->release_adapter(adapter);
        });
    }
    if (output == 0) {
        m.set_return(DXGI_ERROR_UNSUPPORTED);
        return;
    }
    if (!write_pointer(out, output)) release_dxgi_unlocked(output);
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_frame_statistics(Marshaler& m, SwapChain& chain) {
    // DXGI_FRAME_STATISTICS: PresentCount, PresentRefreshCount,
    // SyncRefreshCount (UINTs), SyncQPCTime, SyncGPUTime (8-aligned).
    const GuestAddr stats = m.arg_ptr(1);
    if (stats == 0) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    const std::array<u8, 32> zero{};
    (void)m_memory.write_bytes(stats, zero.data(), zero.size());
    if (chain.present_count == 0) {
        m.set_return(DXGI_ERROR_FRAME_STATISTICS_DISJOINT);
        return;
    }
    double hz = 0.0;
    if (m_presentation.dxgi != nullptr) {
        for (const auto& output : m_presentation.dxgi->output_infos()) {
            hz = std::max(hz, output.refresh_rate_hz);
        }
    }
    if (!std::isfinite(hz) || hz < 1.0) hz = 60.0;
    const u64 period =
        std::max<u64>(1, static_cast<u64>(static_cast<double>(kQpcHz) / hz));
    const u64 now = virtual_qpc_ticks();
    const u64 sync_refresh = now / period;
    const u64 present_refresh =
        std::min(sync_refresh, (chain.last_present_qpc + period - 1) / period);
    (void)m_memory.write_u32(stats + 0, chain.present_count);
    (void)m_memory.write_u32(stats + 4, static_cast<u32>(present_refresh));
    (void)m_memory.write_u32(stats + 8, static_cast<u32>(sync_refresh));
    (void)m_memory.write_u64(stats + 16, sync_refresh * period);
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_last_present_count(Marshaler& m, SwapChain& chain) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    // Shared (lock_mode): the host Present counts under present_mutex.
    u32 count = 0;
    {
        std::unique_lock lock(chain.present_mutex, std::defer_lock);
        if (m_lock.mode() == FrontendRwLock::Mode::Shared) lock.lock();
        count = chain.present_count;
    }
    (void)m_memory.write_u32(out, count);
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_restrict_to_output(Marshaler& m, SwapChain& chain) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const bool held = chain.restrict_output != 0 &&
                      m_presentation.dxgi != nullptr &&
                      m_presentation.dxgi->retain_object(chain.restrict_output);
    (void)write_pointer(out, held ? chain.restrict_output : 0);
    m.set_return(S_OK);
}

void Frontend::swap_chain_background_color(Marshaler& m, SwapChain& chain, usize slot) {
    using S = SwapChainSlot;
    // DXGI_RGBA: four floats.
    const GuestAddr rgba = m.arg_ptr(1);
    if (rgba == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (slot == S::SetBackgroundColor) {
        for (u32 c = 0; c < 4; ++c) chain.background[c] = read_f32(rgba + c * 4u);
        if (chain.backend) (void)chain.backend->set_background_color(chain.background);
    } else {
        for (u32 c = 0; c < 4; ++c) {
            u32 bits = 0;
            std::memcpy(&bits, &chain.background[c], 4);
            (void)m_memory.write_u32(rgba + c * 4u, bits);
        }
    }
    m.set_return(S_OK);
}

void Frontend::swap_chain_set_rotation(Marshaler& m, SwapChain& chain) {
    // DXGI_MODE_ROTATION: IDENTITY 1 .. ROTATE270 4.
    const u32 rotation = m.arg32(1);
    if (rotation < 1 || rotation > 4) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    chain.rotation = rotation;
    if (chain.backend && !chain.backend->set_rotation(rotation - 1)) {
        unimplemented("IDXGISwapChain1::SetRotation",
                      "the presenter does not rotate the image");
    }
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_rotation(Marshaler& m, SwapChain& chain) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    (void)m_memory.write_u32(out, chain.rotation);
    m.set_return(S_OK);
}

void Frontend::swap_chain_set_source_size(Marshaler& m, SwapChain& chain) {
    const u32 width = m.arg32(1);
    const u32 height = m.arg32(2);
    if (width == 0 || height == 0 || width > chain.width ||
        height > chain.height) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    chain.source_width = width;
    chain.source_height = height;
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_source_size(Marshaler& m, SwapChain& chain) {
    const GuestAddr w = m.arg_ptr(1);
    const GuestAddr h = m.arg_ptr(2);
    if (w == 0 || h == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    (void)m_memory.write_u32(w, chain.source_width != 0 ? chain.source_width
                                                        : chain.width);
    (void)m_memory.write_u32(h, chain.source_height != 0 ? chain.source_height
                                                         : chain.height);
    m.set_return(S_OK);
}

void Frontend::swap_chain_set_maximum_frame_latency(Marshaler& m, SwapChain& chain, bool waitable) {
    const u32 latency = m.arg32(1);
    if (!waitable || latency == 0 || latency > 16) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    chain.max_frame_latency = latency;
    if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        std::fprintf(stderr, "[d3d12-profile] SetMaximumFrameLatency(%u)\n", latency);
    }
    if (chain.latency) {
        std::lock_guard<std::mutex> hold(chain.latency->mutex);
        chain.latency->cap = latency;
    }
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_maximum_frame_latency(Marshaler& m, SwapChain& chain, bool waitable) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0 || !waitable) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    (void)m_memory.write_u32(out, chain.max_frame_latency);
    m.set_return(S_OK);
}

void Frontend::swap_chain_get_frame_latency_waitable_object(Marshaler& m, SwapChain& chain, bool waitable) {
    // HANDLE: a new handle to the chain's semaphore, which starts full
    // (Learn: one count per frame of latency).
    if (!waitable || !chain.latency || !m_presentation.create_semaphore ||
        !m_presentation.duplicate_handle) {
        m.set_return(0);
        return;
    }
    if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        std::fprintf(stderr, "[d3d12-profile] GetFrameLatencyWaitableObject (max-latency=%u)\n",
                     chain.max_frame_latency);
    }
    std::lock_guard<std::mutex> hold(chain.latency->mutex);
    if (chain.latency->handle == 0) {
        chain.latency->cap = chain.max_frame_latency;
        chain.latency->handle = m_presentation.create_semaphore(
            static_cast<i32>(chain.max_frame_latency), 16);
    }
    m.set_return(chain.latency->handle != 0
                     ? m_presentation.duplicate_handle(chain.latency->handle)
                     : 0);
}

void Frontend::swap_chain_matrix_transform(Marshaler& m, SwapChain& chain, usize slot) {
    using S = SwapChainSlot;
    // DXGI_MATRIX_3X2_F: composition chains only (Learn).
    const GuestAddr matrix = m.arg_ptr(1);
    if (!chain.composition || matrix == 0) {
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    for (u32 i = 0; i < 6; ++i) {
        if (slot == S::SetMatrixTransform) {
            chain.matrix[i] = read_f32(matrix + i * 4u);
        } else {
            u32 bits = 0;
            std::memcpy(&bits, &chain.matrix[i], 4);
            (void)m_memory.write_u32(matrix + i * 4u, bits);
        }
    }
    if (slot == S::SetMatrixTransform) (void)apply_composition_layer(chain);
    m.set_return(S_OK);
}

void Frontend::swap_chain_check_color_space_support(Marshaler& m, SwapChain& chain) {
    // CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE, UINT *pSupport):
    // PRESENT (1) for what the presenter can tag with this buffer format.
    const u32 space = m.arg32(1);
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    const bool present =
        space == kColorSpaceSrgb ||
        (space == kColorSpaceScRgb &&
         chain.format == DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        ((space == kColorSpaceHdr10 || space == kColorSpaceBt2020G22) &&
         chain.format == DXGI_FORMAT_R10G10B10A2_UNORM);
    (void)m_memory.write_u32(out, present ? 1u : 0u);
    m.set_return(S_OK);
}

void Frontend::swap_chain_set_color_space1(Marshaler& m, SwapChain& chain) {
    // Learn (SetColorSpace1): E_INVALIDARG for a space
    // CheckColorSpaceSupport does not report PRESENT for.
    const u32 space = m.arg32(1);
    const bool known =
        space == kColorSpaceSrgb ||
        (space == kColorSpaceScRgb &&
         chain.format == DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        ((space == kColorSpaceHdr10 || space == kColorSpaceBt2020G22) &&
         chain.format == DXGI_FORMAT_R10G10B10A2_UNORM);
    if (!known) {
        m.set_return(E_INVALIDARG);
        return;
    }
    chain.color_space = space;
    apply_presentation_state(chain);
    m.set_return(S_OK);
}

void Frontend::swap_chain_set_hdr_metadata(Marshaler& m, SwapChain& chain) {
    // SetHDRMetaData(DXGI_HDR_METADATA_TYPE, UINT Size, void *pMetaData).
    const u32 type = m.arg32(1);
    const u32 size = m.arg32(2);
    const GuestAddr data = m.arg_ptr(3);
    if (type == kHdrMetadataNone) {
        chain.hdr_metadata_type = type;
        chain.hdr_metadata.clear();
        if (chain.backend) (void)chain.backend->set_hdr10_metadata({});
        m.set_return(S_OK);
        return;
    }
    if (type != kHdrMetadataHdr10 || size != kHdr10MetadataBytes || data == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    chain.hdr_metadata.resize(size);
    if (m_memory.read_bytes(data, chain.hdr_metadata.data(), size).is_err()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    chain.hdr_metadata_type = type;
    if (chain.backend) (void)chain.backend->set_hdr10_metadata(chain.hdr_metadata);
    m.set_return(S_OK);
}

void Frontend::swap_chain_method(Marshaler& m, SwapChain& chain, usize slot) {
    using S = SwapChainSlot;
    const bool waitable = (chain.flags & kFlagFrameLatencyWaitable) != 0;
    switch (slot) {
    case S::QueryInterface:
        swap_chain_query_interface(m, chain);
        return;
    case S::AddRef:
        add_ref(chain);
        m.set_return(chain.ref_count);
        return;
    case S::Release:
        swap_chain_release(m, chain);
        return;
    case S::SetPrivateData:
        m.set_return(set_private_data(m, chain));
        return;
    case S::SetPrivateDataInterface:
        m.set_return(set_private_data_interface(m, chain));
        return;
    case S::GetPrivateData:
        m.set_return(get_private_data(m, chain));
        return;
    case S::GetParent:
        swap_chain_get_parent(m, chain);
        return;
    case S::GetDevice:
        swap_chain_get_device(m, chain);
        return;
    case S::Present:
        m.set_return(present(chain, m.arg32(1), m.arg32(2), 0, 0));
        return;
    case S::Present1:
        swap_chain_present1(m, chain);
        return;
    case S::GetBuffer:
        swap_chain_get_buffer(m, chain);
        return;
    case S::SetFullscreenState:
        swap_chain_set_fullscreen_state(m, chain);
        return;
    case S::GetFullscreenState:
        swap_chain_get_fullscreen_state(m, chain);
        return;
    case S::GetDesc:
        swap_chain_get_desc(m, chain);
        return;
    case S::GetDesc1:
        swap_chain_get_desc1(m, chain);
        return;
    case S::GetFullscreenDesc:
        swap_chain_get_fullscreen_desc(m, chain);
        return;
    case S::GetHwnd:
        swap_chain_get_hwnd(m, chain);
        return;
    case S::GetCoreWindow: {
        // Not a CoreWindow chain (Learn: DXGI_ERROR_INVALID_CALL).
        if (const GuestAddr out = m.arg_ptr(2); out != 0) {
            (void)write_pointer(out, 0);
        }
        m.set_return(DXGI_ERROR_INVALID_CALL);
        return;
    }
    case S::ResizeBuffers:
    case S::ResizeBuffers1:
        swap_chain_resize_buffers(m, chain, slot);
        return;
    case S::ResizeTarget:
        swap_chain_resize_target(m, chain);
        return;
    case S::GetContainingOutput:
        swap_chain_get_containing_output(m, chain);
        return;
    case S::GetFrameStatistics:
        swap_chain_get_frame_statistics(m, chain);
        return;
    case S::GetLastPresentCount:
        swap_chain_get_last_present_count(m, chain);
        return;
    case S::IsTemporaryMonoSupported:
        m.set_return(0);
        return;
    case S::GetRestrictToOutput:
        swap_chain_get_restrict_to_output(m, chain);
        return;
    case S::SetBackgroundColor:
    case S::GetBackgroundColor:
        swap_chain_background_color(m, chain, slot);
        return;
    case S::SetRotation:
        swap_chain_set_rotation(m, chain);
        return;
    case S::GetRotation:
        swap_chain_get_rotation(m, chain);
        return;
    case S::SetSourceSize:
        swap_chain_set_source_size(m, chain);
        return;
    case S::GetSourceSize:
        swap_chain_get_source_size(m, chain);
        return;
    case S::SetMaximumFrameLatency:
        swap_chain_set_maximum_frame_latency(m, chain, waitable);
        return;
    case S::GetMaximumFrameLatency:
        swap_chain_get_maximum_frame_latency(m, chain, waitable);
        return;
    case S::GetFrameLatencyWaitableObject:
        swap_chain_get_frame_latency_waitable_object(m, chain, waitable);
        return;
    case S::SetMatrixTransform:
    case S::GetMatrixTransform:
        swap_chain_matrix_transform(m, chain, slot);
        return;
    case S::GetCurrentBackBufferIndex: {
        std::unique_lock lock(chain.present_mutex, std::defer_lock);
        if (m_lock.mode() == FrontendRwLock::Mode::Shared) lock.lock();
        m.set_return(chain.current);
        return;
    }
    case S::CheckColorSpaceSupport:
        swap_chain_check_color_space_support(m, chain);
        return;
    case S::SetColorSpace1:
        swap_chain_set_color_space1(m, chain);
        return;
    case S::SetHDRMetaData:
        swap_chain_set_hdr_metadata(m, chain);
        return;
    default:
        break;
    }
    unimplemented("IDXGISwapChain4", "slot");
    m.set_return(E_NOTIMPL);
}

}  // namespace vitreo::winapi::d3d12

// =============================================================================
// D3D12Manager
// =============================================================================

namespace vitreo::winapi::inline d3d12 {

void D3D12Manager::set_presentation_services(PresentationServices services) {
    m_frontend->m_presentation = std::move(services);
}

void D3D12Manager::impl_CreateSwapChain(Marshaler& m) {
    m_frontend->create_swap_chain(m, d3d12::Frontend::SwapChainApi::Legacy);
}

void D3D12Manager::impl_CreateSwapChainForHwnd(Marshaler& m) {
    m_frontend->create_swap_chain(m, d3d12::Frontend::SwapChainApi::Hwnd);
}

void D3D12Manager::impl_CreateSwapChainForComposition(Marshaler& m) {
    m_frontend->create_swap_chain(m, d3d12::Frontend::SwapChainApi::Composition);
}

}  // namespace vitreo::winapi::d3d12
