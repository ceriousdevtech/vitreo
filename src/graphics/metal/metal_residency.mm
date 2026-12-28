// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_residency.mm
/// @brief MetalResidency (metal_residency.hpp).

#include "graphics/metal/metal_residency.hpp"

#include "graphics/common/frame_profile.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#import <Metal/Metal.h>

#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace vitreo::graphics {

namespace {

/// The allocation that holds @p resource's storage (metal_residency.hpp).
void* root_allocation(void* resource) {
    id object = (__bridge id)resource;
    if ([object respondsToSelector:@selector(parentTexture)]) {
        id<MTLTexture> texture = (id<MTLTexture>)object;
        while (texture.parentTexture != nil) texture = texture.parentTexture;
        if (texture.buffer != nil) {
            id<MTLBuffer> buffer = texture.buffer;
            return buffer.heap != nil ? (__bridge void*)buffer.heap
                                      : (__bridge void*)buffer;
        }
        return texture.heap != nil ? (__bridge void*)texture.heap
                                   : (__bridge void*)texture;
    }
    if ([object respondsToSelector:@selector(heap)]) {
        id<MTLResource> placed = (id<MTLResource>)object;
        if (placed.heap != nil) return (__bridge void*)placed.heap;
    }
    return resource;
}

}  // namespace

struct MetalResidency::State {
    std::mutex mutex;
    struct Use {
        u32 count{0};
        void* root{nullptr};
    };
    /// Table slots naming each resource, and its root. An entry whose count
    /// fell to 0 stays (slots are rewritten constantly, and a node per
    /// reuse would cost an allocation); its root is looked up again when it
    /// is used again, since the address may then be another object's.
    std::unordered_map<void*, Use> uses;
    usize idle_uses{0};
    struct Root {
        u32 count{0};       ///< resources in use under this root
        bool in_set{false}; ///< in the set, and retained for it
        bool queued{false}; ///< on `removed` or a completion's list
    };
    std::unordered_map<void*, Root> roots;
    /// Roots whose last use ended since the last commit.
    std::vector<void*> removed;
    /// The second queue, and the roots only its work up to a generation may
    /// still use.
    void* second_queue{nullptr};
    std::vector<std::pair<u64, std::vector<void*>>> awaiting_second;
};

MetalResidency& MetalResidency::instance() {
    static MetalResidency residency;
    return residency;
}

MetalResidency::MetalResidency() {
    @autoreleasepool {
        id<MTLDevice> device =
            (__bridge id<MTLDevice>)MetalDevice::instance().device_ptr();
        id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)
                                        MetalDevice::instance().command_queue_ptr();
        if (device == nil || queue == nil) return;
        if (@available(macOS 15.0, *)) {
            if (![device respondsToSelector:@selector(newResidencySetWithDescriptor:error:)] ||
                ![queue respondsToSelector:@selector(addResidencySet:)]) {
                return;
            }
            MTLResidencySetDescriptor* desc = [MTLResidencySetDescriptor new];
            desc.label = @"vitreo explicit-ordering tables";
            NSError* error = nil;
            id<MTLResidencySet> set =
                [device newResidencySetWithDescriptor:desc error:&error];
            if (set == nil) return;
            [queue addResidencySet:set];
            m_state = new State();
            m_state->uses.reserve(1u << 16);
            m_state->roots.reserve(1u << 14);
            m_set = (__bridge_retained void*)set;
        }
    }
}

// m_set is non-null only where the constructor found residency sets
// (macOS 15), so the calls below need no availability check of their own:
// one per slot write showed in the replay profile.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
#pragma clang diagnostic ignored "-Wunguarded-availability"

void MetalResidency::change(void* before, void* after) {
    if (m_set == nullptr || before == after) return;
    const SlotChange change{before, after};
    change_slots({&change, 1u}, false);
}

void MetalResidency::change_many(std::span<const SlotChange> changes) {
    if (m_set == nullptr || changes.empty()) return;
    change_slots(changes, true);
}

