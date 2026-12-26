// SPDX-License-Identifier: LGPL-2.1-only

/// @file compat_capture.cpp
/// @brief See compat_capture.hpp.

#include "compat_capture.hpp"

#include "winapi/kernel32/kernel32_switches.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <atomic>
#include <map>
#include <mutex>
#include <fstream>
#include <sstream>
#include <string>
#include <pthread.h>
#include <sys/time.h>
#include <unistd.h>

namespace vitreo::winapi::inline ntdll::capture {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

const char* host_name() {
    const char* n = ::getprogname();
    return n != nullptr ? n : "vitreo";
}

std::string trim(std::string_view s) {
    usize b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

/// Settings from the capture file, the guest image name, and the derived
/// per-process answers. Guarded by mu; the hot checks read the atomics.
struct State {
    std::mutex mu;
    std::map<std::string, std::string> file;
    std::string guest_image;
    bool dir_known{false};
    std::string dir;
    std::atomic<int> opens{-1};
    bool pipe_known{false};
    std::string pipe_needle;
};

State& state() {
    static State st;
    return st;
}

const char* env_for(std::string_view key) {
    if (key == "dir") return switches::kernel32::capture_dir.c_str();
    if (key == "opens") return switches::kernel32::capture_opens.enabled() ? "1" : nullptr;
    if (key == "pipe") return switches::kernel32::capture_pipe.c_str();
    if (key == "process") return switches::kernel32::capture_process.c_str();
    const std::string name = "VITREO_CAPTURE_" + [&] {
        std::string up(key);
        for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return up;
    }();
    return std::getenv(name.c_str());
}

std::string setting_locked(State& st, std::string_view key) {
    const char* env = env_for(key);
    if (env != nullptr && *env != 0) return env;
    auto it = st.file.find(std::string(key));
    return it != st.file.end() ? it->second : std::string{};
}

const std::string& dir_locked(State& st) {
    if (st.dir_known) return st.dir;
    st.dir_known = true;
    const std::string d = setting_locked(st, "dir");
    if (d.empty()) return st.dir;
    if (!process_matches(setting_locked(st, "process"), host_name(), st.guest_image)) {
        return st.dir;
    }
    st.dir = d;
    return st.dir;
}

/// The name a capture log carries: the guest image when known (app.exe),
/// else the host process name.
std::string log_name() {
    State& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    return st.guest_image.empty() ? std::string(host_name()) : st.guest_image;
}

struct Log {
    std::mutex mu;
    FILE* file{nullptr};
};

FILE* open_log(const char* kind) {
    const std::string path = directory() + "/" + log_name() + "." +
                             std::to_string(static_cast<long long>(::getpid())) +
                             "." + kind + ".log";
    FILE* f = std::fopen(path.c_str(), "a");
    if (f == nullptr) {
        std::fprintf(stderr, "[capture] cannot open %s\n", path.c_str());
    }
    return f;
}

std::mutex g_logs_mu;
std::map<std::string, Log*> g_logs;

/// One log per kind (opens, pipe, apis, cpuid, ...), opened on first use.
Log& kind_log(const char* kind) {
    std::lock_guard<std::mutex> lk(g_logs_mu);
    Log*& log = g_logs[kind];
    if (log == nullptr) {
        log = new Log;  // lives for the process: records may come from any thread at exit
        log->file = open_log(kind);
    }
    return *log;
}

Log& opens_log() { return kind_log("opens"); }
Log& pipe_log() { return kind_log("pipe"); }

/// Close every log so the next record opens a new file (tests: each test
/// has its own directory).
void close_logs_for_tests() {
    std::lock_guard<std::mutex> lk(g_logs_mu);
    for (auto& [kind, log] : g_logs) {
        std::lock_guard<std::mutex> l2(log->mu);
        if (log->file != nullptr) std::fclose(log->file);
        log->file = nullptr;
    }
    g_logs.clear();  // the Log objects leak on purpose, as above
}

std::mutex g_sym_mu;
std::function<std::string(u64)> g_symbolizer;

std::mutex g_pipe_obj_mu;
std::map<u64, std::string> g_pipe_objs;

std::string name_of(u64 addr) {
    std::function<std::string(u64)> fn;
    {
        std::lock_guard<std::mutex> lk(g_sym_mu);
        fn = g_symbolizer;
    }
    std::string n = fn ? fn(addr) : std::string{};
    if (n.empty()) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "0x%llx", static_cast<unsigned long long>(addr));
        n = buf;
    }
    return n;
}

void stamp(FILE* f) {
    timeval tv{};
    ::gettimeofday(&tv, nullptr);
    tm t{};
    ::localtime_r(&tv.tv_sec, &t);
    std::fprintf(f, "%02d:%02d:%02d.%03d tid=%llu ", t.tm_hour, t.tm_min,
                 t.tm_sec, static_cast<int>(tv.tv_usec / 1000),
                 static_cast<unsigned long long>(::pthread_mach_thread_np(::pthread_self())));
}

} // namespace

