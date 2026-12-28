#import <Metal/Metal.h>
#import <objc/runtime.h>

#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_gpu_watch.hpp"
#include "graphics/common/gpu_busy.hpp"

#include <vitreo/wait_trace.hpp>

#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace vitreo::graphics::gpu_watch {

namespace {

using Clock = std::chrono::steady_clock;
char g_enqueue_time_key;

bool timeline_enabled() noexcept {
    return switches::graphics_metal::gpu_timeline.enabled();
}

/// Seconds of system uptime: stops while the Mac sleeps, when no GPU work
/// runs (steady_clock keeps counting, which aged every in-flight buffer by
/// the length of the sleep).
double awake_seconds() noexcept {
    return static_cast<double>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9;
}

struct Entry {
    double committed;
    Summary summary;
    std::vector<EventWait> waits;
    bool reported{false};
    /// The command buffer itself (retained), so the watchdog can ask Metal
    /// whether the GPU really is still on it or only its completion handler
    /// has not been delivered.
    void* buffer{nullptr};
};

// Never destroyed: the detached watchdog thread and late completion handlers
// keep using both after exit() has run static destructors. A destroyed
// std::mutex made every guest exit abort with "mutex lock failed: Invalid
// argument" (signal 6 in watchdog_loop) after the process had already
// returned its exit code.
std::mutex& g_mutex = *new std::mutex;
std::map<u64, Entry>& g_inflight = *new std::map<u64, Entry>;  // ordered by commit serial
u64 g_next_serial = 1;
// Per-second GPU utilization (VITREO_GPU_WATCH_STATS=1): GPU-busy seconds and
// command buffers retired in the current one-second window.
double g_window_busy = 0.0;
double g_window_slowest = 0.0;
u64 g_window_count = 0;
Clock::time_point g_window_start = Clock::now();

void watchdog_loop() {
    // Age is measured from when a command buffer became the OLDEST one in
    // flight, not from its commit. A queue executes in order, so time spent
    // waiting behind a slow predecessor is not this buffer's GPU time; timing
    // from commit killed the guest for a buffer that had merely queued
    // behind one legitimately heavy 3.4 s frame.
    u64 head_serial = 0;
    double head_since = 0.0;
    double running_since = 0.0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_inflight.empty()) continue;
        auto& [serial, entry] = *g_inflight.begin();
        const double now = awake_seconds();
        if (serial != head_serial) {
            head_serial = serial;
            head_since = std::max(entry.committed, now - 0.2);
            running_since = 0.0;
        }
        const double age = now - head_since;
        // Completion handlers of one queue are delivered serially. If the
        // GPU finished this buffer but its handler has not run, a handler
        // ahead of it is blocked on the host (e.g. on a lock held by a thread
        // that is itself waiting for a completion): a HOST deadlock, not a
        // GPU hang. Killing the process for it would hide the real bug and
        // lose the game; dump the guest threads instead and keep watching.
        MTLCommandBufferStatus status = MTLCommandBufferStatusNotEnqueued;
        if (entry.buffer != nullptr) {
            status = ((__bridge id<MTLCommandBuffer>)entry.buffer).status;
        }
        const bool gpu_done = status == MTLCommandBufferStatusCompleted ||
                              status == MTLCommandBufferStatusError;
        if (age >= 2.0 && gpu_done) {
            static bool dumped = false;
            if (!dumped) {
                dumped = true;
                std::fprintf(stderr,
                             "[metal] GPU WATCHDOG: command buffer #%llu "
                             "FINISHED on the GPU (status %ld) %.1f s ago "
                             "but its completion handler has not run: a "
                             "completion handler is blocked on the host. "
                             "Dumping guest threads (SIGUSR1).\n",
                             static_cast<unsigned long long>(serial),
                             static_cast<long>(status), age);
                std::fflush(stderr);
                ::kill(::getpid(), SIGUSR1);
            }
            continue;
        }
        if (age >= 2.0 && !entry.reported) {
            entry.reported = true;
            std::fprintf(stderr,
                         "[metal] GPU WATCHDOG: command buffer #%llu not "
                         "complete after %.1f s (%zu queued behind it), "
                         "status %ld (2=committed: blocked before the GPU "
                         "started it, 3=scheduled: running). Contents: %s\n",
                         static_cast<unsigned long long>(serial), age,
                         g_inflight.size() - 1, static_cast<long>(status),
                         entry.summary.str().c_str());
            for (const EventWait& wait : entry.waits) {
                id<MTLSharedEvent> event =
                    (__bridge id<MTLSharedEvent>)wait.event;
                if (![event respondsToSelector:@selector(signaledValue)]) {
                    // An MTLEvent, whose value the CPU cannot read.
                    std::fprintf(stderr,
                                 "[metal] GPU WATCHDOG:   waits for event %p to reach %llu\n",
                                 wait.event, static_cast<unsigned long long>(wait.value));
                    continue;
                }
                const auto reached = static_cast<unsigned long long>(event.signaledValue);
                std::fprintf(stderr,
                             "[metal] GPU WATCHDOG:   waits for event %p to "
                             "reach %llu; it is at %llu%s\n",
                             wait.event,
                             static_cast<unsigned long long>(wait.value), reached,
                             reached < wait.value ? "  <-- UNSATISFIED" : "");
            }
            std::fflush(stderr);
        }
        // Windows' TDR resets the device after 2 s on one packet; a command
        // buffer here holds many. The loop guard already bounds every shader
        // loop, so this is only the backstop that keeps a wedged GPU from
        // freezing WindowServer indefinitely. It counts only time the GPU is
        // executing the buffer: one still committed has not started (an
        // unsignaled event wait, or a GPU not running at all, as across a
        // dark wake), which TDR does not time out and which cannot wedge
        // WindowServer; it is reported above and watched.
        if (status != MTLCommandBufferStatusScheduled) {
            running_since = 0.0;
            continue;
        }
        if (running_since == 0.0) running_since = now;
        if (now - running_since >= 8.0) {
            std::fprintf(stderr,
                         "[metal] GPU WATCHDOG: command buffer #%llu status "
                         "%ld (1=enqueued 2=committed 3=scheduled); "
                         "terminating the process so it stops queueing GPU "
                         "work behind it\n",
                         static_cast<unsigned long long>(serial),
                         static_cast<long>(status));
            std::fflush(stderr);
            ::_exit(0x1C);
        }
    }
}

}  // namespace

