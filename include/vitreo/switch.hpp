// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file switch.hpp
/// @brief Runtime switches: one declared object per environment variable or
///        /tmp marker file, read through an inline latch.
///
/// A switch is declared once, in its owner area's X-macro table (a
/// `*_switches.def` file), and read everywhere through the object the table
/// generates: `switches::com::dshow_diag.enabled()`. The table records what
/// each raw `getenv` site used to decide in its own code: how a value is
/// interpreted, what an absent variable means, when it is read, and whether a
/// marker file enables it too. src/core/base/switch_registry.cpp is the implementation.
///
/// This header holds types and inline accessors only. It is part of the JIT
/// source identity (include/vitreo/*.hpp), so it should change rarely; the
/// tables are not, so adding a switch to a non-core area leaves the
/// translation store warm.
///
/// Guarantees:
///  * Every switch is `constinit`: its state is constant-initialised, so any
///    accessor is safe from a static constructor in any translation unit,
///    before main, and never depends on registration having run.
///  * One shared latch per switch: the first read resolves it and every later
///    read from any site sees that value. A switch whose Timing is EveryCall,
///    or whose Role is not User (the program writes it, or a parent passes it
///    to a child), is never latched: every read asks the environment.
///  * Racing first reads agree: one thread wins the right to resolve and
///    publishes the value; the others compute their own reading meanwhile
///    (strings wait for the winner's copy). A value is published once, and a
///    reader that sees a resolved switch sees the whole value.

#include "vitreo/types.hpp"

#include <atomic>
#include <string>

namespace vitreo::switches {

// =============================================================================
// Table vocabulary
// =============================================================================

/// How a PRESENT variable's text is interpreted. An ABSENT variable never
/// reaches the rule: a flag takes its Default, an integer or string takes its
/// Default and reports is_set() == false.
enum class Rule : u8 {
    None,  ///< Marker entries: there is no environment variable.

    // ---- flags (text -> on/off) --------------------------------------------
    Present,            ///< always on (empty counts)
    NonEmpty,           ///< v[0] != '\0'
    First1,             ///< v[0] == '1'
    NotFirst0,          ///< v[0] != '0' (empty is ON)
    NonEmptyNotFirst0,  ///< v[0] != '\0' && v[0] != '0'
    Not0Exact,          ///< not exactly "0" (empty is ON)
    NotStr0NonEmpty,    ///< v[0] != '\0' && not exactly "0"
    Not0OrOff,          ///< not exactly "0" and not exactly "off" (empty is ON)
    YesChar,            ///< v[0] is '1', 'y' or 'Y'
    PcTraceTrue,        ///< non-empty and not exactly "0", "false" or "no"
    Exactly1,           ///< exactly the text "1" (strcmp(v, "1") == 0)

    // ---- integers (text -> u64) --------------------------------------------
    Atoi,         ///< std::atoi(v), sign-extended; empty is 0
    U32Range,     ///< whole string decimal in lo..hi, else Default (warns
                  ///< when the row gives a tag, silent without one)
    U64Strtoull,  ///< std::strtoull(v, nullptr, base); empty is 0
    U64Digits,    ///< strtoull base 10; empty or no digit gives Default
    Strtol,       ///< std::strtol(v, nullptr, base), sign-extended; empty is 0

