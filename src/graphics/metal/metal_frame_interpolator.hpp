// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file metal_frame_interpolator.hpp
/// @brief Makes the picture half way between two finished frames, on the GPU.
///
/// The frames are all it knows: motion is measured from their luminance, the
/// programs are in metal_frame_interpolator_msl.hpp. It has no opinion on
/// when a picture is wanted or shown; that is metal_frame_pacer.hpp's.

#include <vitreo/common.hpp>

#include <memory>

namespace vitreo::graphics {

class MetalFrameInterpolator {
public:
    /// Pictures whose findings may be outstanding at a time.
    static constexpr u32 kSlots = 4;

    /// What the GPU found out about a pair of frames.
    struct Findings {
        u32 cells = 0;      ///< cells of 8x8 pixels in a frame
        u32 changed = 0;    ///< half-size pixels that differ between the two
        u32 unmatched = 0;  ///< cells of both frames without a partner
        u32 busy = 0;       ///< cells of the picture one motion does not explain
        bool made = false;  ///< there is a picture
        /// The frames do not differ: there is nothing between them.
        [[nodiscard]] bool identical() const noexcept { return changed == 0; }
        /// The frames show different scenes.
        [[nodiscard]] bool cut() const noexcept {
            return u64{unmatched} * 10 > u64{cells} * 2 * 7;
        }
    };

    /// Compile the GPU programs for @p device (an id<MTLDevice>) and pictures
    /// of @p pixel_format (an MTLPixelFormat). Takes tens to hundreds of
    /// milliseconds: not for a thread a frame waits for. Null when the device
    /// cannot run them.
    [[nodiscard]] static std::unique_ptr<MetalFrameInterpolator> create(void* device,
                                                                        u32 pixel_format);
    ~MetalFrameInterpolator();
    MetalFrameInterpolator(const MetalFrameInterpolator&) = delete;
    MetalFrameInterpolator& operator=(const MetalFrameInterpolator&) = delete;

    /// Get ready for frames of this size; false when there is no memory or
    /// the size is not one it handles. The next pair starts afresh. No
    /// command buffer encoded before may still be running.
    [[nodiscard]] bool resize(u32 width, u32 height);
    /// Whether it is ready for frames of this size.
    [[nodiscard]] bool is_for(u32 width, u32 height) const noexcept;

    /// Encode into @p command_buffer the picture between @p earlier and
    /// @p later (id<MTLTexture>s of the size given to resize, for programs to
    /// read) to the render target @p out. @p follows: @p earlier was @p later
    /// of the pair encoded last, so its luminance is there already. The
    /// findings go to @p slot. All command buffers go to one queue.
    void encode(void* command_buffer, void* earlier, void* later, void* out,
                bool follows, u32 slot);

    /// The findings of the picture encoded with @p slot, once its command
    /// buffer has completed.
    [[nodiscard]] Findings findings(u32 slot) const noexcept;

    /// Whether frames of this size are big enough to look for motion in.
    [[nodiscard]] static bool handles(u32 width, u32 height) noexcept {
        return width >= 320 && height >= 200 && width <= 8192 && height <= 8192;
    }

private:
    MetalFrameInterpolator();
    struct State;
    std::unique_ptr<State> m_state;
};

}  // namespace vitreo::graphics
