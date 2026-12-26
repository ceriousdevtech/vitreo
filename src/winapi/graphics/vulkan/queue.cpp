// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"
#include "winapi/graphics/vulkan/refusal_log.hpp"

#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/common/frame_thread.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"
#include "winapi/graphics/vulkan/vulkan_switches.hpp"
#include "winapi/graphics/vulkan/warn_once.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <shared_mutex>
#include <set>
#include <unordered_set>

/// @file queue.cpp
/// @brief Queue submission, idle waits and timeline semaphores.
///
/// Contract: Vulkan spec "Queue Submission" (vkQueueSubmit, VkSubmitInfo with
/// VkTimelineSemaphoreSubmitInfo and VkDeviceGroupSubmitInfo), "Semaphores"
/// (binary and timeline: vkCreateSemaphore with VkSemaphoreTypeCreateInfo,
/// vkGetSemaphoreCounterValue, vkWaitSemaphores, vkSignalSemaphore),
/// vkQueueWaitIdle and vkDeviceWaitIdle.
///
/// vkQueueSubmit validates on the caller's thread and queues the work. A
/// worker thread hands submissions and presents to the backend in order: it
/// waits for each batch's timeline values (a host vkSignalSemaphore, or an
/// earlier submission once it retires, may provide them), submits the command
/// lists and moves on without waiting for the GPU. A retire thread waits for each operation's GPU completion in the same
/// order and retires it -- device-side event and query work, semaphore
/// signals, the fence, command-buffer states, presented images -- so the CPU
/// records the next frame while the GPU runs this one. A command buffer
/// split by vkCmdCopyQueryPoolResults still runs alone, segment by segment.
/// Binary semaphores are validated against the state the queued work will
/// leave (SemaphoreState::pending); waits on them need no blocking, since a
/// single queue runs their signals first.