    // ---- strings -----------------------------------------------------------
    String,  ///< the text itself (empty stays empty)
};

/// When the variable is read. StaticInit entries are resolved when their
/// table's translation unit is initialised (before main); FirstUse entries at
/// the first accessor call; EveryCall entries on every call, never latched.
enum class Timing : u8 { StaticInit, FirstUse, EveryCall };

/// Who sets the variable. Only User switches may latch.
enum class Role : u8 { User, ParentToChild, SelfSet };

enum class MarkerKind : u8 {
    None,
    Or,          ///< flag is also on when the file exists
    OrProgname,  ///< ... when printf(path, getprogname()) exists
    Exists,      ///< marker entry: on when the file exists, latched
    Polled,      ///< marker entry: re-probed at most once per period
};

enum class Kind : u8 { Flag, Integer, String, Marker, PolledMarker };

/// The Parse column of a table row.
struct ParseSpec {
    Rule rule{Rule::None};
    u64 lo{0};
    u64 hi{0};
    int base{10};
    const char* warn_tag{nullptr};
};

/// The Marker column of a table row.
struct MarkerSpec {
    MarkerKind kind{MarkerKind::None};
    const char* path{nullptr};
    u32 period_ms{0};
};

// Parse column spellings.
inline constexpr ParseSpec None{Rule::None};
inline constexpr ParseSpec Present{Rule::Present};
inline constexpr ParseSpec NonEmpty{Rule::NonEmpty};
inline constexpr ParseSpec First1{Rule::First1};
inline constexpr ParseSpec NotFirst0{Rule::NotFirst0};
inline constexpr ParseSpec NonEmptyNotFirst0{Rule::NonEmptyNotFirst0};
inline constexpr ParseSpec Not0Exact{Rule::Not0Exact};
inline constexpr ParseSpec NotStr0NonEmpty{Rule::NotStr0NonEmpty};
inline constexpr ParseSpec Not0OrOff{Rule::Not0OrOff};
inline constexpr ParseSpec YesChar{Rule::YesChar};
inline constexpr ParseSpec PcTraceTrue{Rule::PcTraceTrue};
inline constexpr ParseSpec Exactly1{Rule::Exactly1};
inline constexpr ParseSpec Atoi{Rule::Atoi};
inline constexpr ParseSpec U64Digits{Rule::U64Digits};
inline constexpr ParseSpec String{Rule::String};
/// std::strtoull(v, nullptr, @p base); base 0 accepts 0x and leading-0 octal.
[[nodiscard]] constexpr ParseSpec U64Strtoull(int base) noexcept {
    return ParseSpec{Rule::U64Strtoull, 0, 0, base, nullptr};
}
/// std::strtol(v, nullptr, @p base): leading white space, a sign and
/// trailing junk are accepted, and the result saturates at LONG_MIN/LONG_MAX.
/// Read it with value_i64().
[[nodiscard]] constexpr ParseSpec Strtol(int base) noexcept {
    return ParseSpec{Rule::Strtol, 0, 0, base, nullptr};
}
/// A whole-string decimal in @p lo..@p hi. Anything else that is not empty
/// prints `<warn_tag> NAME=value IGNORED: expected lo..hi` on stderr and
/// yields the Default; an empty value yields the Default silently. A null
/// @p warn_tag prints nothing at all (see SilentRange).
[[nodiscard]] constexpr ParseSpec U32Range(u32 lo, u32 hi,
                                           const char* warn_tag) noexcept {
    return ParseSpec{Rule::U32Range, lo, hi, 10, warn_tag};
}
/// The upper bound of a SilentRange that accepts whatever strtoul returns.
inline constexpr u64 NoUpperBound = ~u64{0};
/// U32Range's parse without its warning and with 64-bit bounds:
/// strtoul(v, &end, 10) must consume the whole string and land in
/// @p lo..@p hi; anything else, the empty string included, yields the Default
/// and prints nothing. Like strtoul, it skips leading white space, accepts a
/// sign and saturates at ULONG_MAX.
[[nodiscard]] constexpr ParseSpec SilentRange(u64 lo, u64 hi) noexcept {
    return ParseSpec{Rule::U32Range, lo, hi, 10, nullptr};
}

// Default column spellings for flags and marker entries.
inline constexpr bool Off = false;
inline constexpr bool On = true;

// Timing and Role column spellings: StaticInit, FirstUse, EveryCall; User,
// ParentToChild, SelfSet.
using enum Timing;
using enum Role;

// Marker column spellings.
inline constexpr MarkerSpec NoMarker{};
/// The flag is also on when @p path exists.
[[nodiscard]] constexpr MarkerSpec Or(const char* path) noexcept {
    return MarkerSpec{MarkerKind::Or, path, 0};
}
/// The flag is also on when the file named by printf(@p format,
/// getprogname()) exists; @p format holds exactly one %s.
[[nodiscard]] constexpr MarkerSpec OrProgname(const char* format) noexcept {
    return MarkerSpec{MarkerKind::OrProgname, format, 0};
}
/// Marker entry (Kind Marker): the Name column is the path.
inline constexpr MarkerSpec Exists{MarkerKind::Exists, nullptr, 0};
/// Marker entry (Kind PolledMarker): the Name column is the path, probed at
/// most once per @p period_ms.
[[nodiscard]] constexpr MarkerSpec Polled(u32 period_ms) noexcept {
    return MarkerSpec{MarkerKind::Polled, nullptr, period_ms};
}

// EmitterAffecting column spellings: whether the switch can change what the
// JIT emits (and so belongs in the translation store's key).
inline constexpr bool NoEmitter = false;
inline constexpr bool AffectsEmitter = true;

// =============================================================================
// Switch objects
// =============================================================================

/// One table row, as data.
struct Info {
    const char* id{nullptr};       ///< C++ identifier, unique within its table
    const char* name{nullptr};     ///< "VITREO_NAME", or the path of a marker entry
    const char* meaning{nullptr};
    const char* marker_path{nullptr};   ///< path or progname format; null if none
    const char* default_text{nullptr};  ///< String entries
    const char* warn_tag{nullptr};      ///< U32Range; null is silent
    u64 default_value{0};               ///< Integer entries
    u64 range_lo{0};
    u64 range_hi{0};
    u32 poll_period_ms{0};
    int base{10};
    Kind kind{Kind::Flag};
    Rule rule{Rule::None};
    Timing timing{Timing::FirstUse};
    MarkerKind marker{MarkerKind::None};
    Role role{Role::User};
    bool default_on{false};  ///< Flag entries: the value when absent
    bool emitter_affecting{false};
    bool view{false};  ///< a second interpretation of a name declared elsewhere
};

namespace test_seam {
struct Access;  // tests/support/switches_testing.hpp; never in product code
}

namespace detail {

/// Never constant-evaluable: reaching it while a table row is being
/// constant-initialised is the compile error for a row that makes no sense.
[[noreturn]] void invalid_switch_definition(const char* reason) noexcept;

[[nodiscard]] constexpr bool is_flag_rule(Rule rule) noexcept {
    return rule >= Rule::Present && rule <= Rule::Exactly1;
}
[[nodiscard]] constexpr bool is_integer_rule(Rule rule) noexcept {
    return rule >= Rule::Atoi && rule <= Rule::Strtol;
}

[[nodiscard]] constexpr Info checked(Info info) noexcept {
    if (info.role != Role::User && info.timing != Timing::EveryCall) {
        invalid_switch_definition(
            "a ParentToChild or SelfSet switch must be EveryCall: it is never latched");
    }
    switch (info.kind) {
        case Kind::Flag:
            if (!is_flag_rule(info.rule)) {
                invalid_switch_definition("a Flag needs a flag Parse rule");
            }
            if (info.rule == Rule::Present && info.default_on) {
                invalid_switch_definition("Present with Default On is always on");
            }
            if (info.marker != MarkerKind::None && info.marker != MarkerKind::Or &&
                info.marker != MarkerKind::OrProgname) {
                invalid_switch_definition("a Flag takes NoMarker, Or or OrProgname");
            }
            break;
        case Kind::Integer:
            if (!is_integer_rule(info.rule)) {
                invalid_switch_definition("an Integer needs an integer Parse rule");
            }
            if (info.marker != MarkerKind::None) {
                invalid_switch_definition("an Integer takes NoMarker");
            }
            break;
        case Kind::String:
            if (info.rule != Rule::String) {
                invalid_switch_definition("a String needs Parse String");
            }
            if (info.marker != MarkerKind::None) {
                invalid_switch_definition("a String takes NoMarker");
            }
            break;
        case Kind::Marker:
            if (info.rule != Rule::None || info.marker != MarkerKind::Exists) {
                invalid_switch_definition("a Marker needs Parse None and Marker Exists");
            }
            break;
        case Kind::PolledMarker:
            if (info.rule != Rule::None || info.marker != MarkerKind::Polled) {
                invalid_switch_definition(
                    "a PolledMarker needs Parse None and Marker Polled(ms)");
            }
            if (info.timing != Timing::EveryCall) {
                invalid_switch_definition("a PolledMarker is EveryCall: it is re-probed");
            }
            break;
    }
    return info;
}

[[nodiscard]] constexpr Info make_info(Kind kind, const char* id, const char* name,
                                       ParseSpec parse, Timing timing,
                                       MarkerSpec marker, Role role,
                                       bool emitter_affecting, const char* meaning,
                                       bool view) noexcept {
    Info info;
    info.id = id;
    info.name = name;
    info.meaning = meaning;
    info.kind = kind;
    info.rule = parse.rule;
    info.range_lo = parse.lo;
    info.range_hi = parse.hi;
    info.base = parse.base;
    info.warn_tag = parse.warn_tag;
    info.timing = timing;
    info.marker = marker.kind;
    // A marker entry's Name column is its path.
    info.marker_path = (marker.kind == MarkerKind::Exists ||
                        marker.kind == MarkerKind::Polled)
                           ? name
                           : marker.path;
    info.poll_period_ms = marker.period_ms;
    info.role = role;
    info.emitter_affecting = emitter_affecting;
    info.view = view;
    return info;
}

// Latch states. Anything below kOff is "not resolved yet", so an accessor
// needs one compare to leave the fast path.
inline constexpr u8 kUnresolved = 0;
inline constexpr u8 kResolving = 1;  ///< one thread is reading the environment
inline constexpr u8 kOff = 2;
inline constexpr u8 kOn = 3;

}  // namespace detail

/// What an integer switch read: the value, whether the environment supplied
/// it (false when the Default was used), and whether the variable was present
/// at all. The last two differ only under the rules that can reject a present
/// value (U32Range, SilentRange, U64Digits): there a present but empty or
/// malformed value is `present` and not `is_set`.
struct IntegerReading {
    u64 value{0};
    bool is_set{false};
    bool present{false};
};

/// What a string switch read: the text (the Default, possibly nullptr, when
/// absent), and whether the environment supplied it.
struct StringReading {
    const char* text{nullptr};
    bool is_set{false};
};

/// Common state of every switch. Use the typed classes below.
class Switch {
public:
    Switch(const Switch&) = delete;
    Switch& operator=(const Switch&) = delete;