bool enabled() noexcept {
    const bool on = switches::graphics_metal::gpu_watchdog.enabled();
    return on;
}

Summary::Summary(Summary&& other) noexcept
    : m_notes(std::exchange(other.m_notes, {})), m_texts(std::exchange(other.m_texts, {})) {}

Summary& Summary::operator=(Summary&& other) noexcept {
    if (this != &other) {
        clear();
        m_notes = std::exchange(other.m_notes, {});
        m_texts = std::exchange(other.m_texts, {});
    }
    return *this;
}

void Summary::clear() noexcept {
    for (const Note& note : m_notes) {
        if (note.kind == Kind::Pipeline) CFRelease(reinterpret_cast<CFTypeRef>(note.value));
    }
    m_notes.clear();
    m_texts.clear();
}

bool Summary::add(Note note) {
    constexpr usize kMax = 512;
    if (m_notes.size() >= kMax || (!m_notes.empty() && m_notes.back() == note)) return false;
    if (m_notes.capacity() == 0) m_notes.reserve(64);
    m_notes.push_back(note);
    return true;
}

void Summary::pass(usize width, usize height, bool attachments) {
    (void)add({u64{static_cast<u32>(width)} << 32 | static_cast<u32>(height),
               attachments ? Kind::Pass : Kind::EmptyPass});
}

void Summary::pipeline(void* state) {
    if (state == nullptr) return;
    if (add({reinterpret_cast<u64>(state), Kind::Pipeline})) CFRetain(state);
}

void Summary::note(const char* text) {
    if (text == nullptr || text[0] == '\0') return;
    if (!m_notes.empty() && m_notes.back().kind == Kind::Text && m_texts.back() == text) return;
    if (add({m_texts.size(), Kind::Text})) m_texts.emplace_back(text);
}

