// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file switches_testing.hpp
/// @brief Test-only seam for vitreo/switch.hpp. Never include this from
///        product code (src/ or include/).
///
/// A latched switch keeps its first reading for the life of the process, so a
/// test that changes the environment needs the latch dropped:
///
///     ScopedSwitchOverride on(switches::com::dshow_diag, "1");
///     // ... the next read of the switch re-resolves and sees "1" ...
///
/// On scope exit the variable is put back and the latch is dropped again, so
/// the next reader resolves against the restored environment.
///
/// The override works on the NAME: it drops the latch of the switch it is
/// given and of every other registered switch with the same name (its views,
/// or the row a view belongs to), so one override is enough for a name with
/// several interpretations. "Registered" means the table's translation unit
/// is linked into the test binary, which it is whenever the test can name
/// the switch.

#include <vitreo/switch.hpp>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <utility>

namespace vitreo::switches::test_seam {

/// The friend of Switch that may touch its state.
struct Access {
    /// Drop the latch: the next read resolves again. Text handed out by an
    /// earlier c_str() stays valid. A polled marker is probed on its next
    /// present().
    static void reset(const Switch& entry) noexcept {
        entry.m_state.store(detail::kUnresolved, std::memory_order_release);
        if (entry.info().kind == Kind::PolledMarker) {
            static_cast<const PolledMarkerSwitch&>(entry).m_next_probe.store(
                0, std::memory_order_relaxed);
        }
    }
    /// reset() for @p entry and for every registered switch declared with
    /// the same name.
    static void reset_name(const Switch& entry) {
        reset(entry);
        for_each(
            [](const Switch& other, const char* /*area*/, void* user) {
                const Switch& wanted = *static_cast<const Switch*>(user);
                if (std::strcmp(other.info().name, wanted.info().name) == 0) {
                    reset(other);
                }
            },
            const_cast<void*>(static_cast<const void*>(&entry)));
    }
    /// Probe @p path (or, for OrProgname, that format) instead of the table's
    /// marker; nullptr restores it. @p path must outlive the override.
    /// Returns the previous override.
    static const char* set_marker_path(const Switch& entry,
                                       const char* path) noexcept {
        return entry.m_marker_override.exchange(path, std::memory_order_relaxed);
    }
};

/// Drops the latch of one switch, and of every other switch with its name,
/// on entry and on exit. The two-argument form also sets (or, for nullptr,
/// unsets) the environment variable for the scope and restores it afterwards.
class ScopedSwitchOverride {
public:
    explicit ScopedSwitchOverride(const Switch& entry) : m_entry(entry) {
        Access::reset_name(m_entry);
    }
    ScopedSwitchOverride(const Switch& entry, const char* value)
        : m_entry(entry), m_owns_environment(true) {
        if (const char* previous = std::getenv(name())) m_previous = previous;
        set(value);
    }
    ~ScopedSwitchOverride() {
        if (m_owns_environment) {
            if (m_previous.has_value()) {
                ::setenv(name(), m_previous->c_str(), 1);
            } else {
                ::unsetenv(name());
            }
        }
        Access::reset_name(m_entry);
    }
    ScopedSwitchOverride(const ScopedSwitchOverride&) = delete;
    ScopedSwitchOverride& operator=(const ScopedSwitchOverride&) = delete;

    /// Change the variable (nullptr unsets it) and drop the latch again.
    void set(const char* value) {
        if (value != nullptr) {
            ::setenv(name(), value, 1);
        } else {
            ::unsetenv(name());
        }
        Access::reset_name(m_entry);
    }
    /// Drop the latches without touching the environment.
    void reset() { Access::reset_name(m_entry); }

private:
    [[nodiscard]] const char* name() const noexcept { return m_entry.info().name; }

    const Switch& m_entry;
    bool m_owns_environment{false};
    std::optional<std::string> m_previous;
};

/// Points one switch's marker probe at @p path for the scope (a temp file the
/// test creates), dropping the latch on entry and on exit.
class ScopedMarkerPath {
public:
    ScopedMarkerPath(const Switch& entry, std::string path)
        : m_entry(entry), m_path(std::move(path)) {
        m_previous = Access::set_marker_path(m_entry, m_path.c_str());
        Access::reset(m_entry);
    }
    ~ScopedMarkerPath() {
        Access::set_marker_path(m_entry, m_previous);
        Access::reset(m_entry);
    }
    ScopedMarkerPath(const ScopedMarkerPath&) = delete;
    ScopedMarkerPath& operator=(const ScopedMarkerPath&) = delete;

    void reset() noexcept { Access::reset(m_entry); }
    [[nodiscard]] const std::string& path() const noexcept { return m_path; }

private:
    const Switch& m_entry;
    std::string m_path;
    const char* m_previous{nullptr};
};

}  // namespace vitreo::switches::test_seam