    [[nodiscard]] const Info& info() const noexcept { return m_info; }
    /// Whether a latched value is held. Always false for a switch that never
    /// latches.
    [[nodiscard]] bool resolved() const noexcept {
        return m_state.load(std::memory_order_relaxed) >= detail::kOff;
    }
    /// Whether this switch keeps its first reading.
    [[nodiscard]] constexpr bool latches() const noexcept {
        return m_info.role == Role::User && m_info.timing != Timing::EveryCall;
    }
    /// Resolve now if this switch latches and has not resolved yet (what the
    /// table's translation unit does for StaticInit rows).
    void resolve() const noexcept;
    /// TEST-ONLY (thaw_emitter_environment_for_test): drop a frozen reading.
    void forget_frozen_reading() const noexcept {
        m_frozen.store(0, std::memory_order_relaxed);
    }

protected:
    constexpr explicit Switch(const Info& info) noexcept
        : m_info(detail::checked(info)) {}

    // Out of line and cold (switch_registry.cpp). The *_now functions read
    // the environment or the file system and store nothing.
    [[nodiscard]] bool read_flag_now() const noexcept;
    [[nodiscard]] IntegerReading read_integer_now() const noexcept;
    [[nodiscard]] StringReading read_string_now() const noexcept;
    [[nodiscard]] bool resolve_flag() const noexcept;
    [[nodiscard]] IntegerReading resolve_integer() const noexcept;
    [[nodiscard]] StringReading resolve_string() const noexcept;
    [[nodiscard]] const char* marker_path() const noexcept;
    /// Claim the right to resolve: kUnresolved -> kResolving. False when
    /// another thread holds it or the switch is already resolved.
    [[nodiscard]] bool begin_resolve() const noexcept;

