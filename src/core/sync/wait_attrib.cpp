// SPDX-License-Identifier: LGPL-2.1-only

/// @file wait_attrib.cpp
/// @brief VITREO_WAIT_ATTRIB: blocking-wait attribution (wait_attrib.hpp).

#include "core/sync/wait_attrib.hpp"

#include "core/sync/core_sync_switches.hpp"

#include <pthread.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <unordered_map>

namespace vitreo::ntsync::wait_attrib {

std::atomic<bool> g_on{switches::core_sync::wait_attrib.enabled()};

namespace {

using Clock = std::chrono::steady_clock;

struct ThreadName {
    std::string name;
    std::uint32_t guest_tid{0};
    std::uint64_t host_tid{0};
};

struct State {
    std::mutex mutex;
    std::vector<ThreadName> threads{ThreadName{"none", 0, 0}};  // id 0
    /// key: waiter << 40 | kind << 32 | signaller
    std::unordered_map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>> buckets;
    Clock::time_point window_start{Clock::now()};
};

State& state() {
    // Leaked: waits and signals run until process exit.
    static State* s = new State();
    return *s;
}

struct Self {
    std::uint32_t id{0};
    Clock::time_point named{};
    Role role{Role::None};
};
thread_local Self t_self;

std::string host_name_now() {
    char buffer[64] = {};
    (void)pthread_getname_np(pthread_self(), buffer, sizeof(buffer));
    return buffer;
}

std::string display(const ThreadName& t) {
    if (!t.name.empty()) return t.name;
    if (t.guest_tid != 0) return "tid" + std::to_string(t.guest_tid);
    return "host" + std::to_string(t.host_tid);
}

const char* kind_name(std::uint8_t kind) {
    switch (kind) {
    case 0: return "event";
    case 1: return "mutex";
    case 2: return "semaphore";
    case 3: return "timer";
    case 16 + static_cast<int>(Role::Thread): return "thread";
    case 16 + static_cast<int>(Role::GpuFenceEvent): return "gpu-fence-event";
    case 16 + static_cast<int>(Role::SwapchainWaitable): return "swapchain-waitable";
    default: return "?";
    }
}

std::vector<Entry> entries_locked(State& s) {
    std::vector<Entry> out;
    out.reserve(s.buckets.size());
    for (const auto& [key, value] : s.buckets) {
        const auto waiter = static_cast<std::uint32_t>(key >> 40);
        const auto kind = static_cast<std::uint8_t>((key >> 32) & 0xFF);
        const auto signaller = static_cast<std::uint32_t>(key & 0xFFFFFFFFu);
        Entry e;
        e.waiter = waiter < s.threads.size() ? display(s.threads[waiter]) : "?";
        e.kind = kind_name(kind);
        e.signaller = signaller == 0 ? std::string("timeout")
                      : signaller < s.threads.size() ? display(s.threads[signaller])
                                                     : std::string("?");
        e.ms = static_cast<double>(value.first) / 1e6;
        e.count = value.second;
        // Threads with the same name (a pool, or a name reused after a thread
        // exits) are one row.
        const auto same = std::find_if(out.begin(), out.end(), [&](const Entry& o) {
            return o.waiter == e.waiter && o.kind == e.kind && o.signaller == e.signaller;
        });
        if (same != out.end()) {
            same->ms += e.ms;
            same->count += e.count;
            continue;
        }
        out.push_back(std::move(e));
    }
    std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.ms > b.ms; });
    return out;
}

}  // namespace

void set_enabled_for_testing(bool enabled) {
    State& s = state();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.buckets.clear();
        s.window_start = Clock::now();
    }
    g_on.store(enabled, std::memory_order_relaxed);
}

std::uint32_t self_id(std::uint32_t guest_tid) {
    const Clock::time_point now = Clock::now();
    if (t_self.id != 0 && now - t_self.named < std::chrono::seconds(1)) return t_self.id;
    // First use, or a name that may have changed (SetThreadDescription after
    // the thread started).
    std::string name = host_name_now();
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (t_self.id == 0) {
        ThreadName entry;
        std::uint64_t host = 0;
        (void)pthread_threadid_np(nullptr, &host);
        entry.host_tid = host;
        s.threads.push_back(std::move(entry));
        t_self.id = static_cast<std::uint32_t>(s.threads.size() - 1);
    }
    ThreadName& entry = s.threads[t_self.id];
    entry.name = std::move(name);
    if (guest_tid != 0) entry.guest_tid = guest_tid;
    t_self.named = now;
    return t_self.id;
}

Role current_role() noexcept { return t_self.role; }

RoleScope::RoleScope(Role role) noexcept : m_previous(t_self.role) { t_self.role = role; }
RoleScope::~RoleScope() { t_self.role = m_previous; }

std::uint8_t kind_code(std::uint8_t obj_type, Role role) noexcept {
    return role != Role::None ? static_cast<std::uint8_t>(16 + static_cast<int>(role)) : obj_type;
}