namespace vitreo::winapi::inline vulkan {
namespace {
namespace l = vulkan_instance_layout;
using vulkan_args::read_handle64;
namespace trace = ::vitreo::diagnostics::wait_trace;
/// the rule a refused vkQueueSubmit broke, by source line
/// (once per line); the caller otherwise sees only VK_ERROR_VALIDATION_FAILED_EXT.
void submit_refused(int line) {
    static std::mutex mutex;
    static std::set<int> reported;
    std::lock_guard lock(mutex);
    if (reported.insert(line).second) std::fprintf(stderr, "[vulkan] vkQueueSubmit refused by queue.cpp:%d\n", line);
}

} // namespace

void VulkanManager::wait_queue_submitted(std::unique_lock<StateMutex>& lock) {
    m_fence_changed.wait(lock, [this] { return m_queue_submitted == m_queue_enqueued; });
}

std::shared_ptr<::vitreo::graphics::BackendCommandList>
VulkanManager::linear_shadow_copies(const CommandBufferState_& state, bool to_image, bool& ok) {
    ok = true;
    if (!m_linear_shadow_used) return nullptr;
    std::vector<u64> used;
    const auto note = [&](u64 handle) {
        const auto image = m_images.find(handle);
        if (image != m_images.end() && image->second.linear_shadow && image->second.bound &&
            std::ranges::find(used, handle) == used.end()) used.push_back(handle);
    };
    for (const auto& use : state.recording->images) note(use.image);
    for (const auto& use : state.recording->sets) {
        if (use.set->handle() != use.handle || !use.set->linear_shadow) continue;
        for (const auto& descriptor : use.set->descriptors) {
            // Of the descriptors that name no image, no handle is a view's.
            if (!descriptor.image_view) continue;
            if (const auto view = m_image_views.find(descriptor.image_view); view != m_image_views.end()) {
                note(view->second.image);
            }
        }
    }
    if (used.empty()) return nullptr;
    auto list = m_backend->create_command_list();
    if (!list) {
        ok = false;
        return nullptr;
    }
    {
        ::vitreo::graphics::BackendCommandListCapture capture(list.get());
        if (!capture.active()) {
            ok = false;
            return nullptr;
        }
        // The application's barriers do not know of these copies.
        m_backend->stage_barrier(::vitreo::graphics::GraphicsBackendDevice::kStagesAll, ::vitreo::graphics::GraphicsBackendDevice::kStagesAll);
        for (const u64 handle : used) {
            const auto& image = m_images.at(handle);
            const auto memory = m_allocations.find(image.bound_memory);
            if (memory == m_allocations.end() || !memory->second.heap || !memory->second.heap->buffer()) {
                ok = false;
                return nullptr;
            }
            auto* storage = memory->second.heap->buffer();
            for (u32 level = 0; level < image.mip_levels && level < image.linear_levels.size(); ++level) {
                const auto& at = image.linear_levels[level];
                const u32 w = std::max(1u, image.width >> level), h = std::max(1u, image.height >> level);
                const u64 base = image.bound_offset + at.offset;
                if (image.image_type == vulkan_instance_layout::image_type_3d) {
                    const u32 d = std::max(1u, image.depth >> level);
                    ok = image.texture3d &&
                         m_backend->copy_texture_3d_buffer_region(image.texture3d.get(), level, 0, 0, 0, w, h, d,
                                                                  storage, base, at.row_pitch, at.depth_pitch,
                                                                  to_image);
                } else {
                    for (u32 layer = 0; ok && layer < image.array_layers; ++layer) {
                        ok = image.texture &&
                             m_backend->copy_texture_buffer_region(image.texture.get(), level, layer, 0, 0, w, h,
                                                                   storage, base + u64{layer} * at.array_pitch,
                                                                   at.row_pitch, to_image);
                    }
                }
                if (!ok) return nullptr;
            }
        }
        m_backend->stage_barrier(::vitreo::graphics::GraphicsBackendDevice::kStagesAll,
                                 ::vitreo::graphics::GraphicsBackendDevice::kStagesAll);
    }
    if (!list->close()) {
        ok = false;
        return nullptr;
    }
    return list;
}

namespace {

/// A submission reaches the backend in runs of this many command buffers, each
/// flushed: the backend translates and starts one run while this thread hands
/// over the next. A frame submitted as a hundred command buffers otherwise
/// starts only once the last of them has been handed over.
constexpr usize kCommandBuffersPerFlush = 16;

}  // namespace

void VulkanManager::queue_worker() {
    run_ahead_of_guest_threads("vitreo-vk-queue");
    QueueLock lock(m_queue_mutex.queue);
    for (;;) {
        {
            const trace::Reason why(trace::Kind::VkQueue, 1, reinterpret_cast<u64>(&m_queue_work));
            m_fence_changed.wait(lock, [this] { return m_queue_stop || !m_queue_work.empty(); });
        }
        if (m_queue_stop && m_queue_work.empty()) {
            m_queue_worker_done = true;
            m_fence_changed.notify_all();
            return;
        }
        QueueWork work = std::move(m_queue_work.front());
        m_queue_work.pop_front();
        // Timeline waits (wait-before-signal: a host signal may come later).
        // The signal of a submission already handed to the backend counts: the
        // backend runs the lists in queue order, so this work runs after it,
        // as after a binary semaphore's. Waiting until the host has seen the
        // signal left the GPU idle between the two.
        const auto in_flight = [this](u64 id, u64 value) {
            return std::ranges::any_of(m_in_flight, [&](const InFlight& item) {
                return item.success && !item.ops_use_gpu &&
                       std::ranges::any_of(item.work.timeline_signals, [&](const auto& signal) {
                           return signal.first == id && signal.second >= value;
                       });
            });
        };
        const auto satisfied = [&] {
            for (const auto& [id, value] : work.timeline_waits) {
                const auto s = m_semaphores.find(id);
                if (s != m_semaphores.end() && s->second.value < value && !in_flight(id, value)) return false;
            }
            return true;
        };
        {
            const trace::Reason why(trace::Kind::VkQueue, 3);
            m_fence_changed.wait(lock, [&] {
                const auto device = m_devices.find(work.device);
                return m_queue_stop || device == m_devices.end() || device->second.lost || satisfied();
            });
        }
        bool success = m_devices.contains(work.device) && !m_devices.at(work.device).lost && !m_queue_stop;
        if (!work.presented.empty()) {
            run_present(lock, std::move(work), success);
            continue;
        }
        // The lists go to the backend in queue order and the worker moves on:
        // the retirer waits for the GPU (Vulkan spec "Queue Submission":
        // vkQueueSubmit returns before the work executes, and the fence and
        // semaphores signal when it has completed).
        if (success && !work.lists.empty()) {
            if (!submit_lists(lock, work)) run_split_serially(lock, work, success);
        } else {
            push_in_flight(std::move(work), nullptr, success);
        }
    }
}

namespace {

/// Why the GPU waits for the host to write query results: each reason is
/// reported once, since a stop costs a program that copies its results every
/// frame a round trip through two threads.
bool report_result_stop(const char* reason) {
    vulkan_diag::note_once(std::string("vkCmdCopyQueryPoolResults: the GPU waits for the results, ") + reason);
    return true;
}

}  // namespace

bool VulkanManager::submit_lists(QueueLock& lock, QueueWork& work) {
    bool split = false, uses_gpu = false;
    for (const u64 id : work.commands) {
        const auto command = m_command_buffers.find(id);
        if (command == m_command_buffers.end()) continue;
        split |= !command->second.segments.empty();
        uses_gpu |= command->second.ops_use_gpu;
    }
    // An operation that needs the GPU itself would run behind the wait it is
    // meant to release.
    if (split && uses_gpu) return false;

    // What to submit, in order.
    struct Part {
        std::shared_ptr<::vitreo::graphics::BackendCommandList> list;
        /// A ONE_TIME_SUBMIT recording never runs again (it is invalid once it
        /// has completed): its operations move to the backend instead of being
        /// copied, every resource retained once more.
        bool once;
        /// The GPU waits before it until the host has run the completion
        /// operations of every command buffer before work.commands[command],
        /// and that one's first `ops_before`.
        bool stop;
        usize command;
        usize ops_before;
    };
    std::vector<Part> parts;
    parts.reserve(work.lists.size());
    usize stop_count = 0;
    std::erase_if(m_unwritten_results,
                  [this](const UnwrittenResults& results) { return results.operation <= m_queue_retired; });
    std::vector<UnwrittenResults> unwritten = m_unwritten_results;
    auto use = work.result_uses.cbegin();
    // `buffers_end`: the command buffer's uses up to there are the list's.
    const auto add = [&](std::shared_ptr<::vitreo::graphics::BackendCommandList> list, bool once, usize command,
                         usize ops_before, usize buffers_end) {
        const auto first = use;
        while (use != work.result_uses.cend() &&
               (use->command < command || (use->command == command && use->at < buffers_end))) ++use;
        const bool stop = std::ranges::any_of(unwritten, [&](const UnwrittenResults& results) {
            const ResultCopy& copy = results.copy;
            if (copy.replayed) return report_result_stop("which its command buffer may count again (SIMULTANEOUS_USE)");
            if (copy.into->reachable.is_set()) {
                return report_result_stop("whose buffer a descriptor, a device address or an image may reach");
            }
            return std::any_of(first, use, [&copy](const QueueWork::ResultUse& used) {
                return used.begin < copy.end && copy.begin < used.end;
            }) && report_result_stop("which a later command uses");
        });
        if (stop) {
            unwritten.clear();
            ++stop_count;
        }
        parts.push_back({std::move(list), once, stop, command, ops_before});
    };
    bool success = true;
    for (usize i = 0; success && i < work.lists.size(); ++i) {
        const auto found = m_command_buffers.find(work.commands[i]);
        if (found == m_command_buffers.end()) {
            add(work.lists[i], false, i, 0, 0);
            continue;
        }
        const CommandBufferState_& command = found->second;
        bool in_ok = true, out_ok = true;
        auto in = linear_shadow_copies(command, true, in_ok);
        auto out = linear_shadow_copies(command, false, out_ok);
        success = in_ok && out_ok;
        const bool once = (command.usage & l::command_one_time) != 0;
        const bool replayed = (command.usage & l::command_simultaneous) != 0;
        if (in) add(std::move(in), true, i, 0, 0);
        usize ops_before = 0;
        for (const auto& segment : command.segments) {
            add(segment.list, once, i, ops_before, segment.buffers_end);
            ops_before = segment.ops_end;
            unwritten.push_back({segment.copy, m_queue_submitted + 1});
            unwritten.back().copy.replayed |= replayed;
        }
        add(work.lists[i], once, i, ops_before, std::numeric_limits<usize>::max());
        if (out) add(std::move(out), true, i, command.completion_ops.size(), std::numeric_limits<usize>::max());
    }
    // The backend limits the lists it holds; past that it waits for the GPU,
    // which these waits stop until this work is in flight.
    constexpr usize kMaxStops = 128;
    if (stop_count > kMaxStops) return false;
    if (stop_count != 0) {
        if (!m_split_fence) m_split_fence = m_backend->create_fence(0);
        if (!m_split_fence) return false;
        // Their operations need the GPU, which would be waiting for these.
        const trace::Reason why(trace::Kind::VkQueue, 4);
        m_fence_changed.wait(lock, [this] {
            return std::ranges::none_of(m_in_flight, [](const InFlight& item) { return item.ops_use_gpu; });
        });
    }
    m_unwritten_results = std::move(unwritten);

    std::vector<InFlight::Stop> stops;
    std::shared_ptr<::vitreo::graphics::GpuCompletion> completion;
    if (success) {
        lock.unlock();
        // A submission's semaphore wait makes every earlier write visible
        // (spec "Semaphore Waiting"), a shader's included: a render pass never
        // continues an earlier submission's.
        m_backend->attachment_barrier();
        m_backend->stage_barrier(::vitreo::graphics::GraphicsBackendDevice::kStagesAll,
                                 ::vitreo::graphics::GraphicsBackendDevice::kStagesAll);
        usize handed_over = 0;
        for (const auto& part : parts) {
            if (part.stop) {
                // Before the first list everything is flushed already, and the
                // retirer comes to this work after what it waits for.
                std::shared_ptr<::vitreo::graphics::GpuCompletion> reached;
                if (&part != &parts.front()) {
                    reached = m_backend->flush_completion();
                    if (!reached && !m_backend->wait_idle()) {
                        success = false;
                        break;
                    }
                }
                handed_over = 0;
                // Only this thread changes m_split_value.
                if (!m_split_fence->wait_gpu(m_split_value + 1)) {
                    success = false;
                    break;
                }
                stops.push_back({std::move(reached), part.command, part.ops_before, ++m_split_value});
            }
            if (!(part.once ? m_backend->submit_command_list_once(part.list.get())
                            : m_backend->submit_command_list(part.list.get()))) {
                success = false;
                break;
            }
            if (++handed_over % kCommandBuffersPerFlush == 0) m_backend->flush();
        }
        completion = m_backend->flush_completion();
        // A backend without a per-submission completion: wait here, unless
        // the GPU waits for this work to be in flight.
        if (success && !completion && stops.empty()) success = m_backend->wait_idle();
        lock.lock();
    }
    // Kept in flight even on failure: the GPU waits already recorded are
    // released by the retirer.
    push_in_flight(std::move(work), std::move(completion), success, std::move(stops));
    return true;
}

void VulkanManager::run_split_serially(QueueLock& lock, QueueWork& work, bool success) {
    // Alone, after everything before it has retired: each segment runs to
    // completion, then its operations.
    const trace::Reason why(trace::Kind::VkQueue, 4);
    m_fence_changed.wait(lock, [this] { return m_in_flight.empty(); });
    for (const auto id : work.commands) {
        auto command = m_command_buffers.find(id);
        if (command == m_command_buffers.end() || !command->second.list) continue;
        auto segments = command->second.segments;
        segments.push_back({command->second.list, command->second.completion_ops.size(), 0, {}});
        bool in_ok = true, out_ok = true;
        auto in = linear_shadow_copies(command->second, true, in_ok);
        auto out = linear_shadow_copies(command->second, false, out_ok);
        if (!in_ok || !out_ok) {
            success = false;
            break;
        }
        if (in) segments.insert(segments.begin(), {std::move(in), 0, 0, {}});
        if (out) segments.push_back({std::move(out), segments.back().ops_end, 0, {}});
        usize ran = 0;
        for (const auto& segment : segments) {
            lock.unlock();
            bool ok = m_backend->submit_command_list(segment.list.get());
            const auto completion = m_backend->flush_completion();
            ok = ok && (completion ? completion->wait() : m_backend->wait_idle());
            lock.lock();
            command = m_command_buffers.find(id);
            if (!ok || command == m_command_buffers.end()) {
                success = ok;
                break;
            }
            for (; ran < segment.ops_end && ran < command->second.completion_ops.size(); ++ran) {
                command->second.completion_ops[ran]();
            }
        }
        if (!success) break;
    }
    ++m_queue_submitted;
    track_submission(work, false);
    retire_queue_work(work, success);
    ++m_queue_retired;
    m_fence_changed.notify_all();
}

void VulkanManager::run_completion_ops(const QueueWork& work, OpCursor& from, usize command, usize ops_end) {
    for (; from.command < work.commands.size() && from.command <= command; ++from.command, from.op = 0) {
        const auto it = m_command_buffers.find(work.commands[from.command]);
        const usize recorded = it == m_command_buffers.end() ? 0 : it->second.completion_ops.size();
        const usize end = from.command == command ? std::min(ops_end, recorded) : recorded;
        for (; from.op < end; ++from.op) it->second.completion_ops[from.op]();
        if (from.command == command) return;
    }
}

bool VulkanManager::queue_submitted_for_test(std::chrono::milliseconds limit) {
    QueueLock lock(m_queue_mutex.queue);
    return m_fence_changed.wait_for(lock, limit, [this] { return m_queue_submitted == m_queue_enqueued; });
}

void VulkanManager::hold_retiring_for_test(bool hold) {
    std::lock_guard lock(m_queue_mutex.queue);
    m_retiring_held_for_test = hold;
    m_fence_changed.notify_all();
}

u64 VulkanManager::query_result_stops_for_test() {
    std::lock_guard lock(m_queue_mutex.queue);
    return m_split_value;
}

void VulkanManager::apply_image_layouts(const QueueWork& work, const std::function<void()>& breathe) {
    for (const auto& recording : work.recordings) {
        for (const auto& use : recording->images) {
            breathe();
            const auto image = m_images.find(use.image);
            if (image == m_images.end()) continue;
            const usize subresource = usize{use.layer} * image->second.mip_levels + use.mip;
            if (subresource < image->second.layouts.size()) image->second.layouts[subresource] = use.after;
        }
    }
}

void VulkanManager::push_in_flight(QueueWork&& work, std::shared_ptr<::vitreo::graphics::GpuCompletion> completion,
                                   bool success, std::vector<InFlight::Stop> stops) {
    const bool uses_gpu = std::ranges::any_of(work.commands, [this](u64 id) {
        const auto command = m_command_buffers.find(id);
        return command != m_command_buffers.end() && command->second.ops_use_gpu;
    });
    m_in_flight.push_back({std::move(work), std::move(completion), success, std::move(stops), uses_gpu});
    if (trace::on()) [[unlikely]] trace::signalled(&m_in_flight);
    ++m_queue_submitted;
    if (!m_retire_thread.joinable()) m_retire_thread = std::thread([this] { queue_retirer(); });
    m_fence_changed.notify_all();
}

void VulkanManager::queue_retirer() {
    run_ahead_of_guest_threads("vitreo-vk-retire");
    Graveyard dead;
    QueueLock lock(m_queue_mutex.queue);
    for (;;) {
        {
            const trace::Reason why(trace::Kind::VkQueue, 2, reinterpret_cast<u64>(&m_in_flight));
            m_fence_changed.wait(lock, [this] {
                return (!m_in_flight.empty() && !m_retiring_held_for_test) || (m_queue_stop && m_queue_worker_done);
            });
        }
        if (m_in_flight.empty()) return;
        // Only this thread removes from the front, and the worker's additions
        // at the back leave the reference valid.
        const InFlight& running = m_in_flight.front();
        bool done = running.success;
        OpCursor ran;
        const auto finish = [&](const std::shared_ptr<::vitreo::graphics::GpuCompletion>& completion) {
            if (!completion) return;
            lock.unlock();
            const bool finished = completion->wait();
            lock.lock();
            done = done && finished;
        };
        for (const auto& stop : running.stops) {
            finish(stop.completion);
            if (done) run_completion_ops(running.work, ran, stop.command, stop.ops_end);
            // Released even after a failure: the GPU is waiting.
            (void)m_split_fence->signal_cpu(stop.release);
        }
        finish(running.completion);
        if (done && !running.work.commands.empty()) {
            run_completion_ops(running.work, ran, running.work.commands.size() - 1, ~usize{0});
        }
        // Before the fence signals: from then on the app may write the sets.
        lock.unlock();
        track_submission(running.work, false);
        lock.lock();
        InFlight item = std::move(m_in_flight.front());
        m_in_flight.pop_front();
        retire_queue_work(item.work, done);
        ++m_queue_retired;
        // Only now do the recording threads have to let go, and only when a
        // table of theirs changes.
        if (objects_unsettled()) {
            std::lock_guard objects(m_queue_mutex.objects);
            settle_objects(dead);
        }
        m_fence_changed.notify_all();
        if (!dead.empty()) {
            lock.unlock();
            dead = {};
            lock.lock();
        }
    }
}

void VulkanManager::retire_queue_work(QueueWork& work, bool success) {
    // From here on the command buffers may record over them again.
    work.recordings.clear();
    if (success) {
        for (const auto& [id, signal] : work.binary) {
            if (const auto s = m_semaphores.find(id); s != m_semaphores.end()) s->second.signaled = signal;
        }
        for (const auto& [id, value] : work.timeline_signals) {
            if (const auto s = m_semaphores.find(id); s != m_semaphores.end()) {
                s->second.value = std::max(s->second.value, value);
            }
        }
    }
    for (const auto id : work.commands) {
        const auto command = m_command_buffers.find(id);
        if (command == m_command_buffers.end()) continue;
        auto& state = command->second;
        if (state.pending_count) --state.pending_count;
        if (state.pending_count == 0 && state.state == CommandBufferState::Pending) {
            const bool reusable = success && !(state.usage & l::command_one_time);
            state.state = reusable ? CommandBufferState::Executable : CommandBufferState::Invalid;
        }
    }
    // The presentation engine is done with a presented image once the GPU
    // has run the present: vkAcquireNextImageKHR may hand it out again.
    for (const auto& present : work.presented) {
        auto& chain = *present.chain;
        if (present.index >= chain.acquired.size()) continue;
        chain.acquired[present.index] = false;
        chain.released[present.index] = ++chain.releases;
        if (trace::on()) [[unlikely]] trace::signalled(present.chain.get());
    }
    if (const auto device = m_devices.find(work.device); device != m_devices.end()) device->second.lost |= !success;
    if (work.fence) {
        if (const auto fence = m_fences.find(work.fence); fence != m_fences.end()) {
            fence->second.pending = false;
            fence->second.signaled = success;
            if (trace::on()) [[unlikely]] trace::signalled(fence_trace_key(work.fence));
        }
    }
}

void VulkanManager::impl_vkQueueSubmit(Marshaler& m) {
    // VkResult vkQueueSubmit(VkQueue, uint32_t, const VkSubmitInfo*, VkFence)
    const auto queue = m.arg_ptr(0);
    usize fence_index = 3;
    const u64 fence_handle = read_handle64(m, fence_index);
    const u32 count = m.arg32(1);
    const auto submits = m.arg_ptr(2);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    if (count && !submits) return submit_refused(__LINE__);
    // Everything is checked with the lock shared: a submission walks every
    // buffer, image and descriptor set its command buffers recorded, and other
    // threads record the next ones meanwhile. The queue, the command buffers
    // and the fence are externally synchronized (vkQueueSubmit, "Host
    // Synchronization"), so what is found here still holds below.
    std::shared_lock checking(m_queue_mutex);
    const auto device = std::ranges::find_if(m_devices, [queue](const auto& entry) {
        return entry.second.queue_handle == queue;
    });
    if (device == m_devices.end()) return submit_refused(__LINE__);
    if (device->second.lost) {
        m.set_return(l::device_lost);
        return;
    }
    const u64 device_handle = device->first;
    QueueWork work;
    work.device = device_handle;
    // Semaphore states as the queued work leaves them, batch by batch.
    std::unordered_map<u64, bool> binary_state;
    std::unordered_map<u64, u64> timeline_pending;
    const auto read_values = [&](GuestAddr list, u32 size, std::vector<u64>& out) {
        out.resize(size);
        for (u32 i = 0; i < size; ++i) {
            const auto v = m.memory().read_u64(list + u64{i} * 8);
            if (!v) return false;
            out[i] = v.value();
        }
        return true;
    };
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr info = submits + u64{i} * l::SubmitInfo_size(wide);
        const auto type = m.memory().read_u32(info + l::SubmitInfo_sType(wide));
        const auto next = m.read_ptr(info + l::SubmitInfo_pNext(wide));
        const auto waits = m.memory().read_u32(info + l::SubmitInfo_waitSemaphoreCount(wide));
        const auto commands = m.memory().read_u32(info + l::SubmitInfo_commandBufferCount(wide));
        const auto signals = m.memory().read_u32(info + l::SubmitInfo_signalSemaphoreCount(wide));
        const auto wait_list = m.read_ptr(info + l::SubmitInfo_pWaitSemaphores(wide));
        const auto masks = m.read_ptr(info + l::SubmitInfo_pWaitDstStageMask(wide));
        const auto signal_list = m.read_ptr(info + l::SubmitInfo_pSignalSemaphores(wide));
        const auto buffers = m.read_ptr(info + l::SubmitInfo_pCommandBuffers(wide));
        if (!type || !next || !waits || !commands || !signals || !wait_list || !masks || !signal_list || !buffers ||
            type.value() != l::SubmitInfo_type || (waits.value() && (!wait_list.value() || !masks.value())) ||
            (signals.value() && !signal_list.value()) || (commands.value() && !buffers.value())) return submit_refused(__LINE__);
        // The extension chain: timeline values and device-group masks.
        std::vector<u64> wait_values, signal_values;
        for (GuestAddr chain = next.value(); chain;) {
            const auto s_type = m.memory().read_u32(chain);
            const auto s_next = m.read_ptr(chain + (wide ? 8 : 4));
            if (!s_type || !s_next) return submit_refused(__LINE__);
            if (s_type.value() == l::TimelineSemaphoreSubmitInfo_type) {
                const auto wait_count = m.memory().read_u32(chain + l::TimelineSemaphoreSubmitInfo_waitSemaphoreValueCount(wide));
                const auto wait_ptr = m.read_ptr(chain + l::TimelineSemaphoreSubmitInfo_pWaitSemaphoreValues(wide));
                const auto signal_count = m.memory().read_u32(chain + l::TimelineSemaphoreSubmitInfo_signalSemaphoreValueCount(wide));
                const auto signal_ptr = m.read_ptr(chain + l::TimelineSemaphoreSubmitInfo_pSignalSemaphoreValues(wide));
                if (!wait_count || !wait_ptr || !signal_count || !signal_ptr) return submit_refused(__LINE__);
                if ((wait_count.value() && !read_values(wait_ptr.value(), wait_count.value(), wait_values)) ||
                    (signal_count.value() && !read_values(signal_ptr.value(), signal_count.value(), signal_values))) {
                    return submit_refused(__LINE__);
                }
            } else if (s_type.value() == l::DeviceGroupSubmitInfo_type) {
                // One physical device: every mask is 1 and every index 0
                // (VUID-VkDeviceGroupSubmitInfo-pCommandBufferDeviceMasks-00086).
                const auto mask_count = m.memory().read_u32(chain + l::DeviceGroupSubmitInfo_commandBufferCount(wide));
                const auto mask_ptr = m.read_ptr(chain + l::DeviceGroupSubmitInfo_pCommandBufferDeviceMasks(wide));
                if (!mask_count || !mask_ptr) return submit_refused(__LINE__);
                for (u32 k = 0; k < mask_count.value(); ++k) {
                    const auto mask = m.memory().read_u32(mask_ptr.value() + k * 4);
                    if (!mask || mask.value() != 1) return submit_refused(__LINE__);
                }
            } else if (s_type.value() == l::ProtectedSubmitInfo_type) {
                // Core 1.1: protectedMemory is not offered, so the submission
                // must be unprotected (VUID-VkProtectedSubmitInfo-protectedSubmit-01816).
                const auto protect = m.memory().read_u32(chain + l::ProtectedSubmitInfo_protectedSubmit(wide));
                if (!protect || protect.value()) return submit_refused(__LINE__);
            }
            // Every other structure VkSubmitInfo may chain (D3D12 fences, keyed
            // mutexes, performance queries, frame boundaries, latency) belongs to
            // an extension this device does not expose: skipped.
            chain = s_next.value();
        }
        const auto semaphore_list = [&](GuestAddr list, u32 size, bool signal, const std::vector<u64>& values) {
            for (u32 k = 0; k < size; ++k) {
                const auto id = m.memory().read_u64(list + u64{k} * 8);
                if (!id) return false;
                const auto s = m_semaphores.find(id.value());
                if (s == m_semaphores.end() || s->second.device != device_handle) return false;
                if (s->second.timeline) {
                    // VUID-VkSubmitInfo-pNext-03240/-03241: a value per
                    // semaphore; a signal exceeds every value queued before.
                    if (k >= values.size()) return false;
                    if (signal) {
                        auto& pending = timeline_pending.try_emplace(id.value(), s->second.pending_value).first->second;
                        if (values[k] <= pending || values[k] <= s->second.value) return false;
                        pending = values[k];
                        work.timeline_signals.push_back({id.value(), values[k]});
                    } else {
                        work.timeline_waits.push_back({id.value(), values[k]});
                    }
                    continue;
                }
                // Binary: a wait consumes a signal queued (or made) before;
                // a signal needs the semaphore unsignalled.
                auto& state = binary_state.try_emplace(id.value(), s->second.pending).first->second;
                if (state == signal) return false;
                state = signal;
                work.binary.push_back({id.value(), signal});
            }
            return true;
        };
        for (u32 k = 0; k < waits.value(); ++k) {
            const auto mask = m.memory().read_u32(masks.value() + u64{k} * 4);
            if (!mask || !mask.value()) return submit_refused(__LINE__);  // VUID-VkSubmitInfo-pWaitDstStageMask-requiredbitmask
        }
        if (!semaphore_list(wait_list.value(), waits.value(), false, wait_values)) return submit_refused(__LINE__);
        for (u32 k = 0; k < commands.value(); ++k) {
            const auto buffer = m.read_ptr(buffers.value() + u64{k} * (wide ? 8 : 4));
            if (!buffer) return submit_refused(__LINE__);
            work.commands.push_back(buffer.value());
        }
        if (!semaphore_list(signal_list.value(), signals.value(), true, signal_values)) return submit_refused(__LINE__);
    }

