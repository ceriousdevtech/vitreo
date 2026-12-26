// SPDX-License-Identifier: LGPL-2.1-only

/// @file wait_trace.cpp
/// @brief The recorder behind include/vitreo/wait_trace.hpp.
///
/// File, little endian: Header, then for each thread a ThreadHeader followed
/// by its events in the order they ended, then a u64 count of Name records.

#include <vitreo/wait_trace.hpp>

#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace vitreo::diagnostics::wait_trace {
namespace {

/// mach_absolute_time runs at 24 MHz on Apple silicon, 1 GHz on Intel.
u64 ticks_per_second() noexcept {
    static const u64 rate = [] {
        mach_timebase_info_data_t base{};
        (void)::mach_timebase_info(&base);
        return base.numer == 0 ? u64{24'000'000} : 1'000'000'000ull * base.denom / base.numer;
    }();
    return rate;
}
std::atomic<u64> g_shortest{120};       // 5 us
std::atomic<u64> g_same_yield_run{1200};  // 50 us between two yields of a run
constexpr u32 kEvents = 1u << 18;  // memory is touched as it fills
constexpr int kLongestSeconds = 30;

struct Header {
    char magic[4]{'V', 'W', 'T', '2'};
    u32 threads{0};
    u64 began{0};
    u64 ended{0};
    /// std::chrono::steady_clock at `began`, the t_ms= of the meter lines.
    u64 began_steady_ns{0};
    u64 ticks_per_second{0};
};

struct ThreadHeader {
    u32 number{0};
    u32 events{0};
    u64 host_tid{0};
    u64 dropped{0};
    char name[64]{};
    char start[64]{};  ///< where its guest code began
};

struct Name {
    u64 object{0};
    char text[120]{};
};
/// Names that are no object's: the program's load address less its linked one,
/// and how many cores are slow ones (Apple numbers those first).
constexpr u64 kImageName = 0;
constexpr u64 kSlowCoresName = 1;

struct Ring {
    u32 number{0};
    u64 host_tid{0};
    char name[64]{};
    u64 start{0};
    u32 last_reason{0};  ///< t_reasons at its last wait
    u64 short_ticks{0};  ///< of waits left out since its last event
    std::atomic<u32> session{0};
    std::atomic<u32> count{0};
    std::atomic<u64> dropped{0};
    Event* events{nullptr};
};

struct State {
    std::mutex mutex;
    std::vector<Ring*> rings;  // number - 1 is the index
    u64 began{0};
    u64 began_steady_ns{0};
    u32 files{0};
    std::mutex names_mutex;
    std::unordered_map<u64, std::string> names;
    std::function<std::string(u64)> name_of;
};

State& state() {
    static State* s = new State();  // leaked: threads record until exit
    return *s;
}

std::atomic<u32> g_session{0};
std::atomic<u64> g_stop_at{0};
thread_local Ring* t_ring = nullptr;
thread_local Reason::Value t_reason{};
thread_local u32 t_reasons = 0;  ///< Reasons this thread has entered
thread_local u64 t_start = 0;
thread_local u32 t_translating = 0;

/// Who signalled what last. A slot shared by two keys loses the older one,
/// which then reads as "unknown", never as somebody else.
struct SignalSlot {
    std::atomic<u64> key{0};
    std::atomic<u64> ticks{0};
    std::atomic<u32> thread{0};
};
std::array<SignalSlot, 16384> g_signals;

SignalSlot& slot_of(u64 key) noexcept {
    return g_signals[(key * 0x9E3779B97F4A7C15ull) >> 50];
}

/// The core this thread runs on, and 1; 0 when the host does not say.
u8 core_now() noexcept {
    size_t core = 0;
    return ::pthread_cpu_number_np(&core) == 0 && core < 255 ? static_cast<u8>(core + 1) : u8{0};
}

/// Thread numbers past the field's range read as "unknown".
u16 number_in_file(u32 thread) noexcept {
    return thread <= 0xFFFF ? static_cast<u16>(thread) : u16{0};
}

u64 cpu_now() noexcept { return ::clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }

/// This thread's ring, empty at its first event of a recording.
Ring* ring() noexcept {
    const u32 session = g_session.load(std::memory_order_acquire);
    Ring* r = t_ring;
    if (r != nullptr && r->session.load(std::memory_order_relaxed) == session) return r;
    if (r == nullptr) {
        void* memory = ::mmap(nullptr, sizeof(Event) * kEvents, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (memory == MAP_FAILED) return nullptr;
        r = new Ring();
        r->events = static_cast<Event*>(memory);
        (void)::pthread_threadid_np(nullptr, &r->host_tid);
        r->start = t_start;
        State& s = state();
        const std::lock_guard<std::mutex> lock(s.mutex);
        s.rings.push_back(r);
        r->number = static_cast<u32>(s.rings.size());
        t_ring = r;
    }
    (void)::pthread_getname_np(::pthread_self(), r->name, sizeof(r->name));
    r->count.store(0, std::memory_order_relaxed);
    r->dropped.store(0, std::memory_order_relaxed);
    r->short_ticks = 0;
    r->session.store(session, std::memory_order_release);
    return r;
}

void add(const Event& event) noexcept {
    Ring* const r = ring();
    if (r == nullptr) return;
    const u32 at = r->count.load(std::memory_order_relaxed);
    if (at == kEvents) {
        r->dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    r->events[at] = event;
    const u64 us = r->short_ticks * 1'000'000 / ticks_per_second();
    r->events[at].short_waits_us = static_cast<u16>(std::min<u64>(us, 0xFFFF));
    r->short_ticks = 0;
    r->count.store(at + 1, std::memory_order_release);
}

void begin(u64 stop_at) noexcept {
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    g_shortest.store(ticks_per_second() / 200'000, std::memory_order_relaxed);
    g_same_yield_run.store(ticks_per_second() / 20'000, std::memory_order_relaxed);
    {
        const std::lock_guard<std::mutex> names(s.names_mutex);
        s.names.clear();
    }
    s.began = now();
    s.began_steady_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    g_stop_at.store(stop_at, std::memory_order_relaxed);
    g_session.fetch_add(1, std::memory_order_acq_rel);
    g_on.store(true, std::memory_order_release);
}

template <usize Size>
void copy_text(char (&to)[Size], std::string_view text) noexcept {
    const usize length = std::min(text.size(), Size - 1);
    std::memcpy(to, text.data(), length);
    to[length] = 0;
}

/// Asked for before the recorder's lock is held: it takes the loader's.
std::unordered_map<u64, std::string> start_names() {
    State& s = state();
    std::vector<u64> starts;
    std::function<std::string(u64)> name_of;
    {
        const std::lock_guard<std::mutex> lock(s.mutex);
        for (const Ring* r : s.rings) {
            if (r->start != 0) starts.push_back(r->start);
        }
        const std::lock_guard<std::mutex> names(s.names_mutex);
        name_of = s.name_of;
    }
    std::unordered_map<u64, std::string> named;
    if (!name_of) return named;
    for (const u64 start : starts) {
        if (!named.contains(start)) named.emplace(start, name_of(start));
    }
    return named;
}

bool write_names(std::FILE* file) {
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.names_mutex);
    const u64 count = s.names.size() + 2;
    bool ok = std::fwrite(&count, sizeof(count), 1, file) == 1;
    int slow_cores = 0;
    size_t size = sizeof(slow_cores);
    (void)::sysctlbyname("hw.perflevel1.logicalcpu", &slow_cores, &size, nullptr, 0);
    Name cores;
    cores.object = kSlowCoresName;
    std::snprintf(cores.text, sizeof(cores.text), "%d", slow_cores);
    ok = ok && std::fwrite(&cores, sizeof(cores), 1, file) == 1;
    Name image;
    image.object = kImageName;
    std::snprintf(image.text, sizeof(image.text), "%llx",
                  static_cast<unsigned long long>(::_dyld_get_image_vmaddr_slide(0)));
    ok = ok && std::fwrite(&image, sizeof(image), 1, file) == 1;
    for (const auto& [object, text] : s.names) {
        Name one;
        one.object = object;
        copy_text(one.text, text);
        ok = ok && std::fwrite(&one, sizeof(one), 1, file) == 1;
    }
    return ok;
}

/// After g_on is off. A thread inside a hook may still finish its event;
/// count is read once, so the file never names an event it does not hold.
bool write_file(const char* path, u64& events, u64& dropped) {
    const std::unordered_map<u64, std::string> starts = start_names();
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    std::FILE* const file = std::fopen(path, "wb");
    if (file == nullptr) return false;
    const u32 session = g_session.load(std::memory_order_relaxed);
    Header header;
    header.began = s.began;
    header.ended = now();
    header.began_steady_ns = s.began_steady_ns;
    header.ticks_per_second = ticks_per_second();
    for (const Ring* r : s.rings) {
        header.threads += r->session.load(std::memory_order_acquire) == session;
    }
    bool ok = std::fwrite(&header, sizeof(header), 1, file) == 1;
    u32 written = 0;
    for (const Ring* r : s.rings) {
        if (r->session.load(std::memory_order_acquire) != session || written == header.threads) continue;
        ++written;
        ThreadHeader t;
        t.number = r->number;
        t.events = r->count.load(std::memory_order_acquire);
        t.host_tid = r->host_tid;
        t.dropped = r->dropped.load(std::memory_order_relaxed);
        std::memcpy(t.name, r->name, sizeof(t.name));
        if (const auto start = starts.find(r->start); start != starts.end()) {
            copy_text(t.start, start->second);
        }
        ok = ok && std::fwrite(&t, sizeof(t), 1, file) == 1 &&
             (t.events == 0 || std::fwrite(r->events, sizeof(Event), t.events, file) == t.events);
        events += t.events;
        dropped += t.dropped;
    }
    ok = ok && write_names(file);
    return std::fclose(file) == 0 && ok;
}

void finish() {
    std::thread([] {
        // Threads that saw the recording on finish their event meanwhile.
        ::usleep(100'000);
        char path[96];
        std::snprintf(path, sizeof(path), "/tmp/vitreo-wait-trace.%d.%u.bin",
                      static_cast<int>(::getpid()), ++state().files);
        u64 events = 0;
        u64 dropped = 0;
        const bool ok = write_file(path, events, dropped);
        std::fprintf(stderr, "[wait-trace] %s %s: %llu events, %llu dropped\n",
                     ok ? "wrote" : "could not write", path,
                     static_cast<unsigned long long>(events),
                     static_cast<unsigned long long>(dropped));
    }).detach();
}

/// The marker's number of seconds, 0 when there is no marker.
int asked_seconds() noexcept {
    static const std::string marker = "/tmp/vitreo-wait-trace." + std::to_string(::getpid());
    if (::access(marker.c_str(), F_OK) != 0) return 0;
    int seconds = 0;
    if (std::FILE* const file = std::fopen(marker.c_str(), "r")) {
        char text[16] = {};
        if (std::fgets(text, sizeof(text), file) != nullptr) seconds = std::atoi(text);
        std::fclose(file);
    }
    if (::unlink(marker.c_str()) != 0) return 0;  // else it would start again
    return seconds <= 0 ? 10 : std::min(seconds, kLongestSeconds);
}

}  // namespace

u64 now() noexcept { return ::mach_absolute_time(); }

void signalled(const void* key) noexcept { signalled(reinterpret_cast<u64>(key)); }

void signalled(u64 key) noexcept {
    const Ring* const r = ring();
    if (r == nullptr) return;
    SignalSlot& slot = slot_of(key);
    slot.key.store(0, std::memory_order_release);
    slot.ticks.store(now(), std::memory_order_relaxed);
    slot.thread.store(r->number, std::memory_order_relaxed);
    slot.key.store(key, std::memory_order_release);
}

Wake last_signal(u64 key, u64 began) noexcept {
    const SignalSlot& slot = slot_of(key);
    if (slot.key.load(std::memory_order_acquire) != key) return {};
    const Wake wake{slot.ticks.load(std::memory_order_relaxed),
                    slot.thread.load(std::memory_order_relaxed)};
    std::atomic_thread_fence(std::memory_order_acquire);
    if (slot.key.load(std::memory_order_relaxed) != key || wake.ticks < began) return {};
    return wake;
}

void waited(Kind kind, u64 object, u64 began, Wake wake, End end) noexcept {
    const u64 ended = now();
    const int error = errno;  // the wait's own result
    if (ended - began < g_shortest.load(std::memory_order_relaxed)) {
        if (Ring* const r = ring(); r != nullptr) r->short_ticks += ended - began;
        errno = error;
        return;
    }
    if (Ring* const r = ring(); r != nullptr) {
        // A wait that ended without its object (a bounded park, another
        // fence's wake) and went on is one wait. Two Sleeps are two: a thread
        // that polls looks at something in between.
        const u32 count = r->count.load(std::memory_order_relaxed);
        Event* const last = count != 0 ? &r->events[count - 1] : nullptr;
        const bool same = kind != Kind::Sleep || r->last_reason == t_reasons;
        r->last_reason = t_reasons;
        if (last != nullptr && last->kind == kind && last->object == object && last->waker == 0 && same &&
            began - last->ended < g_same_yield_run.load(std::memory_order_relaxed)) {
            last->ended = ended;
            last->woken = wake.ticks;
            last->waker = number_in_file(wake.thread);
            last->core = core_now();
            last->end = end;
            last->cpu_ns = cpu_now();
        } else {
            add({began, ended, object, wake.ticks, cpu_now(), number_in_file(wake.thread), core_now(), 0, kind, end});
        }
    }
    errno = error;
}

void yielded(u64 began) noexcept {
    Ring* const r = ring();
    if (r == nullptr) return;
    const u64 ended = now();
    const u32 count = r->count.load(std::memory_order_relaxed);
    if (count != 0) {
        Event& last = r->events[count - 1];
        if (last.kind == Kind::Yield && began - last.ended < g_same_yield_run.load(std::memory_order_relaxed)) {
            last.ended = ended;
            last.cpu_ns = cpu_now();
            ++last.object;
            return;
        }
    }
    add({began, ended, 1, 0, cpu_now(), 0, core_now(), 0, Kind::Yield, End::Unknown});
}

void mark(Kind kind, u64 object) noexcept {
    const u64 at = now();
    add({at, at, object, 0, cpu_now(), 0, core_now(), 0, kind, End::Unknown});
}

void gpu_ran(u64 number, double start, double end) noexcept {
    const auto ticks = [](double seconds) {
        return static_cast<u64>(seconds * static_cast<double>(ticks_per_second()));
    };
    add({ticks(start), ticks(end), number, now(), cpu_now(), 0, 0, 0, Kind::GpuRun, End::Unknown});
}

void name(u64 object, std::string_view text) noexcept {
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.names_mutex);
    s.names.try_emplace(object, text);
}

void guest_thread(u64 start) noexcept {
    t_start = start;
    if (t_ring != nullptr) t_ring->start = start;
}

void set_symbolizer(std::function<std::string(u64)> name_of) {
    State& s = state();
    const std::lock_guard<std::mutex> lock(s.names_mutex);
    s.name_of = std::move(name_of);
}

void frame() noexcept {
    if (on()) [[unlikely]] mark(Kind::Present, 0);
}

void poll() noexcept {
    if (on()) {
        u64 stop_at = g_stop_at.load(std::memory_order_relaxed);
        if (stop_at != 0 && now() >= stop_at &&
            g_stop_at.compare_exchange_strong(stop_at, 0, std::memory_order_relaxed)) {
            g_on.store(false, std::memory_order_release);
            finish();
        }
        return;
    }
    if (const int seconds = asked_seconds(); seconds != 0) {
        std::fprintf(stderr, "[wait-trace] recording %d s\n", seconds);
        begin(now() + static_cast<u64>(seconds) * ticks_per_second());
    }
}

Reason::Value Reason::current() noexcept { return t_reason; }

void Reason::enter(Kind kind, u64 object, u64 key) noexcept {
    m_outer = t_reason;
    m_entered = true;
    ++t_reasons;
    t_reason = {kind, object, key, true};
}

void Reason::leave() noexcept { t_reason = m_outer; }

void Span::end() noexcept {
    // A lock taken again after a wait is not what the wait was for.
    const Reason::Value why = m_kind == Kind::HostLock ? Reason::Value{} : t_reason;
    const u64 key = why.set && why.key != 0 ? why.key : m_key;
    waited(why.set ? why.kind : m_kind, why.set ? why.object : m_key, m_began,
           last_signal(key, m_began), m_end);
}

void Span::note(int result) noexcept {
    m_end = result < 0 && errno == ETIMEDOUT ? End::TimedOut : End::Signalled;
}

void Translating::enter() noexcept {
    m_entered = true;
    if (t_translating++ == 0) m_began = now();
}

void Translating::leave() noexcept {
    if (--t_translating != 0) return;
    Ring* const r = ring();
    if (r == nullptr) return;
    const u64 ended = now();
    const u32 count = r->count.load(std::memory_order_relaxed);
    if (count != 0) {
        Event& last = r->events[count - 1];
        if (last.kind == Kind::Translate &&
            m_began - last.ended < g_same_yield_run.load(std::memory_order_relaxed)) {
            last.ended = ended;
            last.object += m_blocks;
            last.woken += ended - m_began;
            last.cpu_ns = cpu_now();
            return;
        }
    }
    add({m_began, ended, m_blocks, ended - m_began, cpu_now(), 0, core_now(), 0, Kind::Translate, End::Unknown});
}

void start_for_testing() noexcept { begin(0); }

bool stop_for_testing(const char* path) {
    g_on.store(false, std::memory_order_release);
    u64 events = 0;
    u64 dropped = 0;
    return write_file(path, events, dropped);
}

}  // namespace vitreo::diagnostics::wait_trace
