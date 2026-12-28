// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_swapchain.hpp
/// @brief CAMetalLayer-based swapchain for window presentation

#include <vitreo/common.hpp>
#include <vitreo/wait_trace.hpp>
#include "graphics/metal/metal_direct_display.hpp"
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <vector>

namespace vitreo::graphics {

struct BackendCompositionLayerDesc;
class MetalFramePacer;
class PictureScreen;

struct SwapchainDesc {
    void* ns_view = nullptr;     // NSView* to attach CAMetalLayer to
    void* device = nullptr;      // id<MTLDevice>
    u32 width = 0;
    u32 height = 0;
    u32 pixel_format = 80;       // MTLPixelFormatBGRA8Unorm = 80
    u32 buffer_count = 3;
    bool vsync = true;
    bool framebuffer_only = true;
    /// False for DXGI_ALPHA_MODE_PREMULTIPLIED / STRAIGHT composition.
    bool opaque = true;
    /// One composition layer on a shared view: create must not remove
    /// sibling CAMetalLayers owned by other swapchains. False removes
    /// leftover CAMetalLayers (window flip-model reset).
    bool preserve_sibling_metal_layers = false;
};

/// True when a CAMetalLayer accepts @p pixel_format (an MTLPixelFormat); a
/// layer assigned any other format throws and aborts the process.
[[nodiscard]] bool metal_layer_supports_pixel_format(u32 pixel_format);

class MetalSwapchain {
public:
    explicit MetalSwapchain(const SwapchainDesc& desc);
    ~MetalSwapchain();

    /// Recompute the layer's aspect-fit frame from the host view bounds.
    /// Safe from any thread: the first successful fit (and a guest-mode
    /// resize) waits for AppKit. Later calls do not; a window resize is
    /// applied asynchronously so D3D9 Present cannot stall the guest.
    void update_layer_frame();

    /// Acquire the next drawable. Returns id<CAMetalDrawable> as void*.
    /// Safe to call off the main thread (does not touch view geometry). On the
    /// main thread this must not block inside nextDrawable: D3D9 Present runs
    /// on the AppKit thread, and a 1s drawable wait starves the guest load.
    /// Main-thread callers start acquire on a side queue. Learn D3DPRESENT:
    /// INTERVAL_IMMEDIATE must not wait for refresh -- drain pending sources
    /// and skip the frame (nullptr) if no drawable is ready. INTERVAL_ONE
    /// may wait up to one refresh for the recycle.
    void* next_drawable();

    /// Kick off an asynchronous `nextDrawable` unless one is already in
    /// flight. Called at PRESENT time so the drawable for frame N+1 is being
    /// recycled while the guest renders it, rather than being requested only
    /// when the guest arrives and finding nothing ready.
    void start_drawable_acquire();

    /// Keep a completed frame until a drawable exists, then blit `src` to it.
    /// `src` is retained until that blit is committed. `held` is set while the
    /// blit owns the texture and cleared once the command buffer is committed.
    /// Returns false when two blits are already waiting: the caller waits
    /// (`wait_for_blit_slot`) and retries. The encode worker does not park
    /// inside nextDrawable.
    /// A waiting frame of an immediate present (interval 0) is replaced by
    /// the newer frame, so such presents never wait for the display.
    /// @p queue is the id<MTLCommandQueue> that wrote `src`: the blit is
    /// committed to it, behind that write.
    bool enqueue_layer_blit(void* src, u32 width, u32 height, u32 sync_interval,
                            u8* held, void* queue);
    /// Make the texture @p held stands for writable for a newer frame:
    /// waiting immediate frames give way, a synchronized one is waited for.
    void claim_staging(u8* held);
    void wait_for_blit_slot();

    /// Off-guest present thread: block in `nextDrawable` until CA has one.
    /// Must not run on the AppKit thread (that starves drawable recycle).
    void* next_drawable_blocking();

    /// Async layer refit only. Safe from the present thread, which must not
    /// dispatch_sync to main (the guest is often that thread).
    void request_layer_refit();

    /// Present the current drawable on the given command buffer.
    /// cmd_buf is id<MTLCommandBuffer>. A vsynced frame stays on screen for
    /// at least @p sync_interval refresh periods (DXGI SyncInterval 1..4).
    void present(void* cmd_buf, u32 sync_interval = 1);

    /// What shows this chain's frames instead of present() while the user has
    /// frame generation on (metal_frame_pacer.hpp); frames are then handed to
    /// it, and nobody asks the layer for drawables. Null while it is off or
    /// gets ready, and for content it does not handle: extended colours, a
    /// composition or placed layer, frames in another format than the layer's
    /// (@p pixel_format). For the thread that encodes presents.
    [[nodiscard]] std::shared_ptr<MetalFramePacer> frame_pacer(u32 pixel_format);
    /// A frame of the program's goes to the display: count it.
    void note_frame(u32 width, u32 height);

    /// Tag the layer's content (BackendColorSpace numbering) and switch
    /// extended-dynamic-range on for the linear / PQ spaces.
    void set_color_space(u32 space);
    /// DXGI_HDR_METADATA_HDR10 bytes (28) as the layer's EDR metadata;
    /// anything else clears it.
    void set_hdr10_metadata(const std::vector<u8>& hdr10);
    /// Colour of the host view area the image does not cover.
    void set_background_color(float r, float g, float b, float a);

    /// A windowed blit present: the drawable becomes @p src_width x
    /// @p src_height and the layer covers the client rectangle
    /// (@p x, @p y, @p width, @p height) of a client area of
    /// @p client_width x @p client_height mapped onto the host view's
    /// bounds. The host plate turns transparent so the view outside the
    /// rectangle shows what lies beneath it. Applied on the main thread
    /// before returning when it changed.
    void set_placement(u32 src_width, u32 src_height, i32 x, i32 y, u32 width,
                       u32 height, u32 client_width, u32 client_height);
    /// Back to the whole drawable aspect-fitted into the view.
    void clear_placement();