    Info m_info;
    /// detail::kUnresolved, kResolving, kOff (or Default used), kOn (or
    /// supplied by the environment).
    mutable std::atomic<u8> m_state{detail::kUnresolved};
    mutable std::atomic<u64> m_value{0};
    /// Integer entries: the variable was present at the resolving read.
    /// Written once, before the state, by the thread that resolves. (Not
    /// m_present: PolledMarkerSwitch has a member of that name.)
    mutable std::atomic<bool> m_variable_present{false};
    /// A leaked copy taken at resolve time, published once by the resolving
    /// thread before the state; a pointer handed out stays valid for the
    /// life of the process.
    mutable std::atomic<const char*> m_text{nullptr};
    /// Tests only: probe this path (or progname format) instead.
    mutable std::atomic<const char*> m_marker_override{nullptr};
    /// After freeze_emitter_environment(): 0 not yet read, 1 off, 2 on (see
    /// read_flag_now).
    mutable std::atomic<u8> m_frozen{0};

    friend struct test_seam::Access;
};

/// An on/off switch.
class FlagSwitch final : public Switch {
public:
    constexpr FlagSwitch(const char* id, const char* name, ParseSpec parse,
                         bool default_on, Timing timing, MarkerSpec marker,
                         Role role, bool emitter_affecting, const char* meaning,
                         bool view = false) noexcept
        : Switch(with_default(
              detail::make_info(Kind::Flag, id, name, parse, timing, marker, role,
                                emitter_affecting, meaning, view),
              default_on)) {}

