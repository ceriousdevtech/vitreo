// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_residency.hpp
/// @brief One residency set, attached to the device's command queue, that
/// holds what explicit-ordering descriptor tables name.
///
/// Apple ("Simplifying GPU resource management with residency sets"): a
/// resource a shader reaches only through an argument buffer must be made
/// resident, by useResource on each encoder or by a residency set attached
/// to the command buffer or queue; the set needs no per-encoder call.
/// Residency sets do not track hazards (MTLResidencySet: "account for
/// hazards with MTLFence and MTLEvent"), so a frontend whose tables rely on
/// this set orders its work itself (BackendDescriptorTableDesc::
/// explicit_ordering, GraphicsBackendDevice::ordering_barrier).
///
/// The set holds root allocations: a texture view's parent texture, the
/// buffer under a buffer texture, the heap anything placed lives in (Apple:
/// an allocation from a heap makes the whole heap resident). The
/// documentation does not say whether the set retains what it holds, nor
/// whether a removal is safe while committed work still reads the
/// allocation: so a root is retained while in the set, and its removal
/// waits for the next command buffer committed after it to complete (the
/// queue completes in order, so every earlier use has finished).

#include <vitreo/common.hpp>
#include <span>

namespace vitreo::graphics {

class MetalResidency {
public:
    static MetalResidency& instance();

    /// The set exists (macOS 15 residency sets) and is attached to the
    /// device's command queue.
    [[nodiscard]] bool available() const noexcept { return m_set != nullptr; }

    /// A table slot stopped naming @p before and names @p after (either
    /// null). A resource's first use adds its root allocation, committed
    /// before this returns, so a command buffer committed afterwards sees it
    /// resident; the last use of every resource of a root queues the root's
    /// removal (on_commit).
    void change(void* before, void* after);
    struct SlotChange {
        void* before;
        void* after;
    };
    /// The caller keeps both resources in every change alive through the
    /// call. Apply the changes in order and commit new allocations once.
    void change_many(std::span<const SlotChange> changes);

    /// Before @p command_buffer (an id<MTLCommandBuffer>) commits: the
    /// removals queued so far are applied once it completes.
    void on_commit(void* command_buffer);
    /// Attach the set to a second command queue. Its command buffers take no
    /// removals (on_commit): a removal waits for the first queue's work, then
    /// for what the second had been given by then (independent_completed).
    void add_queue(void* command_queue);
    /// The second queue's work up to @p generation has completed
    /// (MetalSubmitQueue::independent_complete).
    void independent_completed(u64 generation);
    /// An otherwise empty submission still needs a GPU completion to retire these.
    [[nodiscard]] bool has_pending_removals() const;

private:
    MetalResidency();
    void change_slots(std::span<const SlotChange> changes, bool batch);
    struct State;
    static void remove_roots(State& state, void* set, const std::vector<void*>& roots);
    State* m_state{nullptr};
    void* m_set{nullptr};  ///< id<MTLResidencySet>, retained
};

}  // namespace vitreo::graphics