std::string Summary::str() const {
    std::string out, last;
    for (const Note& note : m_notes) {
        std::string word;
        switch (note.kind) {
        case Kind::Pass:
        case Kind::EmptyPass:
            word = note.kind == Kind::Pass ? "pass" : "pass(no-attachment)";
            word += std::to_string(note.value >> 32) + "x" + std::to_string(note.value & 0xFFFFFFFFu);
            break;
        case Kind::Pipeline: {
            // Both protocols have the property.
            const char* const label =
                ((__bridge id<MTLRenderPipelineState>)reinterpret_cast<void*>(note.value)).label.UTF8String;
            word = label != nullptr ? label : "";
            break;
        }
        case Kind::Text: word = m_texts[note.value]; break;
        }
        // Two pipelines may share a label: a thousand draws are one entry.
        if (word.empty() || word == last) continue;
        if (!out.empty()) out.push_back(' ');
        out += word;
        last = std::move(word);
    }
    return out;
}

void time_busy(void* command_buffer) {
    if (diagnostics::wait_trace::on() && command_buffer != nullptr) [[unlikely]] {
        namespace trace = diagnostics::wait_trace;
        static std::atomic<u64> commits{0};
        const u64 number = commits.fetch_add(1, std::memory_order_relaxed) + 1;
        trace::mark(trace::Kind::Commit, number);
        [(__bridge id<MTLCommandBuffer>)command_buffer
            addCompletedHandler:^(id<MTLCommandBuffer> done) {
              if (trace::on()) trace::gpu_ran(number, done.GPUStartTime, done.GPUEndTime);
            }];
    }
    if (!gpu_busy_wanted() || command_buffer == nullptr) return;
    id<MTLCommandBuffer> buf = (__bridge id<MTLCommandBuffer>)command_buffer;
    [buf addCompletedHandler:^(id<MTLCommandBuffer> done) {
      note_gpu_interval(done.GPUStartTime, done.GPUEndTime,
                        static_cast<u64>(done.device.currentAllocatedSize));
    }];
}

namespace {

u64 track(void* command_buffer, Summary&& summary,
          std::vector<EventWait>&& waits) {
    time_busy(command_buffer);
    if (!enabled() || command_buffer == nullptr) return 0;
    for (EventWait& wait : waits) {
        if (wait.event != nullptr) CFRetain(wait.event);
    }
    static std::once_flag started;
    std::call_once(started, [] { std::thread(watchdog_loop).detach(); });
    u64 serial = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        serial = g_next_serial++;
        g_inflight.emplace(serial,
                           Entry{awake_seconds(), std::move(summary),
                                 std::move(waits), false,
                                 const_cast<void*>(CFRetain(command_buffer))});
    }
    id<MTLCommandBuffer> buf = (__bridge id<MTLCommandBuffer>)command_buffer;
    [buf addCompletedHandler:^(id<MTLCommandBuffer> done) {
      const double gpu_seconds = done.GPUEndTime - done.GPUStartTime;
      std::map<u64, Entry>::node_type finished;  // released after the lock
      std::lock_guard<std::mutex> lock(g_mutex);
      const bool stats = switches::graphics_metal::gpu_watch_stats.enabled();
      if (stats) {
          g_window_busy += gpu_seconds > 0 ? gpu_seconds : 0.0;
          g_window_slowest = std::max(g_window_slowest, gpu_seconds);
          ++g_window_count;
          const double elapsed = std::chrono::duration<double>(
              Clock::now() - g_window_start).count();
          if (elapsed >= 1.0) {
              std::fprintf(stderr,
                           "[metal] gpu-stats %.0f ms busy / %.0f ms, %llu "
                           "command buffers, slowest %.1f ms, %zu in flight\n",
                           g_window_busy * 1000.0, elapsed * 1000.0,
                           static_cast<unsigned long long>(g_window_count),
                           g_window_slowest * 1000.0, g_inflight.size());
              g_window_busy = g_window_slowest = 0.0;
              g_window_count = 0;
              g_window_start = Clock::now();
          }
      }
      auto it = g_inflight.find(serial);
      if (it == g_inflight.end()) return;
      static const double slow_seconds = [] {
          const char* text = switches::graphics_metal::gpu_watch_slow_ms.c_str();
          return text != nullptr ? std::atof(text) / 1000.0 : 1.0;
      }();
      if (gpu_seconds > slow_seconds ||
          done.status == MTLCommandBufferStatusError) {
          // A failed buffer names Metal's reason (MTLCommandBufferError:
          // timeout, page fault, invalid resource...), else only "status=5".
          NSError* error = done.error;
          std::fprintf(stderr,
                       "[metal] slow/failed command buffer #%llu: gpu=%.2f s "
                       "status=%ld error=%ld (%s). Contents: %s\n",
                       static_cast<unsigned long long>(serial), gpu_seconds,
                       static_cast<long>(done.status),
                       error != nil ? static_cast<long>(error.code) : 0L,
                       error != nil ? error.localizedDescription.UTF8String : "",
                       it->second.summary.str().c_str());
      }
      if (it->second.buffer != nullptr) CFRelease(it->second.buffer);
      for (const EventWait& wait : it->second.waits) {
          if (wait.event != nullptr) CFRelease(wait.event);
      }
      finished = g_inflight.extract(it);
    }];
    return serial;
}