    /// The latched value: one relaxed byte load and a compare once resolved.
    [[nodiscard]] bool enabled() const noexcept {
        const u8 state = m_state.load(std::memory_order_relaxed);
        if (state < detail::kOff) [[unlikely]] return resolve_flag();
        return state == detail::kOn;
    }
    /// Ask the environment (and marker) now; neither reads nor sets the latch.
    [[nodiscard]] bool read_now() const noexcept { return read_flag_now(); }

private:
    [[nodiscard]] static constexpr Info with_default(Info info, bool on) noexcept {
        info.default_on = on;
        return info;
    }
};

/// An integer switch. The value is held as u64; Atoi and Strtol values are
/// sign-extended, so value_int() returns what std::atoi did and value_i64()
/// what std::strtol did.
class IntegerSwitch final : public Switch {
public:
    constexpr IntegerSwitch(const char* id, const char* name, ParseSpec parse,
                            long long default_value, Timing timing,
                            MarkerSpec marker, Role role, bool emitter_affecting,
                            const char* meaning, bool view = false) noexcept
        : Switch(with_default(
              detail::make_info(Kind::Integer, id, name, parse, timing, marker,
                                role, emitter_affecting, meaning, view),
              static_cast<u64>(default_value))) {}

    [[nodiscard]] u64 value() const noexcept { return reading().value; }
    [[nodiscard]] u32 value_u32() const noexcept {
        return static_cast<u32>(reading().value);
    }
    [[nodiscard]] int value_int() const noexcept {
        return static_cast<int>(static_cast<i64>(reading().value));
    }
    [[nodiscard]] i64 value_i64() const noexcept {
        return static_cast<i64>(reading().value);
    }
    /// Whether the environment supplied the value (false: the Default). Under
    /// Atoi, U64Strtoull and Strtol this is the same as is_present(); under
    /// U32Range, SilentRange and U64Digits it is false for a present value
    /// the rule rejected.
    [[nodiscard]] bool is_set() const noexcept { return reading().is_set; }
    /// Whether the variable was present, whatever its text: what
    /// `getenv(NAME) != nullptr` was at the read.
    [[nodiscard]] bool is_present() const noexcept { return reading().present; }
    [[nodiscard]] IntegerReading read_now() const noexcept {
        return read_integer_now();
    }

private:
    [[nodiscard]] IntegerReading reading() const noexcept {
        // Acquire pairs with the resolver's release store of the state, which
        // follows its one store of the value (only the thread that won the
        // right to resolve writes either).
        const u8 state = m_state.load(std::memory_order_acquire);
        if (state < detail::kOff) [[unlikely]] return resolve_integer();
        return IntegerReading{m_value.load(std::memory_order_relaxed),
                              state == detail::kOn,
                              m_variable_present.load(std::memory_order_relaxed)};
    }
    [[nodiscard]] static constexpr Info with_default(Info info, u64 value) noexcept {
        info.default_value = value;
        return info;
    }
};

/// A string switch. c_str() is the variable's text, or the Default (which may
/// be nullptr) when it is absent.
class StringSwitch final : public Switch {
public:
    constexpr StringSwitch(const char* id, const char* name, ParseSpec parse,
                           const char* default_text, Timing timing,
                           MarkerSpec marker, Role role, bool emitter_affecting,
                           const char* meaning, bool view = false) noexcept
        : Switch(with_default(
              detail::make_info(Kind::String, id, name, parse, timing, marker,
                                role, emitter_affecting, meaning, view),
              default_text)) {}