void configure_from_text(std::string_view text, std::string_view guest_image_name) {
    State& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    st.file.clear();
    st.guest_image = std::string(guest_image_name);
    std::istringstream in{std::string(text)};
    std::string line;
    while (std::getline(in, line)) {
        const usize hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        const usize eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = lower(trim(std::string_view(line).substr(0, eq)));
        const std::string value = trim(std::string_view(line).substr(eq + 1));
        if (!key.empty()) st.file[key] = value;
    }
    st.dir_known = false;
    st.dir.clear();
    st.opens.store(-1);
    st.pipe_known = false;
}

void configure(std::string_view capsule_root, std::string_view guest_image_name) {
    std::string path;
    if (const char* p = std::getenv("VITREO_CAPTURE_CONFIG"); p != nullptr && *p != 0) {
        path = p;
    } else if (!capsule_root.empty()) {
        path = std::string(capsule_root) + "/vitreo-capture.conf";
    }
    std::string text;
    if (!path.empty()) {
        std::ifstream f(path);
        if (f) {
            std::ostringstream ss;
            ss << f.rdbuf();
            text = ss.str();
        }
    }
    configure_from_text(text, guest_image_name);
}

void set_guest_image_name(std::string_view guest_image_name) {
    State& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    st.guest_image = std::string(guest_image_name);
    st.dir_known = false;
    st.dir.clear();
    st.opens.store(-1);
    st.pipe_known = false;
}

void reset_for_tests() {
    configure_from_text({}, {});
    close_logs_for_tests();
    std::lock_guard<std::mutex> lk(g_pipe_obj_mu);
    g_pipe_objs.clear();
}

std::string setting(std::string_view key) {
    State& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    return setting_locked(st, lower(key));
}

std::string apply_cmdline_append(std::string cmdline) {
    const std::string add = setting("cmdline_append");
    const std::string match = setting("cmdline_append_match");
    if (add.empty() || match.empty() || cmdline.find(match) == std::string::npos) {
        return cmdline;
    }
    cmdline += ' ';
    cmdline += add;
    return cmdline;
}

const std::string& directory() {
    State& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    return dir_locked(st);
}

bool process_matches(std::string_view filter, std::string_view host,
                     std::string_view guest_image) {
    if (filter.empty()) return true;
    const std::string me = lower(host);
    const std::string image = lower(guest_image);
    const std::string list = lower(filter);
    usize start = 0;
    while (start <= list.size()) {
        usize end = list.find(',', start);
        if (end == std::string::npos) end = list.size();
        const std::string item = trim(std::string_view(list).substr(start, end - start));
        if (!item.empty() && (me.find(item) != std::string::npos ||
                              image.find(item) != std::string::npos)) {
            return true;
        }
        start = end + 1;
    }
    return false;
}

void write_line(const char* kind, std::string_view line) {
    if (directory().empty()) return;
    Log& log = kind_log(kind);
    if (log.file == nullptr) return;
    std::lock_guard<std::mutex> lk(log.mu);
    stamp(log.file);
    std::fwrite(line.data(), 1, line.size(), log.file);
    if (line.empty() || line.back() != '\n') std::fputc('\n', log.file);
    std::fflush(log.file);
}

namespace {
std::mutex g_watch_mu;
std::map<u64, std::string> g_watched;
} // namespace

bool file_watch_matches(std::string_view path) {
    if (path.empty() || directory().empty()) return false;
    const std::string list = lower(setting("files"));
    if (list.empty()) return false;
    const std::string p = lower(path);
    usize start = 0;
    while (start <= list.size()) {
        usize end = list.find(',', start);
        if (end == std::string::npos) end = list.size();
        const std::string item = trim(std::string_view(list).substr(start, end - start));
        if (!item.empty() && p.find(item) != std::string::npos) return true;
        start = end + 1;
    }
    return false;
}

void watch_handle(u64 handle, std::string_view path) {
    std::lock_guard<std::mutex> lk(g_watch_mu);
    g_watched[handle] = std::string(path);
}

bool watched_handle(u64 handle, std::string* path) {
    std::lock_guard<std::mutex> lk(g_watch_mu);
    auto it = g_watched.find(handle);
    if (it == g_watched.end()) return false;
    if (path != nullptr) *path = it->second;
    return true;
}

void unwatch_handle(u64 handle) {
    std::lock_guard<std::mutex> lk(g_watch_mu);
    g_watched.erase(handle);
}

bool opens_enabled() {
    State& st = state();
    int v = st.opens.load(std::memory_order_relaxed);
    if (v < 0) {
        std::lock_guard<std::mutex> lk(st.mu);
        const std::string o = lower(setting_locked(st, "opens"));
        v = (!dir_locked(st).empty() && !o.empty() && o != "0" && o != "off") ? 1 : 0;
        st.opens.store(v);
    }
    return v == 1;
}