    /// Resize the drawable surface.
    void resize(u32 width, u32 height);
    void set_vsync(bool enabled);
    [[nodiscard]] bool configure_composition_layer(
        const BackendCompositionLayerDesc& desc);

    u32 width() const  { return m_width; }
    u32 height() const { return m_height; }
    u32 pixel_format() const { return m_pixel_format; }
    bool valid() const { return m_layer != nullptr; }

    MetalSwapchain(const MetalSwapchain&) = delete;
    MetalSwapchain& operator=(const MetalSwapchain&) = delete;

private:
    void* m_layer = nullptr;     // CAMetalLayer*
    void* m_current_drawable = nullptr; // id<CAMetalDrawable>
    void* m_acquire_queue = nullptr;    // dispatch_queue_t
    void* m_pending_drawable = nullptr; // id<CAMetalDrawable>, side-queue result
    struct LayerBlit {
        void* src{nullptr};
        u32 width{0};
        u32 height{0};
        u32 sync_interval{0};
        u8* held{nullptr};
        void* queue{nullptr};
    };
    std::vector<LayerBlit> m_blits;
    /// Take the waiting immediate frames out of m_blits (m_drawable_mu held);
    /// the caller releases them without the lock.
    [[nodiscard]] std::vector<LayerBlit> take_immediate_blits_locked();
    static void release_blits(const std::vector<LayerBlit>& blits);
    std::mutex m_drawable_mu;
    diagnostics::wait_trace::Condition<std::condition_variable> m_drawable_cv{
        diagnostics::wait_trace::Kind::Drawable};
    bool m_acquire_in_flight = false;
    /// Set (under m_drawable_mu) when the destructor starts: no acquire is
    /// enqueued after it, so the destructor's drain of m_acquire_queue
    /// waits for every block that names this object.
    bool m_closing = false;
    /// The layer is the pacer's: no acquire is started (m_drawable_mu).
    std::atomic<bool> m_paced{false};
    /// Written by the thread that encodes presents, under the mutex; the
    /// destructor reads it there and lets no other one be put in its place.
    std::shared_ptr<MetalFramePacer> m_pacer;
    std::mutex m_pacer_mu;
    bool m_pacer_closed = false;
    struct PacerInTheMaking {
        std::atomic<bool> done{false};
        std::unique_ptr<PictureScreen> screen;
        std::shared_ptr<MetalFramePacer> pacer;  ///< null: it cannot run here
    };
    std::shared_ptr<PacerInTheMaking> m_next_pacer;
    void stop_pacing();
    /// The layer waits for the display when the guest asked for that, but not
    /// while it is the pacer's, which presents at the refreshes itself.
    /// Applied on the main thread, later.
    void apply_display_sync();
    /// CALayer* under the paced layer of a window, main thread only: it moves
    /// at every refresh, unseen, and so keeps macOS composing at even steps.
    void* m_heartbeat = nullptr;
    void update_heartbeat_on_main();
    std::atomic<bool> m_standard_colors{true};
    const bool m_opaque;
    std::atomic<bool> m_vsync = true;
    u32 m_width = 0;
    u32 m_height = 0;
    u32 m_pixel_format = 80;
    bool m_composition_mode = false;
    /// set_placement state (main-thread geometry reads it).
    struct Placement {
        bool active{false};
        u32 src_width{0};
        u32 src_height{0};
        i32 x{0};
        i32 y{0};
        u32 width{0};
        u32 height{0};
        u32 client_width{0};
        u32 client_height{0};
        bool operator==(const Placement&) const = default;
    };
    Placement m_placement;
    std::mutex m_placement_mu;
    [[nodiscard]] Placement placement() {
        std::lock_guard<std::mutex> lock(m_placement_mu);
        return m_placement;
    }
    std::atomic<bool> m_layer_frame_ready{false};
    std::atomic<bool> m_layer_refit_queued{false};
    std::atomic<u32> m_fitted_guest_w{0};
    std::atomic<u32> m_fitted_guest_h{0};
    std::atomic<u64> m_last_async_refit_ns{0};
    /// The swapchain an asynchronous layer refit runs against: the
    /// destructor clears it, under its mutex, so a refit still queued on the
    /// main queue when the swapchain is destroyed does nothing.
    struct RefitTarget {
        std::mutex mutex;
        MetalSwapchain* swapchain{nullptr};
    };
    std::shared_ptr<RefitTarget> m_refit_target{std::make_shared<RefitTarget>()};

    void apply_layer_frame_on_main();
    void apply_layer_frame_on_main_impl();
    /// What direct-to-display cleared above this layer (main thread).
    DirectDisplayTree m_direct_display;
    void note_acquired_drawable(void* drawable);
    void pump_blits();
    void commit_layer_blit(void* drawable, LayerBlit blit);
    /// present() on an explicit drawable, which the caller keeps owning.
    /// A layer blit presents its own drawable through this, so it never
    /// touches m_current_drawable, which belongs to the guest's present
    /// thread (next_drawable / present).
    void present_drawable(void* drawable, void* cmd_buf, u32 sync_interval);
    /// Held across a blit's dequeue and commit, so two threads pumping
    /// (the guest's enqueue and the acquire queue's completion) present
    /// the queued frames in order.
    std::mutex m_blit_commit_mu;
    void abandon_blits();
    void queue_async_layer_refit();
};

} // namespace vitreo::graphics
