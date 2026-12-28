// SPDX-License-Identifier: LGPL-2.1-only

#include "graphics/common/background_work.hpp"

#include <pthread.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

namespace vitreo::graphics {

namespace {

constexpr usize kKinds = 2;
/// How long the end of the process waits for stores.
constexpr auto kExitTime = std::chrono::milliseconds(500);

class Worker {
public:
    bool post(BackgroundWork kind, usize bytes, std::function<void()> work) {
        {
            std::lock_guard lock(m_mutex);
            Queue& queue = m_queues[static_cast<usize>(kind)];
            if (queue.bytes + bytes > queue.limit) return false;
            if (!m_started) {
                std::thread([this] { run(); }).detach();
                (void)std::atexit([] { worker().store_before_exit(); });
                m_started = true;
            }
            queue.bytes += bytes;
            queue.items.push_back({std::move(work), bytes});
        }
        m_wake.notify_one();
        return true;
    }

    void finish() {
        std::unique_lock lock(m_mutex);
        m_idle.wait(lock, [this] {
            return m_queues[0].items.empty() && m_queues[1].items.empty() && m_running == 0;
        });
    }

    usize bytes(BackgroundWork kind) {
        std::lock_guard lock(m_mutex);
        return m_queues[static_cast<usize>(kind)].bytes;
    }

    usize set_limit(BackgroundWork kind, usize bytes) {
        std::lock_guard lock(m_mutex);
        return std::exchange(m_queues[static_cast<usize>(kind)].limit, bytes);
    }

    static Worker& worker() {
        // Never destroyed: its thread runs until the process is gone.
        static auto* const made = new Worker();
        return *made;
    }

private:
    struct Item {
        std::function<void()> work;
        usize bytes{0};
    };
    struct Queue {
        std::deque<Item> items;
        usize bytes{0};
        usize limit{0};
    };

    Worker() {
        m_queues[static_cast<usize>(BackgroundWork::Store)].limit = usize{32} << 20;
        m_queues[static_cast<usize>(BackgroundWork::Pack)].limit = usize{64} << 20;
    }

    /// Runs the first item of the first @p kinds queues that has one; the
    /// lock is held on entry and on return.
    bool run_one(std::unique_lock<std::mutex>& lock, usize kinds) {
        for (usize kind = 0; kind < kinds; ++kind) {
            Queue& queue = m_queues[kind];
            if (queue.items.empty()) continue;
            Item item = std::move(queue.items.front());
            queue.items.pop_front();
            ++m_running;
            lock.unlock();
            item.work();
            item.work = nullptr;
            lock.lock();
            --m_running;
            queue.bytes -= item.bytes;
            m_idle.notify_all();
            return true;
        }
        return false;
    }

    void run() {
        (void)pthread_setname_np("vitreo-shader-store");
        (void)pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
        std::unique_lock lock(m_mutex);
        for (;;) {
            if (!run_one(lock, kKinds)) m_wake.wait(lock);
        }
    }

    void store_before_exit() {
        const auto until = std::chrono::steady_clock::now() + kExitTime;
        std::unique_lock lock(m_mutex);
        while (std::chrono::steady_clock::now() < until && run_one(lock, 1)) {
        }
        // The one the worker is writing.
        (void)m_idle.wait_until(lock, until, [this] { return m_queues[0].bytes == 0; });
    }

    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::condition_variable m_idle;
    std::array<Queue, kKinds> m_queues;
    u32 m_running{0};
    bool m_started{false};
};

}  // namespace

bool run_in_background(BackgroundWork kind, usize bytes, std::function<void()> work) {
    return Worker::worker().post(kind, bytes, std::move(work));
}

void finish_background_work() { Worker::worker().finish(); }

usize background_bytes(BackgroundWork kind) { return Worker::worker().bytes(kind); }

usize set_background_limit_for_test(BackgroundWork kind, usize bytes) {
    return Worker::worker().set_limit(kind, bytes);
}

}  // namespace vitreo::graphics