void MetalResidency::change_slots(std::span<const SlotChange> changes, bool batch) {
    namespace fp = frame_profile;
    const bool profile = fp::WindowResolveScope::active();
    if (profile) [[unlikely]] {
        if (batch) {
            fp::add(fp::Counter::WindowResidencyBatchCalls);
            fp::add(fp::Counter::WindowResidencyBatchSlots, changes.size());
        } else {
            fp::add(fp::Counter::WindowResidencyScalarCalls);
        }
    }
    struct ResidencyTimer {
        fp::Time time;
        u64 start;
        ~ResidencyTimer() {
            if (start == 0) return;
            const u64 elapsed = fp::now_ns() - start;
            fp::add(time, elapsed);
            fp::WindowResolveScope::add_residency_ns(elapsed);
        }
    } residency{batch ? fp::Time::WindowResidencyBatch : fp::Time::WindowResidencyScalar,
                profile ? fp::now_ns() : 0};
    State& state = *m_state;
    std::lock_guard<std::mutex> lock(state.mutex);
    id<MTLResidencySet> set = (__bridge id<MTLResidencySet>)m_set;
    bool added = false;
    for (const auto& [before, after] : changes) {
        if (before == after) continue;
        if (after != nullptr) {
            State::Use& use = state.uses[after];
            if (use.count++ == 0) {
                if (use.root != nullptr) --state.idle_uses;
                use.root = root_allocation(after);
                State::Root& root = state.roots[use.root];
                if (root.count++ == 0 && !root.in_set) {
                    // Retained while in the set.
                    CFRetain(use.root);
                    root.in_set = true;
                    [set addAllocation:(__bridge id<MTLAllocation>)use.root];
                    added = true;
                }
            }
        }
        if (before != nullptr) {
            const auto it = state.uses.find(before);
            if (it != state.uses.end() && it->second.count != 0 &&
                --it->second.count == 0) {
                ++state.idle_uses;
                const auto r = state.roots.find(it->second.root);
                if (r != state.roots.end() && r->second.count != 0 &&
                    --r->second.count == 0 && !r->second.queued) {
                    r->second.queued = true;
                    state.removed.push_back(r->first);
                }
            }
        }
    }
    if (added) [set commit];
    // Idle entries outnumber live ones: drop them.
    if (state.idle_uses > (1u << 16) && state.idle_uses * 2u > state.uses.size()) {
        for (auto it = state.uses.begin(); it != state.uses.end();) {
            it = it->second.count == 0 ? state.uses.erase(it) : std::next(it);
        }
        state.idle_uses = 0;
    }
}

bool MetalResidency::has_pending_removals() const {
    if (m_set == nullptr) return false;
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return !m_state->removed.empty();
}

void MetalResidency::on_commit(void* command_buffer) {
    if (m_set == nullptr || command_buffer == nullptr) return;
    id<MTLCommandBuffer> buffer = (__bridge id<MTLCommandBuffer>)command_buffer;
    std::vector<void*> removed;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        if (m_state->removed.empty()) return;
        if (m_state->second_queue != nullptr &&
            (__bridge void*)buffer.commandQueue == m_state->second_queue) {
            return;
        }
        removed.swap(m_state->removed);
    }
    void* const set_handle = m_set;
    State* const state = m_state;
    // Taken after the roots: whatever the second queue was given that may use
    // them is at or before it.
    const u64 second = MetalSubmitQueue::instance().independent_generation();
    auto list = std::make_shared<std::vector<void*>>(std::move(removed));
    [buffer addCompletedHandler:^(id<MTLCommandBuffer>) {
        if (second != 0) {
            std::lock_guard<std::mutex> lock(state->mutex);
            // Marked complete before independent_completed() takes this lock:
            // one of the two sees the other.
            if (!MetalSubmitQueue::instance().independent_complete(second)) {
                state->awaiting_second.emplace_back(second, std::move(*list));
                return;
            }
        }
        remove_roots(*state, set_handle, *list);
    }];
}

void MetalResidency::remove_roots(State& state, void* set_handle, const std::vector<void*>& roots) {
    std::vector<void*> released;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        id<MTLResidencySet> set = (__bridge id<MTLResidencySet>)set_handle;
        for (void* root : roots) {
            const auto r = state.roots.find(root);
            if (r == state.roots.end()) continue;
            r->second.queued = false;
            // In use again since: it stays in the set.
            if (r->second.count != 0) continue;
            if (r->second.in_set) {
                [set removeAllocation:(__bridge id<MTLAllocation>)root];
                released.push_back(root);
            }
            state.roots.erase(r);
        }
        if (!released.empty()) [set commit];
    }
    for (void* root : released) CFRelease(root);
}

void MetalResidency::add_queue(void* command_queue) {
    if (m_set == nullptr) return;
    [(__bridge id<MTLCommandQueue>)command_queue addResidencySet:(__bridge id<MTLResidencySet>)m_set];
    std::lock_guard<std::mutex> lock(m_state->mutex);
    m_state->second_queue = command_queue;
}

void MetalResidency::independent_completed(u64 generation) {
    if (m_set == nullptr) return;
    std::vector<void*> roots;
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        std::erase_if(m_state->awaiting_second, [&](const auto& waiting) {
            if (waiting.first > generation) return false;
            roots.insert(roots.end(), waiting.second.begin(), waiting.second.end());
            return true;
        });
    }
    if (!roots.empty()) remove_roots(*m_state, m_set, roots);
}

#pragma clang diagnostic pop

void MetalDevice::ordering_barrier_fragment() {
    MetalSubmitQueue::instance().record_ordering_barrier(true);
}

void MetalDevice::stage_barrier(u32 before, u32 after) {
    MetalSubmitQueue::instance().record_stage_barrier(before, after);
}

void MetalDevice::ordering_barrier() {
    MetalSubmitQueue::instance().record_ordering_barrier();
}

}  // namespace vitreo::graphics