    std::unordered_map<u64, u32> uses;
    // A frame's command buffers name thousands of buffers and images. A call
    // that needs the lock exclusively waits for this walk, and every recording
    // thread waits behind that call: let go of it every few. The app may not
    // touch the command buffers meanwhile; if it does, the walk is over
    // recordings the submission holds itself.
    u32 looked_up = 0;
    const auto breathe = [&] {
        if (++looked_up % kLookupsPerHold != 0) return;
        checking.unlock();
        checking.lock();
    };
    for (const auto id : work.commands) {
        const auto command = m_command_buffers.find(id);
        // VUID-vkQueueSubmit-pCommandBuffers-00070/-00071/-00072/-00075:
        // executable primaries; a buffer already pending (or listed twice)
        // needs SIMULTANEOUS_USE.
        if (command == m_command_buffers.end() || command->second.device != device_handle ||
            command->second.secondary || !command->second.list) return submit_refused(__LINE__);
        auto& state = command->second;
        const u32 times = ++uses[id];
        const bool simultaneous = (state.usage & l::command_simultaneous) != 0;
        if (state.state == CommandBufferState::Pending ? !simultaneous
                                                       : state.state != CommandBufferState::Executable) return submit_refused(__LINE__);
        if (times > 1 && (!simultaneous || (state.usage & l::command_one_time))) return submit_refused(__LINE__);
        work.lists.push_back(state.list);
        work.recordings.push_back(state.recording);
        const Recording& recording = *work.recordings.back();
        for (const auto pipeline : recording.pipelines) {
            if (!m_pipelines.contains(pipeline)) return submit_refused(__LINE__);
        }
        for (const auto& use : recording.sets) {
            if (use.set->handle() != use.handle || use.set->generation != use.generation) return submit_refused(__LINE__);
        }
        for (usize at = 0; at < recording.buffers.size(); ++at) {
            breathe();
            const auto& use = recording.buffers[at];
            const auto buffer = m_buffers.find(use.buffer);
            if (buffer == m_buffers.end() || !m_allocations.contains(buffer->second.bound_memory)) return submit_refused(__LINE__);
            if (buffer->second.may_hold_results.is_set()) {
                const u64 base = buffer->second.address;
                work.result_uses.push_back({work.lists.size() - 1, at, base + use.begin,
                                            base + std::min(use.end, buffer->second.size)});
            }
        }
        for (const u64 resource : recording.named_buffers) {
            breathe();
            const auto buffer = m_buffers.find(resource);
            if (buffer == m_buffers.end() || !m_allocations.contains(buffer->second.bound_memory)) return submit_refused(__LINE__);
        }
        for (const auto& use : recording.images) {
            breathe();
            const auto image = m_images.find(use.image);
            if (image == m_images.end()) return submit_refused(__LINE__);
            // A swapchain image is bound to its swapchain's storage. Neither
            // vkQueueSubmit nor vkGetSwapchainImagesKHR has a VUID requiring it
            // to be acquired (that is checked at present, VUID-VkPresentInfoKHR-
            // pImageIndices-01430, in vkQueuePresentKHR); engines clear and
            // transition every image right after creating the swapchain. The
            // presentation engine is done with an image here: present copies it
            // and waits before releasing it.
            if (!image->second.swapchain && !m_allocations.contains(image->second.bound_memory)) {
                return submit_refused(__LINE__);
            }
        }
    }
    if (fence_handle) {
        const auto fence = m_fences.find(fence_handle);
        // VUID-vkQueueSubmit-fence-00063/-00064: unsignalled, not in use.
        if (fence == m_fences.end() || fence->second.device != device_handle || fence->second.signaled ||
            fence->second.pending) return submit_refused(__LINE__);
        work.fence = fence_handle;
    }
    if (!count && !fence_handle) {
        m.set_return(VK_SUCCESS);
        return;
    }
    // Queued work runs in order, so the layouts it leaves are the ones the
    // next queue operation finds (vkQueuePresentKHR checks them). Only queue
    // operations look at them, and the queue is externally synchronized.
    apply_image_layouts(work, breathe);
    checking.unlock();
    track_submission(work, true);

