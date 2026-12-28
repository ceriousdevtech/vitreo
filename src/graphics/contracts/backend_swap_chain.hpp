// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file backend_swap_chain.hpp
/// @brief Swap chains, presentation colour spaces, and DirectComposition layers.

#include "graphics/contracts/backend_render_pass.hpp"
#include "graphics/contracts/backend_texture_2d.hpp"
#include "graphics/contracts/format_converter.hpp"
#include <array>
#include <memory>
#include <vector>

namespace vitreo::graphics {

struct BackendSwapChainDesc {
    void* native_view{nullptr};
    unsigned width{0};
    unsigned height{0};
    PixelFormat pixel_format{PixelFormat::Unknown};
    unsigned buffer_count{2};
    bool vsync{true};
    /// Allocate a depth/stencil attachment alongside the back buffer. A guest
    /// API that offers depth testing against the primary render target needs
    /// one; without it, depth state in a draw call has nothing to act on.
    bool depth_stencil{false};
    /// DXGI_ALPHA_MODE_PREMULTIPLIED / STRAIGHT: the layer must honour
    /// per-pixel alpha instead of compositing onto an opaque black plate.
    bool premultiplied_alpha{false};
    /// Back-buffer raster sample count. `1` is no MSAA. Present resolves
    /// into the single-sample drawable.
    unsigned sample_count{1};
    /// This swapchain is one composition layer on a shared host view.
    /// Create adds its layer and does not remove sibling CAMetalLayers
    /// that other swapchains own. False is a window flip-model swapchain:
    /// create still removes leftover CAMetalLayers so a reset does not
    /// leave a stale black plate.
    bool preserve_sibling_metal_layers{false};
};

/// How a presented image's values are to be interpreted (DXGI colour
/// spaces the presenter can honour).
enum class BackendColorSpace : u32 {
    Srgb,               ///< RGB full range, sRGB curve, BT.709 primaries
    ExtendedLinearSrgb, ///< scRGB: linear, BT.709 primaries, values past 1
    Bt2100Pq,           ///< HDR10: SMPTE ST 2084 (PQ), BT.2020 primaries
    Bt2020SrgbGamma,    ///< full range, sRGB curve, BT.2020 primaries
};

/// DirectComposition state for one swap-chain-backed visual. The matrix uses
/// Direct2D's row-vector 3x2 layout: m11, m12, m21, m22, dx, dy.
struct BackendCompositionLayerDesc {
    std::array<float, 6> transform{1.0f, 0.0f, 0.0f,
                                   1.0f, 0.0f, 0.0f};
    std::array<float, 4> clip_rect{}; // left, top, right, bottom
    bool has_clip_rect{false};
    /// IDCompositionDesktopDevice::CreateTargetForHwnd topmost layer.
    /// True places this tree above the target HWND's child windows; false
    /// places it below them.
    bool above_window_children{false};
    int z_order{0};
    BackendFilter interpolation{BackendFilter::Linear};
};

class BackendSwapChain {
public:
    virtual ~BackendSwapChain() = default;

    [[nodiscard]] virtual bool valid() const noexcept = 0;
    [[nodiscard]] virtual const BackendSwapChainDesc& desc() const noexcept = 0;
    [[nodiscard]] virtual bool clear_back_buffer(
        const std::array<float, 4>& color) = 0;

    [[nodiscard]] virtual bool present(unsigned sync_interval,
                                       unsigned flags) = 0;

    /// Present pixels from `source` (typically a guest swapchain Texture2D
    /// backend that received Clear/Draw). When `source` is null, present the
    /// swap chain's private back buffer (D3D9 `begin_render_pass` path).
    /// Default ignores `source` and calls `present`.
    [[nodiscard]] virtual bool present_texture(BackendTexture2D* source,
                                               unsigned sync_interval,
                                               unsigned flags) {
        (void)source;
        return present(sync_interval, flags);
    }

    /// A sub-rectangle of `source`, in source pixels, to present. A
    /// DirectComposition visual clip scopes a pooled swap chain that is
    /// larger than the content it shows (a popup draws into the top-left
    /// of a 512x512 pool entry); presenting the whole surface shows the
    /// uninitialised remainder.
    struct PresentRegion {
        unsigned x{0};
        unsigned y{0};
        unsigned width{0};
        unsigned height{0};
    };
    /// Present only `region` of `source`. Default presents the whole source.
    [[nodiscard]] virtual bool present_texture_region(
        BackendTexture2D* source, const PresentRegion& region,
        unsigned sync_interval, unsigned flags) {
        (void)region;
        return present_texture(source, sync_interval, flags);
    }