void record(std::uint32_t waiter, std::uint8_t kind, std::uint32_t signaller,
            std::uint64_t waited_ns) {
    State& s = state();
    std::vector<Entry> print;
    double seconds = 0;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto& bucket = s.buckets[(std::uint64_t{waiter} << 40) | (std::uint64_t{kind} << 32) |
                                 signaller];
        bucket.first += waited_ns;
        bucket.second += 1;
        const Clock::time_point now = Clock::now();
        const auto elapsed = now - s.window_start;
        if (elapsed >= std::chrono::seconds(1)) {
            seconds = std::chrono::duration<double>(elapsed).count();
            print = entries_locked(s);
            s.buckets.clear();
            s.window_start = now;
        }
    }
    if (!print.empty()) {
        // Parsed once, at the first print (FirstUse switch).
        static const std::vector<std::string> focus =
            parse_thread_list(switches::core_sync::wait_attrib_threads.c_str());
        for (const std::string& line : format_window(print, seconds, focus)) {
            std::fprintf(stderr, "%s\n", line.c_str());
        }
    }
}

std::vector<Entry> snapshot() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return entries_locked(s);
}

namespace {

/// The global line: the header counts @p buckets buckets and @p total_ms in
/// all; the items are the first @p top of @p shown.
std::string global_line(const std::vector<Entry>& shown, double seconds, std::size_t buckets,
                        double total_ms, std::size_t top) {
    char head[96];
    std::snprintf(head, sizeof(head), "[wait-attrib] window=%.2fs buckets=%zu total=%.1fms/s top:",
                  seconds, buckets, seconds > 0 ? total_ms / seconds : 0.0);
    std::string line = head;
    for (std::size_t i = 0; i < shown.size() && i < top; ++i) {
        const Entry& e = shown[i];
        char item[64];
        std::snprintf(item, sizeof(item), " %.1fms/s (n=%llu);",
                      seconds > 0 ? e.ms / seconds : 0.0,
                      static_cast<unsigned long long>(e.count));
        line += " " + e.waiter + " <- " + e.kind + " <- " + e.signaller + item;
    }
    if (!line.empty() && line.back() == ';') line.pop_back();
    return line;
}

double total_ms(const std::vector<Entry>& entries) {
    double total = 0;
    for (const Entry& e : entries) total += e.ms;
    return total;
}

}  // namespace

std::string format_line(const std::vector<Entry>& entries, double seconds, std::size_t top) {
    return global_line(entries, seconds, entries.size(), total_ms(entries), top);
}

std::vector<std::string> parse_thread_list(const char* text) {
    std::vector<std::string> out;
    if (text == nullptr) return out;
    const std::string all(text);
    std::size_t start = 0;
    while (start <= all.size()) {
        std::size_t end = all.find(',', start);
        if (end == std::string::npos) end = all.size();
        std::size_t a = start;
        std::size_t b = end;
        while (a < b && (all[a] == ' ' || all[a] == '\t')) ++a;
        while (b > a && (all[b - 1] == ' ' || all[b - 1] == '\t')) --b;
        if (b > a) out.push_back(all.substr(a, b - a));
        start = end + 1;
    }
    return out;
}

bool is_focus(const std::string& waiter, const std::vector<std::string>& focus) {
    for (const std::string& prefix : focus) {
        if (waiter.compare(0, prefix.size(), prefix) == 0) return true;
    }
    return false;
}

std::vector<std::string> format_window(const std::vector<Entry>& entries, double seconds,
                                       const std::vector<std::string>& focus,
                                       std::size_t per_thread) {
    std::vector<std::string> lines;
    // Global line: drop idle polling (timeouts) unless a focus thread waited.
    std::vector<Entry> global;
    global.reserve(entries.size());
    for (const Entry& e : entries) {
        if (e.signaller == "timeout" && !is_focus(e.waiter, focus)) continue;
        global.push_back(e);
    }
    lines.push_back(global_line(global, seconds, entries.size(), total_ms(entries), 5));
    if (focus.empty()) return lines;
    // Per focus waiter, in order of its total wait.
    std::vector<std::pair<std::string, double>> waiters;
    for (const Entry& e : entries) {
        if (!is_focus(e.waiter, focus)) continue;
        auto it = std::find_if(waiters.begin(), waiters.end(),
                               [&](const auto& w) { return w.first == e.waiter; });
        if (it == waiters.end()) {
            waiters.emplace_back(e.waiter, e.ms);
        } else {
            it->second += e.ms;
        }
    }
    std::stable_sort(waiters.begin(), waiters.end(),
                     [](const auto& a, const auto& b) { return a.second > b.second; });
    for (const auto& [name, waiter_ms] : waiters) {
        char head_buf[64];
        std::snprintf(head_buf, sizeof(head_buf), " total=%.1fms/s top:",
                      seconds > 0 ? waiter_ms / seconds : 0.0);
        std::string line = "[wait-attrib] thread=\"" + name + "\"" + head_buf;
        std::size_t shown = 0;
        for (const Entry& e : entries) {  // already largest first
            if (e.waiter != name) continue;
            if (shown++ == per_thread) break;
            char item[64];
            std::snprintf(item, sizeof(item), " %.1fms/s (n=%llu);",
                          seconds > 0 ? e.ms / seconds : 0.0,
                          static_cast<unsigned long long>(e.count));
            line += " " + e.kind + " <- " + e.signaller + item;
        }
        if (line.back() == ';') line.pop_back();
        lines.push_back(std::move(line));
    }
    return lines;
}

}  // namespace vitreo::ntsync::wait_attrib
