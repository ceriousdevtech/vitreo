// SPDX-License-Identifier: LGPL-2.1-only
/// @file switch_registry.cpp
/// @brief Resolvers, parse rules, marker probing and enumeration for the
///        runtime switches declared in the `*_switches.def` tables.
///
/// Each parse rule reproduces one interpretation that raw getenv sites used
/// before the tables existed; the site a rule was taken from is named beside
/// it. Changing a rule changes every switch declared with it.

#include "vitreo/switch.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <mach/mach_time.h>
#include <sched.h>
#include <unistd.h>

namespace vitreo::switches {

namespace detail {

void invalid_switch_definition(const char* reason) noexcept {
    // Unreachable in a built program: every table row is constinit, so a bad
    // row fails to compile. This body exists for the linker.
    std::fprintf(stderr, "[switch] invalid switch definition: %s\n", reason);
    std::abort();
}

}  // namespace detail

namespace {

// -----------------------------------------------------------------------------
// Parse rules. @p v is the variable's text and is never null here.
// -----------------------------------------------------------------------------

[[nodiscard]] bool flag_rule(Rule rule, const char* v) noexcept {
    switch (rule) {
        case Rule::Present:
            // include/vitreo/common.hpp g_int3_nop: getenv(...) != nullptr.
            return true;
        case Rule::NonEmpty:
            // graphics/contracts/delta_record.hpp env_set.
            return v[0] != '\0';
        case Rule::First1:
            // core/memory/write_watch_traps.hpp VITREO_WRITE_WATCH_SUPERSET.
            return v[0] == '1';
        case Rule::NotFirst0:
            // core/memory/linear_reservation.cpp VITREO_LINEAR_CHECK_MAP_AT_TOP
            // (Default On); core/cpu/jit/stage_b1_inline_block_link.cpp
            // VITREO_JIT_EXIT_STATS.
            return v[0] != '0';
        case Rule::NonEmptyNotFirst0:
            // winapi/system/ntdll/sync/sync.cpp VITREO_THREAD_DIAG;
            // winapi/kernel32/filesystem/file_pipe_helpers.cpp pipe_diag_enabled.
            return v[0] != '\0' && v[0] != '0';
        case Rule::Not0Exact:
            // include/vitreo/common.hpp environment_flag_enabled.
            return !(v[0] == '0' && v[1] == '\0');
        case Rule::NotStr0NonEmpty:
            // winapi/graphics/d3d11/d3d11_pipeline_diag.cpp pipeline_trace_enabled.
            return v[0] != '\0' && std::strcmp(v, "0") != 0;
        case Rule::Not0OrOff:
            // core/memory/guest_image_registry.cpp VITREO_TRANSLATION_STORE
            // (Default On).
            return std::strcmp(v, "off") != 0 && std::strcmp(v, "0") != 0;
        case Rule::YesChar:
            // runtime/execution/native64_loop.cpp env_flag.
            return v[0] == '1' || v[0] == 'y' || v[0] == 'Y';
        case Rule::PcTraceTrue:
            // runtime/diagnostics/pc_trace.cpp pctrace_env_true (the helper
            // went away when its callers moved to the registry).
            return v[0] != '\0' && std::strcmp(v, "0") != 0 &&
                   std::strcmp(v, "false") != 0 && std::strcmp(v, "no") != 0;
        case Rule::Exactly1:
            // winapi/graphics/d3d11/d3d11_deferred.cpp
            // VITREO_D3D11_DEFERRED_RUN_PROFILE and _TRANSLATE_CENSUS;
            // winapi/graphics/common VITREO_D3D11_LOCK_FAMILIES,
            // VITREO_GRAPHICS_LOCK_RETRY and VITREO_LOCK_RANK_CHECK:
            // value != nullptr && strcmp(value, "1") == 0.
            return std::strcmp(v, "1") == 0;
        default:
            return false;
    }
}

/// @p ignored is set when the text was rejected, the Default used and the row
/// asks for a warning; the caller decides when to print it (warn_ignored).
/// The variable is present here, so every reading says so.
[[nodiscard]] IntegerReading integer_rule(const Info& info, const char* v,
                                          bool& ignored) noexcept {
    const IntegerReading fallback{info.default_value, false, true};
    ignored = false;
    switch (info.rule) {
        case Rule::Atoi:
            // winapi/graphics/d3d11/d3d11_dispatch.cpp VITREO_D3D11_DISPATCH_SYNC.
            return {static_cast<u64>(static_cast<i64>(std::atoi(v))), true, true};
        case Rule::U32Range: {
            // core/cpu/jit/translation_store.cpp env_u32. strtoul skips
            // leading white space and takes a sign, exactly as it did there.
            // Without a tag (SilentRange) nothing is printed, as at
            // runtime/diagnostics/hostcall_ring.cpp VITREO_HOSTCALL_DUMP_LIMIT
            // and VITREO_HOSTCALL_OUT_ARG, whose bounds are 64-bit.
            if (v[0] == '\0') return fallback;
            char* end = nullptr;
            const unsigned long n = std::strtoul(v, &end, 10);
            if (end != v && *end == '\0' && n >= info.range_lo &&
                n <= info.range_hi) {
                // n <= range_hi, which is a u32 for every U32Range row.
                return {static_cast<u64>(n), true, true};
            }
            ignored = info.warn_tag != nullptr;
            return fallback;
        }
        case Rule::U64Strtoull:
            // core/memory/host_memory_floor.cpp VITREO_MEMORY_FLOOR_MB (base
            // 10); core/memory/mem_watch.hpp VITREO_WATCH_VALUE (strtoul base
            // 0 behind an empty-is-zero guard, which strtoull("") also gives).
            return {static_cast<u64>(std::strtoull(v, nullptr, info.base)), true,
                    true};
        case Rule::U64Digits: {
            // winapi/networking/ws2_32/ws2_32_helpers.cpp env_u64_or.
            if (v[0] == '\0') return fallback;
            char* end = nullptr;
            const unsigned long long n = std::strtoull(v, &end, 10);
            if (end == v) return fallback;
            return {static_cast<u64>(n), true, true};
        }
        case Rule::Strtol:
            // graphics/metal/metal_submit_queue.mm, winapi/graphics/d3d9/
            // d3d9_cs.cpp, winapi/system/ntdll/sync/sync_wait_profile.cpp and
            // windowing/cocoa/cocoa_event_pump.mm VITREO_LONG_WAITS;
            // core/base/diagnostics.cpp VITREO_HEARTBEAT_MS:
            // std::strtol(e, nullptr, 10) of a present value.
            return {static_cast<u64>(static_cast<i64>(
                        std::strtol(v, nullptr, info.base))),
                    true, true};
        default:
            return fallback;
    }
}

/// The line env_u32 printed for a value it would not take. Only reached for
/// a row with a tag (integer_rule); a row without one is silent.
void warn_ignored(const Info& info, const char* v) noexcept {
    std::fprintf(stderr, "%s %s=%s IGNORED: expected %u..%u\n", info.warn_tag,
                 info.name, v, static_cast<u32>(info.range_lo),
                 static_cast<u32>(info.range_hi));
}

[[nodiscard]] bool file_exists(const char* path) noexcept {
    return path != nullptr && ::access(path, F_OK) == 0;
}

/// include/vitreo/common.hpp g_trace_enabled: the marker named after the
/// host process.
[[nodiscard]] bool progname_marker_exists(const char* format) noexcept {
    if (format == nullptr) return false;
    const char* name = ::getprogname();
    if (name == nullptr || name[0] == '\0') return false;
    // The format comes from a table row, so splice the name in by hand
    // rather than hand printf a non-literal format. Like the snprintf into
    // char[256] this replaces, an over-long path is truncated.
    const char* slot = std::strstr(format, "%s");
    if (slot == nullptr) return ::access(format, F_OK) == 0;
    char marker[256];
    std::snprintf(marker, sizeof(marker), "%.*s%s%s",
                  static_cast<int>(slot - format), format, name, slot + 2);
    return ::access(marker, F_OK) == 0;
}

/// mach_approximate_time ticks in @p milliseconds.
[[nodiscard]] u64 ticks_for(u32 milliseconds) noexcept {
    static const mach_timebase_info_data_t timebase = [] {
        mach_timebase_info_data_t info{};
        (void)mach_timebase_info(&info);
        if (info.numer == 0 || info.denom == 0) info = {125, 3};
        return info;
    }();
    return static_cast<u64>(milliseconds) * 1'000'000ull * timebase.denom /
           timebase.numer;
}

constinit std::atomic<Area*> g_areas{nullptr};

[[nodiscard]] const char* kind_name(Kind kind) noexcept {
    switch (kind) {
        case Kind::Flag: return "flag";
        case Kind::Integer: return "integer";
        case Kind::String: return "string";
        case Kind::Marker: return "marker";
        case Kind::PolledMarker: return "polled-marker";
    }
    return "?";
}

[[nodiscard]] const char* timing_name(Timing timing) noexcept {
    switch (timing) {
        case Timing::StaticInit: return "static-init";
        case Timing::FirstUse: return "first-use";
        case Timing::EveryCall: return "every-call";
    }
    return "?";
}

[[nodiscard]] const char* role_name(Role role) noexcept {
    switch (role) {
        case Role::User: return "user";
        case Role::ParentToChild: return "parent-to-child";
        case Role::SelfSet: return "self-set";
    }
    return "?";
}

}  // namespace

// -----------------------------------------------------------------------------
// Switch
// -----------------------------------------------------------------------------

const char* Switch::marker_path() const noexcept {
    const char* forced = m_marker_override.load(std::memory_order_relaxed);
    return forced != nullptr ? forced : m_info.marker_path;
}

namespace {
constinit std::atomic<bool> g_emitter_environment_frozen{false};
}  // namespace

void freeze_emitter_environment() noexcept {
    g_emitter_environment_frozen.store(true, std::memory_order_release);
}

bool emitter_environment_frozen() noexcept {
    return g_emitter_environment_frozen.load(std::memory_order_acquire);
}

void thaw_emitter_environment_for_test() noexcept {
    g_emitter_environment_frozen.store(false, std::memory_order_release);
    for_each([](const Switch& sw, const char*, void*) { sw.forget_frozen_reading(); },
             nullptr);
}

bool Switch::read_flag_now() const noexcept {
    // Frozen (freeze_emitter_environment): no getenv once read. A marker can
    // still be created mid-run, so a switch with one is always re-read.
    const bool freezable = m_info.emitter_affecting &&
                           m_info.role == Role::User &&
                           m_info.marker == MarkerKind::None;
    if (freezable &&
        g_emitter_environment_frozen.load(std::memory_order_relaxed)) {
        const u8 frozen = m_frozen.load(std::memory_order_relaxed);
        if (frozen != 0) return frozen == 2;
    }
    bool on = m_info.default_on;
    if (m_info.rule != Rule::None) {
        if (const char* v = std::getenv(m_info.name)) on = flag_rule(m_info.rule, v);
    }
    if (freezable &&
        g_emitter_environment_frozen.load(std::memory_order_relaxed)) {
        m_frozen.store(on ? 2 : 1, std::memory_order_relaxed);
    }
    if (on) return true;
    switch (m_info.marker) {
        case MarkerKind::Or:
        case MarkerKind::Exists:
            return file_exists(marker_path());
        case MarkerKind::OrProgname:
            return progname_marker_exists(marker_path());
        default:
            return false;
    }
}

IntegerReading Switch::read_integer_now() const noexcept {
    const char* v = std::getenv(m_info.name);
    if (v == nullptr) return {m_info.default_value, false, false};
    bool ignored = false;
    const IntegerReading reading = integer_rule(m_info, v, ignored);
    // An unlatched read reports every time, as a per-call env_u32 did.
    if (ignored) warn_ignored(m_info, v);
    return reading;
}

StringReading Switch::read_string_now() const noexcept {
    const char* v = std::getenv(m_info.name);
    if (v == nullptr) return {m_info.default_text, false};
    return {v, true};
}

bool Switch::begin_resolve() const noexcept {
    u8 expected = detail::kUnresolved;
    return m_state.compare_exchange_strong(expected, detail::kResolving,
                                           std::memory_order_acquire,
                                           std::memory_order_relaxed);
}

// Resolving a latched switch: one thread claims it (begin_resolve), reads the
// environment, stores the value and then the final state. A thread that
// loses the claim does not wait for a flag or an integer: it reads the
// environment itself and returns that without storing anything, so a value
// is written exactly once and a claim that is never finished (a fork while
// another thread held it) costs later reads a getenv, not a hang.

bool Switch::resolve_flag() const noexcept {
    if (!latches()) return read_flag_now();
    if (!begin_resolve()) {
        const u8 state = m_state.load(std::memory_order_relaxed);
        if (state >= detail::kOff) return state == detail::kOn;
        return read_flag_now();
    }
    const bool on = read_flag_now();
    m_state.store(on ? detail::kOn : detail::kOff, std::memory_order_release);
    return on;
}

IntegerReading Switch::resolve_integer() const noexcept {
    if (!latches()) return read_integer_now();
    const char* v = std::getenv(m_info.name);
    bool ignored = false;
    const IntegerReading reading = v != nullptr
                                       ? integer_rule(m_info, v, ignored)
                                       : IntegerReading{m_info.default_value, false,
                                                        false};
    if (!begin_resolve()) {
        const u8 state = m_state.load(std::memory_order_acquire);
        if (state >= detail::kOff) {
            return {m_value.load(std::memory_order_relaxed), state == detail::kOn,
                    m_variable_present.load(std::memory_order_relaxed)};
        }
        return reading;  // silent: the claiming thread reports
    }
    m_value.store(reading.value, std::memory_order_relaxed);
    m_variable_present.store(reading.present, std::memory_order_relaxed);
    m_state.store(reading.is_set ? detail::kOn : detail::kOff,
                  std::memory_order_release);
    // Once per latch, like the function static this replaces.
    if (ignored) warn_ignored(m_info, v);
    return reading;
}

StringReading Switch::resolve_string() const noexcept {
    if (!latches()) return read_string_now();
    if (!begin_resolve()) {
        // The caller needs a pointer that outlives the environment's own, so
        // adopt the claiming thread's copy. It is a getenv, a malloc and a
        // memcpy away; yield until it is published.
        for (int spin = 0; spin < 100'000; ++spin) {
            const u8 state = m_state.load(std::memory_order_acquire);
            if (state >= detail::kOff) {
                return {m_text.load(std::memory_order_acquire),
                        state == detail::kOn};
            }
            if (state == detail::kUnresolved) return resolve_string();
            ::sched_yield();
        }
        // The claim was never finished. Hand out a private copy instead.
        StringReading reading = read_string_now();
        if (reading.is_set) {
            if (char* copy = ::strdup(reading.text)) reading.text = copy;
        }
        return reading;
    }
    StringReading reading = read_string_now();
    if (reading.is_set) {
        // The environment's own storage moves when the variable is next set,
        // so keep a copy. It is never freed: callers hold the pointer.
        if (char* copy = ::strdup(reading.text)) {
            reading.text = copy;
        } else {
            // Out of memory: resolve nothing, so a later read tries again.
            m_state.store(detail::kUnresolved, std::memory_order_release);
            return reading;
        }
    }
    // Text first, then the state that tells readers it is there.
    m_text.store(reading.text, std::memory_order_release);
    m_state.store(reading.is_set ? detail::kOn : detail::kOff,
                  std::memory_order_release);
    return reading;
}

void Switch::resolve() const noexcept {
    if (!latches() || resolved()) return;
    switch (m_info.kind) {
        case Kind::Flag:
        case Kind::Marker:
            (void)resolve_flag();
            break;
        case Kind::Integer:
            (void)resolve_integer();
            break;
        case Kind::String:
            (void)resolve_string();
            break;
        case Kind::PolledMarker:
            break;
    }
}

// -----------------------------------------------------------------------------
// PolledMarkerSwitch (modelled on winapi/graphics/common/live_diag MarkerFile)
// -----------------------------------------------------------------------------

struct PolledMarkerSwitch::Shared {
    std::mutex mutex;
    std::string contents;
};

PolledMarkerSwitch::Shared& PolledMarkerSwitch::shared() const noexcept {
    Shared* state = m_shared.load(std::memory_order_acquire);
    if (state != nullptr) return *state;
    // Never destroyed: a diagnostic may be read from a static's destructor.
    Shared* fresh = new Shared();
    if (m_shared.compare_exchange_strong(state, fresh, std::memory_order_acq_rel)) {
        return *fresh;
    }
    delete fresh;
    return *state;
}

bool PolledMarkerSwitch::present() const noexcept {
    // The commpage's approximate clock: a load, no counter read.
    const u64 now = mach_approximate_time();
    u64 due = m_next_probe.load(std::memory_order_relaxed);
    if (now >= due &&
        m_next_probe.compare_exchange_strong(
            due, now + ticks_for(m_info.poll_period_ms),
            std::memory_order_relaxed)) {
        probe();
    }
    return m_present.load(std::memory_order_relaxed);
}

void PolledMarkerSwitch::probe() const noexcept {
    std::string contents;
    bool exists = false;
    if (std::FILE* file = std::fopen(marker_path(), "rb")) {
        exists = true;
        std::array<char, 4096> text{};
        const usize got = std::fread(text.data(), 1, text.size(), file);
        contents.assign(text.data(), got);
        std::fclose(file);
    }
    bool changed = false;
    {
        Shared& state = shared();
        std::lock_guard<std::mutex> lock(state.mutex);
        changed = exists && (!m_present.load(std::memory_order_relaxed) ||
                             contents != state.contents);
        state.contents = std::move(contents);
        m_present.store(exists, std::memory_order_relaxed);
    }
    if (changed) m_generation.fetch_add(1, std::memory_order_relaxed);
}

std::string PolledMarkerSwitch::contents() const {
    Shared* state = m_shared.load(std::memory_order_acquire);
    if (state == nullptr) return {};
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->contents;
}

// -----------------------------------------------------------------------------
// Enumeration
// -----------------------------------------------------------------------------

void register_area(Area& area) noexcept {
    Area* head = g_areas.load(std::memory_order_relaxed);
    do {
        area.next = head;
    } while (!g_areas.compare_exchange_weak(head, &area, std::memory_order_release,
                                            std::memory_order_relaxed));
    for (usize i = 0; i < area.count; ++i) {
        const Switch& entry = *area.entries[i];
        if (entry.info().timing == Timing::StaticInit) entry.resolve();
    }
}

void for_each(Visitor visit, void* user) {
    std::vector<const Area*> areas;
    for (const Area* area = g_areas.load(std::memory_order_acquire);
         area != nullptr; area = area->next) {
        areas.push_back(area);
    }
    // Registration order is link order; sort so a listing is stable.
    std::stable_sort(areas.begin(), areas.end(), [](const Area* a, const Area* b) {
        return std::strcmp(a->name, b->name) < 0;
    });
    for (const Area* area : areas) {
        for (usize i = 0; i < area->count; ++i) {
            visit(*area->entries[i], area->name, user);
        }
    }
}

std::string describe(const Switch& entry, const char* area) {
    const Info& info = entry.info();
    const char* state = "live";
    if (entry.latches()) state = entry.resolved() ? "latched" : "unread";
    std::string line = info.name;
    line += "  id=";
    line += info.id;
    if (info.view) line += " (view)";
    line += "  area=";
    line += area != nullptr ? area : "?";
    line += "  ";
    line += kind_name(info.kind);
    line += "  ";
    line += timing_name(info.timing);
    line += "  ";
    line += role_name(info.role);
    line += "  ";
    line += state;
    if ((info.marker == MarkerKind::Or || info.marker == MarkerKind::OrProgname) &&
        info.marker_path != nullptr) {
        line += "  marker=";
        line += info.marker_path;
    }
    if (info.emitter_affecting) line += "  emitter";
    line += "  ";
    line += info.meaning != nullptr ? info.meaning : "";
    return line;
}

}  // namespace vitreo::switches