bool pipe_enabled(std::string_view pipe_name) {
    if (pipe_name.empty()) return false;
    State& st = state();
    std::string needle;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        if (!st.pipe_known) {
            st.pipe_known = true;
            st.pipe_needle = dir_locked(st).empty() ? std::string{}
                                                    : lower(setting_locked(st, "pipe"));
        }
        needle = st.pipe_needle;
    }
    if (needle.empty()) return false;
    const std::string name = lower(pipe_name);
    usize start = 0;
    while (start <= needle.size()) {
        usize end = needle.find(',', start);
        if (end == std::string::npos) end = needle.size();
        const std::string item = trim(std::string_view(needle).substr(start, end - start));
        if (!item.empty() && name.find(item) != std::string::npos) return true;
        start = end + 1;
    }
    return false;
}

bool pipe_capture_on() {
    State& st = state();
    std::lock_guard<std::mutex> lk(st.mu);
    if (!st.pipe_known) {
        st.pipe_known = true;
        st.pipe_needle = dir_locked(st).empty() ? std::string{}
                                                : lower(setting_locked(st, "pipe"));
    }
    return !st.pipe_needle.empty();
}

usize pipe_dump_limit(usize len) {
    const std::string v = setting("pipe_bytes");
    const long n = v.empty() ? 256 : std::strtol(v.c_str(), nullptr, 0);
    if (n <= 0) return len;
    return std::min<usize>(len, static_cast<usize>(n));
}

void record_pipe_event(std::string_view line) {
    if (!pipe_capture_on()) return;
    Log& log = pipe_log();
    if (log.file == nullptr) return;
    std::lock_guard<std::mutex> lk(log.mu);
    stamp(log.file);
    std::fwrite(line.data(), 1, line.size(), log.file);
    if (line.empty() || line.back() != '\n') std::fputc('\n', log.file);
    std::fflush(log.file);
}


void note_pipe_object(u64 key, std::string_view label) {
    if (key == 0 || key == 0xffffffffull || key == ~0ull) return;
    std::lock_guard<std::mutex> lk(g_pipe_obj_mu);
    g_pipe_objs[key] = std::string(label);
}

bool pipe_object(u64 key, std::string* label) {
    if (key == 0) return false;
    std::lock_guard<std::mutex> lk(g_pipe_obj_mu);
    auto it = g_pipe_objs.find(key);
    if (it == g_pipe_objs.end()) return false;
    if (label != nullptr) *label = it->second;
    return true;
}

void forget_pipe_object(u64 key) {
    std::lock_guard<std::mutex> lk(g_pipe_obj_mu);
    g_pipe_objs.erase(key);
}

void record_open(const char* api, std::string_view path, u32 access, u32 share,
                 u32 disposition, u32 options, u64 result, u32 error,
                 u64 caller) {
    if (!opens_enabled()) return;
    if (result != 0 && result != 0xffffffffull && result != ~0ull &&
        file_watch_matches(path)) {
        watch_handle(result, path);
    }
    Log& log = opens_log();
    if (log.file == nullptr) return;
    const std::string who = name_of(caller);
    std::lock_guard<std::mutex> lk(log.mu);
    stamp(log.file);
    std::fprintf(log.file,
                 "%s \"%.*s\" access=0x%x share=0x%x disp=%u opts=0x%x -> "
                 "0x%llx err=0x%x caller=%s\n",
                 api, static_cast<int>(path.size()), path.data(), access, share,
                 disposition, options, static_cast<unsigned long long>(result),
                 error, who.c_str());
    std::fflush(log.file);
}

void record_pipe(const char* direction, std::string_view pipe_name,
                 u32 handle, const u8* data, usize len) {
    if (data == nullptr || len == 0 || !pipe_enabled(pipe_name)) return;
    Log& log = pipe_log();
    if (log.file == nullptr) return;
    std::lock_guard<std::mutex> lk(log.mu);
    stamp(log.file);
    const usize shown = pipe_dump_limit(len);
    std::fprintf(log.file, "%s pipe=\"%.*s\" h=0x%x len=%zu%s\n", direction,
                 static_cast<int>(pipe_name.size()), pipe_name.data(), handle,
                 len, shown < len ? " (truncated)" : "");
    for (usize row = 0; row < shown; row += 16) {
        std::fprintf(log.file, "  %06zx ", row);
        for (usize i = row; i < row + 16; ++i) {
            if (i < shown) std::fprintf(log.file, "%02x ", data[i]);
            else std::fputs("   ", log.file);
        }
        std::fputc(' ', log.file);
        for (usize i = row; i < row + 16 && i < shown; ++i) {
            std::fputc(std::isprint(data[i]) ? data[i] : '.', log.file);
        }
        std::fputc('\n', log.file);
    }
    std::fflush(log.file);
}

void set_symbolizer(std::function<std::string(u64)> fn) {
    std::lock_guard<std::mutex> lk(g_sym_mu);
    g_symbolizer = std::move(fn);
}

} // namespace vitreo::winapi::ntdll::capture