    // Commit the queued states.
    std::lock_guard lock(m_queue_mutex.queue);
    if (const auto again = m_devices.find(device_handle); again == m_devices.end() || again->second.lost) {
        track_submission(work, false);
        m.set_return(l::device_lost);
        return;
    }
    if (fence_handle) {
        if (const auto fence = m_fences.find(fence_handle); fence != m_fences.end()) fence->second.pending = true;
    }
    for (const auto& [id, signal] : binary_state) {
        if (const auto s = m_semaphores.find(id); s != m_semaphores.end()) s->second.pending = signal;
    }
    for (const auto& [id, value] : timeline_pending) {
        // vkSignalSemaphore may have raised it since.
        if (const auto s = m_semaphores.find(id); s != m_semaphores.end()) {
            s->second.pending_value = std::max(s->second.pending_value, value);
        }
    }
    for (const auto id : work.commands) {
        const auto command = m_command_buffers.find(id);
        if (command == m_command_buffers.end()) continue;
        command->second.state = CommandBufferState::Pending;
        ++command->second.pending_count;
    }
    enqueue_work(std::move(work));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::enqueue_work(QueueWork&& work) {
    if (trace::on()) [[unlikely]] {
        trace::signalled(&m_queue_work);
        if (work.presented.empty()) trace::mark(trace::Kind::Submit, work.fence);
    }
    m_queue_work.push_back(std::move(work));
    ++m_queue_enqueued;
    if (!m_queue_thread.joinable()) m_queue_thread = std::thread([this] { queue_worker(); });
    m_fence_changed.notify_all();
}

void VulkanManager::impl_vkQueueWaitIdle(Marshaler& m) {
    QueueLock lock(m_queue_mutex.queue);
    const auto queue = m.arg_ptr(0);
    const auto device = std::ranges::find_if(m_devices, [queue](const auto& entry) {
        return entry.second.queue_handle == queue;
    });
    if (device == m_devices.end()) {
        m.set_return(l::validation_failed);
        return;
    }
    const u64 handle = device->first;
    wait_queue_idle(lock);
    const auto again = m_devices.find(handle);
    m.set_return(again == m_devices.end() || again->second.lost ? l::device_lost : VK_SUCCESS);
}

void VulkanManager::impl_vkDeviceWaitIdle(Marshaler& m) {
    QueueLock lock(m_queue_mutex.queue);
    const u64 handle = m.arg_ptr(0);
    if (!m_devices.contains(handle)) {
        m.set_return(l::validation_failed);
        return;
    }
    wait_queue_idle(lock);
    const auto again = m_devices.find(handle);
    m.set_return(again == m_devices.end() || again->second.lost ? l::device_lost : VK_SUCCESS);
}

// ---- Semaphores ----------------------------------------------------------------

void VulkanManager::impl_vkCreateSemaphore(Marshaler& m) {
    // VkResult vkCreateSemaphore(VkDevice, const VkSemaphoreCreateInfo*,
    //     const VkAllocationCallbacks*, VkSemaphore*)
    const auto device = m.arg_ptr(0);
    const auto info = m.arg_ptr(1);
    const auto output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    if (!info || !output) return;
    const auto type = m.memory().read_u32(info + l::SemaphoreCreateInfo_sType(wide));
    const auto next = m.read_ptr(info + l::SemaphoreCreateInfo_pNext(wide));
    const auto flags = m.memory().read_u32(info + l::SemaphoreCreateInfo_flags(wide));
    if (!type || !next || !flags || type.value() != l::SemaphoreCreateInfo_type || flags.value()) return;
    SemaphoreState state{};
    state.device = device;
    for (GuestAddr chain = next.value(); chain;) {
        const auto s_type = m.memory().read_u32(chain);
        const auto s_next = m.read_ptr(chain + (wide ? 8 : 4));
        if (!s_type || !s_next) return;
        if (s_type.value() == l::ExportSemaphoreCreateInfo_type) {
            // Core 1.1: vkGetPhysicalDeviceExternalSemaphoreProperties reports no
            // exportable handle type (VUID-VkExportSemaphoreCreateInfo-handleTypes-01124).
            const auto handles = m.memory().read_u32(chain + l::ExportSemaphoreCreateInfo_handleTypes(wide));
            if (!handles || handles.value()) return;
            chain = s_next.value();
            continue;
        }
        if (s_type.value() != l::SemaphoreTypeCreateInfo_type) {
            // Win32 export, Metal objects, low-latency query: extensions this
            // device does not expose, skipped.
            chain = s_next.value();
            continue;
        }
        const auto kind = m.memory().read_u32(chain + l::SemaphoreTypeCreateInfo_semaphoreType(wide));
        const auto initial = m.memory().read_u64(chain + l::SemaphoreTypeCreateInfo_initialValue(wide));
        // VUID-VkSemaphoreTypeCreateInfo-semaphoreType-parameter/-03279.
        if (!kind || !initial || kind.value() > l::semaphore_type_timeline ||
            (kind.value() == l::semaphore_type_binary && initial.value())) return;
        state.timeline = kind.value() == l::semaphore_type_timeline;
        state.value = state.pending_value = initial.value();
        chain = s_next.value();
    }
    std::lock_guard lock(m_queue_mutex.queue);
    const auto parent = m_devices.find(device);
    if (parent == m_devices.end()) return;
    // VUID-VkSemaphoreTypeCreateInfo-timelineSemaphore-03252.
    if (state.timeline && !parent->second.timeline_semaphore) return;
    const auto id = allocate_handle();
    if (m.write_u64(output, id).is_err()) return;
    m_semaphores.emplace(id, state);
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkGetSemaphoreCounterValue(Marshaler& m) {
    // VkResult vkGetSemaphoreCounterValue(VkDevice, VkSemaphore, uint64_t*)
    usize index = 1;
    const u64 handle = read_handle64(m, index);
    const GuestAddr output = m.arg_ptr(index);
    std::shared_lock lock(m_queue_mutex);
    const auto s = m_semaphores.find(handle);
    m.set_return(l::validation_failed);
    // VUID-vkGetSemaphoreCounterValue-semaphore-03255: a timeline semaphore.
    if (s == m_semaphores.end() || s->second.device != m.arg_ptr(0) || !s->second.timeline || !output) return;
    if (m.write_u64(output, s->second.value).is_err()) return;
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkSignalSemaphore(Marshaler& m) {
    // VkResult vkSignalSemaphore(VkDevice, const VkSemaphoreSignalInfo*)
    const GuestAddr info = m.arg_ptr(1);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    if (!info) return;
    const auto type = m.memory().read_u32(info + l::SemaphoreSignalInfo_sType(wide));
    const auto next = m.read_ptr(info + l::SemaphoreSignalInfo_pNext(wide));
    const auto handle = m.memory().read_u64(info + l::SemaphoreSignalInfo_semaphore(wide));
    const auto value = m.memory().read_u64(info + l::SemaphoreSignalInfo_value(wide));
    if (!type || !next || !handle || !value || type.value() != l::SemaphoreSignalInfo_type || next.value()) return;
    std::lock_guard lock(m_queue_mutex.queue);
    const auto s = m_semaphores.find(handle.value());
    // VUID-VkSemaphoreSignalInfo-semaphore-03257 (timeline), -value-03258
    // (above the current value) and -value-03259 (below every pending signal).
    if (s == m_semaphores.end() || s->second.device != m.arg_ptr(0) || !s->second.timeline ||
        value.value() <= s->second.value) return;
    s->second.value = value.value();
    s->second.pending_value = std::max(s->second.pending_value, value.value());
    m_fence_changed.notify_all();
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkWaitSemaphores(Marshaler& m) {
    // VkResult vkWaitSemaphores(VkDevice, const VkSemaphoreWaitInfo*, uint64_t timeout)
    const auto started = std::chrono::steady_clock::now();
    const u64 device = m.arg_ptr(0);
    const GuestAddr info = m.arg_ptr(1);
    usize index = 2;
    const u64 timeout = read_handle64(m, index);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    if (!info) return;
    const auto type = m.memory().read_u32(info + l::SemaphoreWaitInfo_sType(wide));
    const auto next = m.read_ptr(info + l::SemaphoreWaitInfo_pNext(wide));
    const auto flags = m.memory().read_u32(info + l::SemaphoreWaitInfo_flags(wide));
    const auto count = m.memory().read_u32(info + l::SemaphoreWaitInfo_semaphoreCount(wide));
    const auto list = m.read_ptr(info + l::SemaphoreWaitInfo_pSemaphores(wide));
    const auto values = m.read_ptr(info + l::SemaphoreWaitInfo_pValues(wide));
    if (!type || !next || !flags || !count || !list || !values || type.value() != l::SemaphoreWaitInfo_type ||
        next.value() || (flags.value() & ~l::semaphore_wait_any) || !count.value() || !list.value() ||
        !values.value()) return;
    std::vector<std::pair<u64, u64>> targets;
    for (u32 i = 0; i < count.value(); ++i) {
        const auto id = m.memory().read_u64(list.value() + u64{i} * 8);
        const auto v = m.memory().read_u64(values.value() + u64{i} * 8);
        if (!id || !v) return;
        targets.push_back({id.value(), v.value()});
    }
    const bool any = flags.value() & l::semaphore_wait_any;
    // Shared: it only reads, and wakes up for every submission.
    std::shared_lock lock(m_queue_mutex);
    for (const auto& [id, value] : targets) {
        const auto s = m_semaphores.find(id);
        // VUID-VkSemaphoreWaitInfo-pSemaphores-03256: timeline semaphores.
        if (s == m_semaphores.end() || s->second.device != device || !s->second.timeline) return;
    }
    using namespace std::chrono;
    for (;;) {
        const auto parent = m_devices.find(device);
        if (parent == m_devices.end() || parent->second.lost) {
            m.set_return(l::device_lost);
            return;
        }
        usize reached = 0;
        for (const auto& [id, value] : targets) {
            const auto s = m_semaphores.find(id);
            if (s == m_semaphores.end()) return;
            reached += s->second.value >= value;
        }
        if (any ? reached != 0 : reached == targets.size()) {
            m.set_return(VK_SUCCESS);
            return;
        }
        const auto elapsed = static_cast<u64>(duration_cast<nanoseconds>(steady_clock::now() - started).count());
        if (elapsed >= timeout) {
            m.set_return(l::timeout);
            return;
        }
        m_fence_changed.wait_for(lock, nanoseconds(std::min<u64>(timeout - elapsed, 3600ull * 1000000000ull)));
    }
}

void VulkanManager::impl_vkQueueBindSparse(Marshaler& m) {
    // VUID-vkQueueBindSparse-queuetype: the queue family reports no
    // VK_QUEUE_SPARSE_BINDING_BIT (sparseBinding is not offered).
    m.set_return(l::validation_failed);
}

} // namespace vitreo::winapi::vulkan