    /// Where a placed present lands in the presentation view: a rectangle in
    /// the view's client coordinates (client pixels, Y down, origin top-left)
    /// and the client size those coordinates are relative to. The view maps
    /// that client size onto its bounds.
    struct PresentPlacement {
        int x{0};
        int y{0};
        unsigned width{0};
        unsigned height{0};
        unsigned client_width{0};
        unsigned client_height{0};
    };
    /// A windowed blit present (D3D9 Present with source / destination
    /// rectangles): @p region of @p source (null: this chain's own back
    /// buffer) is stretched into @p placement; the view outside the
    /// placement shows what lies beneath it. Default: unsupported (false).
    [[nodiscard]] virtual bool present_texture_placed(
        BackendTexture2D* source, const PresentRegion& region,
        const PresentPlacement& placement, unsigned sync_interval,
        unsigned flags) {
        (void)source;
        (void)region;
        (void)placement;
        (void)sync_interval;
        (void)flags;
        return false;
    }
    /// Return to the default presentation (the whole image aspect-fitted
    /// into the view) after placed presents.
    virtual void clear_present_placement() {}

    /// True when presenting now would block the caller (the present queue
    /// is full): DXGI_PRESENT_DO_NOT_WAIT then fails instead of waiting.
    [[nodiscard]] virtual bool present_would_block() const { return false; }

    /// DXGI background colour (straight RGBA): the colour of the window
    /// area the swap chain's image does not cover. False when unsupported.
    virtual bool set_background_color(const std::array<float, 4>& rgba) {
        (void)rgba;
        return false;
    }

    /// Rotate the presented image clockwise by 90 degrees x @p quarter_turns
    /// (0..3). False when unsupported.
    virtual bool set_rotation(unsigned quarter_turns) {
        return quarter_turns == 0;
    }

    /// Tag the presented image with @p space. False when unsupported.
    virtual bool set_color_space(BackendColorSpace space) {
        return space == BackendColorSpace::Srgb;
    }

    /// DXGI_HDR_METADATA_HDR10 bytes (28) for an HDR10 image; empty clears.
    virtual bool set_hdr10_metadata(const std::vector<u8>& hdr10) {
        return hdr10.empty();
    }

    /// Copy a presentable color buffer into tightly packed RGBA8 CPU memory.
    ///
    /// When `source` is non-null, read that texture (typically a guest
    /// Texture2D that received Clear/Draw). When `source` is null, read the
    /// swap chain's private presentable back buffer (D3D9 Clear/Present path).
    /// Hosts also use this for foreign-HWND presentation. Backends that cannot
    /// produce pixels return false -- callers must not invent a solid fill.
    [[nodiscard]] virtual bool readback_texture_rgba(
        BackendTexture2D* source, std::vector<u8>& rgba) {
        (void)source;
        rgba.clear();
        return false;
    }

    /// Configure this swap chain as a layer in a DirectComposition visual
    /// tree. Backends that do not expose a compositor return false so Commit
    /// can fail rather than discard visible state.
    [[nodiscard]] virtual bool configure_composition_layer(
        const BackendCompositionLayerDesc& desc) {
        (void)desc;
        return false;
    }

    [[nodiscard]] virtual bool resize(unsigned width, unsigned height,
                                      PixelFormat pixel_format,
                                      unsigned buffer_count) = 0;

    /// Begin recording draws against the back buffer.
    ///
    /// `preserve_contents` keeps what is already there -- a frame that was
    /// cleared first, or an earlier pass. Passing false lets the backend skip
    /// loading the attachment.
    [[nodiscard]] virtual std::unique_ptr<BackendRenderPass>
    begin_render_pass(bool preserve_contents, bool clear_depth,
                      float depth_clear_value,
                      const std::array<BackendTexture2D*,
                                       BACKEND_MAX_RENDER_TARGETS>&
                          color_targets = {}) = 0;

    /// begin_render_pass whose draws also add the samples that pass the
    /// depth and stencil tests to @p occlusion_counter (from
    /// GraphicsBackendDevice::create_occlusion_counter), exactly as
    /// BackendRenderPassDesc::occlusion_counter does for a standalone pass.
    /// A backend that cannot count refuses (null) instead of drawing
    /// uncounted; a null counter is plain begin_render_pass.
    [[nodiscard]] virtual std::unique_ptr<BackendRenderPass>
    begin_render_pass_counted(
        bool preserve_contents, bool clear_depth, float depth_clear_value,
        const std::array<BackendTexture2D*, BACKEND_MAX_RENDER_TARGETS>&
            color_targets,
        GpuOcclusionCounter* occlusion_counter) {
        if (occlusion_counter != nullptr) return nullptr;
        return begin_render_pass(preserve_contents, clear_depth,
                                 depth_clear_value, color_targets);
    }

    /// Colour attachment draws / StretchRect should target. For an MSAA
    /// swap chain this is the multisample texture, not the 1x resolve.
    /// Lifetime is the swap chain. Default is no distinct colour target.
    [[nodiscard]] virtual BackendTexture2D* color_target() noexcept {
        return nullptr;
    }

    /// The depth-stencil attachment of begin_render_pass, as a texture other
    /// passes can attach and clear (multisampled when the colour target is).
    /// Lifetime is the swap chain. Null when the chain has no depth.
    [[nodiscard]] virtual BackendTexture2D* depth_target() noexcept {
        return nullptr;
    }
};

} // namespace vitreo::graphics