    /// The latched text: a copy taken at the first read, valid forever. For a
    /// switch that never latches this is read_now().
    [[nodiscard]] const char* c_str() const noexcept {
        const u8 state = m_state.load(std::memory_order_acquire);
        if (state < detail::kOff) [[unlikely]] return resolve_string().text;
        return m_text.load(std::memory_order_acquire);
    }
    /// Whether the variable was present at that read, whatever its text
    /// (an empty value is set): exactly `getenv(NAME) != nullptr`.
    [[nodiscard]] bool is_set() const noexcept {
        const u8 state = m_state.load(std::memory_order_acquire);
        if (state < detail::kOff) [[unlikely]] return resolve_string().is_set;
        return state == detail::kOn;
    }
    /// The environment's own pointer right now (or the Default): valid only
    /// until the environment next changes.
    [[nodiscard]] const char* read_now() const noexcept {
        return read_string_now().text;
    }

private:
    [[nodiscard]] static constexpr Info with_default(Info info,
                                                     const char* text) noexcept {
        info.default_text = text;
        return info;
    }
};

/// A marker file whose existence is checked once and latched.
class MarkerSwitch final : public Switch {
public:
    constexpr MarkerSwitch(const char* id, const char* path, ParseSpec parse,
                           bool /*default_on*/, Timing timing, MarkerSpec marker,
                           Role role, bool emitter_affecting, const char* meaning,
                           bool view = false) noexcept
        : Switch(detail::make_info(Kind::Marker, id, path, parse, timing, marker,
                                   role, emitter_affecting, meaning, view)) {}

    [[nodiscard]] bool present() const noexcept {
        const u8 state = m_state.load(std::memory_order_relaxed);
        if (state < detail::kOff) [[unlikely]] return resolve_flag();
        return state == detail::kOn;
    }
    [[nodiscard]] bool read_now() const noexcept { return read_flag_now(); }
};

/// A marker file that can appear, change and disappear while the process
/// runs: probed at most once per period, with its first 4 KiB as contents.
/// present() costs two atomic loads and a clock read between probes.
class PolledMarkerSwitch final : public Switch {
public:
    constexpr PolledMarkerSwitch(const char* id, const char* path, ParseSpec parse,
                                 bool /*default_on*/, Timing timing,
                                 MarkerSpec marker, Role role,
                                 bool emitter_affecting, const char* meaning,
                                 bool view = false) noexcept
        : Switch(detail::make_info(Kind::PolledMarker, id, path, parse, timing,
                                   marker, role, emitter_affecting, meaning,
                                   view)) {}

    /// Whether the file existed at the last probe.
    [[nodiscard]] bool present() const noexcept;
    /// The file's first 4 KiB as of the last probe ("" while absent).
    [[nodiscard]] std::string contents() const;
    /// Changes whenever a probe finds the file newly present or with
    /// different contents.
    [[nodiscard]] u64 generation() const noexcept {
        return m_generation.load(std::memory_order_relaxed);
    }

private:
    struct Shared;  // mutex + contents, allocated at the first probe, leaked
    void probe() const noexcept;
    [[nodiscard]] Shared& shared() const noexcept;

