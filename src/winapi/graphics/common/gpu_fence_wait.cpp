// SPDX-License-Identifier: LGPL-2.1-only
/// @file gpu_fence_wait.cpp

#include "winapi/graphics/common/gpu_fence_wait.hpp"

#include "graphics/contracts/backend_command_stream.hpp"
#include "platform/host_address_wait.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"

#include <algorithm>
#include <mutex>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline graphics {

namespace {

/// Every thread parked in a blocking fence wait, and the word it parks on.
struct WaitRegistry {
    std::mutex mutex;
    std::vector<std::pair<u32, FenceWakeWord*>> waits;
};

WaitRegistry& registry() {
    static WaitRegistry* const instance = new WaitRegistry;
    return *instance;
}

}  // namespace

void FenceWakeWord::wake() noexcept {
    m_value.fetch_add(1, std::memory_order_seq_cst);
    (void)platform::address_wake_all(&m_value, sizeof(u32),
                                     ::vitreo::platform::kAddressWakeNone);
}

void FenceWakeWord::wait(u32 seen) noexcept {
    // Woken, interrupted (EINTR) or the word already moved: the caller
    // re-checks either way.
    (void)platform::address_wait(&m_value, seen, sizeof(u32),
                                 ::vitreo::platform::kAddressWaitNone);
}

bool wake_at(const ::vitreo::graphics::BackendFence& fence, u64 value,
             const std::shared_ptr<FenceWakeWord>& word) {
    return fence.notify_at(value, [word] { word->wake(); });
}

FenceWaitScope::FenceWaitScope(FenceWakeWord& word)
    : m_word(word),
      m_thread_id(ThreadManager::get_current_thread_id_static()) {
    // TerminateThread raises the thread's terminate flag before it cancels
    // the thread's waits under this mutex. Either the cancel finds this
    // entry and wakes it, or this registration comes after the cancel and
    // the waiter's terminating() check sees the flag.
    WaitRegistry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    r.waits.emplace_back(m_thread_id, &m_word);
}

FenceWaitScope::~FenceWaitScope() {
    WaitRegistry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    const auto it = std::find(r.waits.begin(), r.waits.end(),
                              std::pair<u32, FenceWakeWord*>{m_thread_id,
                                                             &m_word});
    if (it != r.waits.end()) r.waits.erase(it);
}

bool FenceWaitScope::terminating() const noexcept {
    return ThreadSuspendRegistry::current_thread_terminating();
}

void cancel_fence_waits_for_thread(u32 thread_id) {
    WaitRegistry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    for (const auto& [id, word] : r.waits) {
        if (id == thread_id) word->wake();
    }
}

bool wait_for_fence_value(const ::vitreo::graphics::BackendFence& fence, u64 value) {
    const auto word = std::make_shared<FenceWakeWord>();
    const FenceWaitScope scope(*word);
    bool armed = false;
    for (;;) {
        const u32 seen = word->load();
        if (fence.completed_value() >= value) return true;
        if (scope.terminating()) return false;
        if (!armed) {
            // Armed after the first check; the loop checks again before it
            // parks, so a notification that fires at once is not missed.
            if (!wake_at(fence, value, word)) return false;
            armed = true;
            continue;
        }
        word->wait(seen);
    }
}

}  // namespace vitreo::winapi::graphics
