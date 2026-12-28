// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file metal_frame_pacer.hpp
/// @brief Shows a swap chain's frames at the display's refreshes, and between
///        two of them the picture made from both.
///
/// It stands behind the presenter while the user has frame generation on;
/// graphics/common/frame_generation.hpp decides what is shown when. The
/// thread that encodes the program's work copies each frame into a texture of
/// the pacer's. Once the GPU has finished it, the picture that goes before it
/// is made on a queue of the pacer's own, and a refresh of the display takes
/// what is due. No thread and no GPU queue of the program waits for that,
/// except where the program asked to be held by the display.

#include <vitreo/common.hpp>

#include <functional>
#include <memory>

namespace vitreo::graphics {

/// What pictures are shown on: a layer and its display, or a test's own.
class PictureScreen {
public:
    struct Refresh {
        double at = 0.0;        ///< now, on the screen's clock
        double interval = 0.0;  ///< seconds between two refreshes; 0: unknown
    };
    struct Target {
        void* texture = nullptr;   ///< id<MTLTexture> the picture goes into
        void* drawable = nullptr;  ///< id<MTLDrawable> to present with it, if any
    };
    virtual ~PictureScreen() = default;
    /// Call @p show at each refresh, from a thread of the screen's own.
    virtual void start(std::function<void(const Refresh&)> show) = 0;
    /// Where the picture of this refresh goes: for `show`, once it has one,
    /// and good until it returns. Without a texture the display takes none.
    [[nodiscard]] virtual Target target() = 0;
    /// No call is running when this returns, and none follows.
    virtual void stop() = 0;
    [[nodiscard]] virtual double refreshes_per_second() const = 0;
    /// The screen's clock when the host's, in seconds, shows @p host.
    [[nodiscard]] virtual double clock(double host) const { return host; }
};

/// The display that the view of @p layer (a CAMetalLayer*) is on. While it is
/// started, nobody else may ask the layer for drawables, and the layer must
/// not wait for the display itself: pictures would come at uneven steps. Main
/// thread only. Null where macOS has no display link for a view (before 14).
[[nodiscard]] std::unique_ptr<PictureScreen> make_layer_screen(void* layer,
                                                               double refreshes_per_second);

class MetalFramePacer : public std::enable_shared_from_this<MetalFramePacer> {
public:
    /// Compiles the GPU programs for frames of @p pixel_format (an
    /// MTLPixelFormat) on @p device: a tenth of a second and more, not for a
    /// thread a frame waits for. Null when they cannot run there.
    [[nodiscard]] static std::shared_ptr<MetalFramePacer> create(
        void* device, u32 pixel_format, std::unique_ptr<PictureScreen> screen);
    /// Whether frames of @p pixel_format can have pictures between them.
    [[nodiscard]] static bool handles(u32 pixel_format) noexcept;
    ~MetalFramePacer();
    MetalFramePacer(const MetalFramePacer&) = delete;
    MetalFramePacer& operator=(const MetalFramePacer&) = delete;

    void start();
    /// Shows nothing more and holds nobody. Not from the screen's thread.
    void stop();

    /// A texture (id<MTLTexture>) for the program's next frame, to be written
    /// by one command buffer. While the display has not shown the frames
    /// before, a frame with @p sync_interval > 0 waits here for a texture; one
    /// with 0 waits for the GPU at most. @p shader_writes: a program of the GPU
    /// writes it, not a copy. Null: this frame is not to be shown.
    [[nodiscard]] void* claim(u32 width, u32 height, u32 sync_interval, bool shader_writes);
    /// The claimed texture holds the frame once @p command_buffer, which is
    /// not committed yet, has completed.
    void submit(void* command_buffer);

    /// Textures it holds now, for frames and for generated pictures.
    [[nodiscard]] usize textures() const;

private:
    MetalFramePacer();
    struct State;
    struct Held;
    void frame_finished(const std::shared_ptr<Held>& later, double ended, bool completed);
    /// By value: the block that runs when the GPU is done keeps copies, and
    /// of a reference it would keep a pointer to what is gone by then.
    void make(std::shared_ptr<Held> earlier, std::shared_ptr<Held> later, std::shared_ptr<Held> picture);
    void refresh(const PictureScreen::Refresh& now);
    std::unique_ptr<State> m_state;
};

}  // namespace vitreo::graphics
