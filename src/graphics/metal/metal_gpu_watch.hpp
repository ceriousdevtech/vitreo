#pragma once

/// @file metal_gpu_watch.hpp
/// @brief Name the GPU work that never finishes, before the Mac freezes.
///
/// A command buffer that runs forever -- a shader stuck in a loop -- pins the
/// GPU at 100%. WindowServer then cannot composite, the display stops, and
/// the whole machine looks frozen; killing the guest does not stop work the
/// GPU already accepted. One guest did this repeatedly with memory to
/// spare, and nothing in any log said which work it was.
///
/// Every command buffer the recorder commits is registered here with a
/// summary of what it holds (pipeline labels in encode order, render
/// passes). A watchdog thread reports the OLDEST unfinished one once it is
/// 2 s old -- the GPU retires a queue in order, so that is the stuck one --
/// and exits the process at 4 s so it stops queueing more work behind it.
/// VITREO_GPU_WATCHDOG=0 disables it.

#include <vitreo/common.hpp>

#include <string>
#include <vector>

namespace vitreo::graphics::gpu_watch {

[[nodiscard]] bool enabled() noexcept;

/// What a command buffer holds, in the order it was encoded: thousands of
/// notes a frame, read only when one hangs or fails. So a note keeps the
/// pipeline or the pass size it was given, and str() puts them into words.
/// An immediate repeat is one note, and the number of notes is bounded.
class Summary {
public:
    Summary() = default;
    explicit Summary(const char* text) { note(text); }
    ~Summary() { clear(); }
    Summary(Summary&& other) noexcept;
    Summary& operator=(Summary&& other) noexcept;
    Summary(const Summary&) = delete;
    Summary& operator=(const Summary&) = delete;

    /// A render pass of this size; @p attachments: whether it has any.
    void pass(usize width, usize height, bool attachments);
    /// An id<MTLRenderPipelineState> or id<MTLComputePipelineState>, reported
    /// by its label. Retained: the report may come after the pipeline is gone.
    void pipeline(void* state);
    /// Anything else; null and "" are left out.
    void note(const char* text);

    [[nodiscard]] bool empty() const noexcept { return m_notes.empty(); }
    [[nodiscard]] std::string str() const;

private:
    enum class Kind : u8 { Pass, EmptyPass, Pipeline, Text };
    struct Note {
        u64 value;  ///< width << 32 | height, the pipeline, or an index of m_texts
        Kind kind;
        bool operator==(const Note&) const = default;
    };
    [[nodiscard]] bool add(Note note);
    void clear() noexcept;

    std::vector<Note> m_notes;
    std::vector<std::string> m_texts;
};

/// An encodeWaitForEvent recorded into a command buffer. A buffer blocked on
/// one stays MTLCommandBufferStatusCommitted (measured: a buffer queued
/// behind a long kernel is Scheduled; only an unsatisfied event wait keeps
/// it at Committed), so the watchdog names the event and the value it is
/// waiting for next to the event's current value.
struct EventWait {
    void* event{nullptr};  // id<MTLEvent> / id<MTLSharedEvent>, retained by track
    u64 value{0};
};

/// Explicitly enqueue a command buffer and timestamp it if the timeline is on.
void enqueue(void* command_buffer);

/// Register and commit @p command_buffer (an id<MTLCommandBuffer>).
void track_and_commit(void* command_buffer, Summary summary,
                      std::vector<EventWait> waits);

/// How many command buffers track_and_commit() has committed.
[[nodiscard]] u64 commits() noexcept;

/// Report @p command_buffer's GPU interval to graphics::note_gpu_interval
/// (the performance overlay) when it completes, if a reader wants it now.
/// track_and_commit() does this itself; a command buffer committed
/// independently can call it directly.
void time_busy(void* command_buffer);

}  // namespace vitreo::graphics::gpu_watch