    mutable std::atomic<u64> m_next_probe{0};
    mutable std::atomic<bool> m_present{false};
    mutable std::atomic<u64> m_generation{0};
    mutable std::atomic<Shared*> m_shared{nullptr};

    friend struct test_seam::Access;
};

// =============================================================================
// Tables and enumeration
// =============================================================================

/// One table's switches, as registered by the translation unit that defines
/// them. The object has static storage in that translation unit.
struct Area {
    const char* name{nullptr};  ///< e.g. "winapi/com"
    const Switch* const* entries{nullptr};
    usize count{0};
    Area* next{nullptr};
};

/// Links @p area into the process-wide list and resolves its StaticInit
/// rows. Safe at any point of static initialisation: the list head is
/// constant-initialised. Listing depends on this having run; reading a
/// switch never does.
void register_area(Area& area) noexcept;

/// The static object each table's translation unit defines.
struct AreaRegistrar {
    explicit AreaRegistrar(Area& area) noexcept { register_area(area); }
};

/// Visit every registered switch, areas in name order and each table in its
/// own order. Only tables whose translation unit is linked into this binary
/// (and already initialised) are seen.
using Visitor = void (*)(const Switch& entry, const char* area, void* user);
void for_each(Visitor visit, void* user);

/// From now on in this process, an every-call read (read_now) of a User flag
/// that can change what the JIT emits and has no marker file returns its first
/// reading after this call instead of asking the environment again. Those
/// variables are already frozen into the translation store's key at static
/// initialization, so a later change could not be honoured consistently
/// anyway; what this removes is a getenv per emission site on the compile
/// path (~6% of a guest main thread while its JavaScript engine tiers code up).
/// The runtime calls it once, right before guest code first runs; a test binary
/// never does, so tests keep toggling such flags between compiles.
void freeze_emitter_environment() noexcept;
[[nodiscard]] bool emitter_environment_frozen() noexcept;
/// TEST-ONLY: undo freeze_emitter_environment and forget every frozen reading.
void thaw_emitter_environment_for_test() noexcept;

/// One listing line for @p entry: name, id, area, kind, timing, role, current
/// state (without resolving it) and meaning.
[[nodiscard]] std::string describe(const Switch& entry, const char* area);

}  // namespace vitreo::switches

// =============================================================================
// Table expansion
// =============================================================================
//
// A table row is
//   VITREO_SWITCH(id, "VITREO_NAME", Kind, Parse, Default, Timing, Marker,
//                 Role, EmitterAffecting, "meaning")
// and VITREO_SWITCH_VIEW with the same columns for a second interpretation
// of a name that has (or will have) a VITREO_SWITCH row elsewhere.
//
// The area's header declares the objects:
//   namespace vitreo::switches::<area> {
//   #define VITREO_SWITCH VITREO_SWITCH_DECLARE
//   #define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
//   #include "<path>/<area>_switches.def"
//   #undef VITREO_SWITCH
//   #undef VITREO_SWITCH_VIEW
//   }
// and exactly one .cpp of the area's library defines and registers them (see
// src/winapi/com/com_switches.cpp). The column spellings resolve because the
// rows expand inside a namespace nested in vitreo::switches.

#define VITREO_SWITCH_DECLARE(id, name, Kind, Parse, Default, Timing, Marker, \
                              Role, Emitter, meaning)                          \
    extern constinit ::vitreo::switches::Kind##Switch id;

#define VITREO_SWITCH_DEFINE(id, name, Kind, Parse, Default, Timing, Marker, \
                             Role, Emitter, meaning)                          \
    constinit ::vitreo::switches::Kind##Switch id{                            \
        #id, name, Parse, Default, Timing, Marker, Role, Emitter, meaning, false};

#define VITREO_SWITCH_DEFINE_VIEW(id, name, Kind, Parse, Default, Timing,    \
                                  Marker, Role, Emitter, meaning)             \
    constinit ::vitreo::switches::Kind##Switch id{                            \
        #id, name, Parse, Default, Timing, Marker, Role, Emitter, meaning, true};

#define VITREO_SWITCH_ADDRESS(id, name, Kind, Parse, Default, Timing, Marker, \
                              Role, Emitter, meaning)                          \
    &id,