void commit_with_timeline(id<MTLCommandBuffer> buffer, u64 serial,
                          double enqueue_time, std::array<char, 121> label) {
    if (serial == 0) {
        std::lock_guard<std::mutex> lock(g_mutex);
        serial = g_next_serial++;
    }
    __block double commit_time = 0.0;
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
      const double complete_time = gpu_busy_clock_s();
      const bool explicitly_enqueued = enqueue_time != 0.0;
      std::fprintf(stderr,
                   "[gpu-timeline] serial=%llu queue=%p enqueue=%.9f explicit_enqueue=%u "
                   "commit=%.9f gpu_start=%.9f gpu_end=%.9f complete=%.9f status=%ld label=%s\n",
                   static_cast<unsigned long long>(serial),
                   (__bridge void*)done.commandQueue,
                   explicitly_enqueued ? enqueue_time : commit_time,
                   static_cast<unsigned>(explicitly_enqueued), commit_time,
                   done.GPUStartTime, done.GPUEndTime, complete_time,
                   static_cast<long>(done.status), label.data());
    }];
    commit_time = gpu_busy_clock_s();
    [buffer commit];
}

}  // namespace

void enqueue(void* command_buffer) {
    id<MTLCommandBuffer> buffer = (__bridge id<MTLCommandBuffer>)command_buffer;
    if (timeline_enabled() && buffer != nil) [[unlikely]] {
        const double enqueue_time = gpu_busy_clock_s();
        [buffer enqueue];
        // The submit thread records this before publishing the buffer to a lane.
        objc_setAssociatedObject(buffer, &g_enqueue_time_key, @(enqueue_time),
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return;
    }
    [buffer enqueue];
}

namespace {
std::atomic<u64> g_commits{0};
}

u64 commits() noexcept { return g_commits.load(std::memory_order_relaxed); }

void track_and_commit(void* command_buffer, Summary summary,
                      std::vector<EventWait> waits) {
    g_commits.fetch_add(1, std::memory_order_relaxed);
    id<MTLCommandBuffer> buffer = (__bridge id<MTLCommandBuffer>)command_buffer;
    if (timeline_enabled() && buffer != nil) [[unlikely]] {
        std::array<char, 121> label{};
        std::snprintf(label.data(), label.size(), "%.120s",
                      summary.empty() ? "-" : summary.str().c_str());
        NSNumber* enqueue_time = objc_getAssociatedObject(buffer, &g_enqueue_time_key);
        const u64 serial = track(command_buffer, std::move(summary), std::move(waits));
        commit_with_timeline(buffer, serial, enqueue_time.doubleValue, label);
        return;
    }
    track(command_buffer, std::move(summary), std::move(waits));
    [buffer commit];
}

}  // namespace vitreo::graphics::gpu_watch
