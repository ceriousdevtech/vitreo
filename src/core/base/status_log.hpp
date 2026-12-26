// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file status_log.hpp
/// @brief Vitreo's own status and statistics lines, printed only with
///        logging on.
///
/// A plain `vitreo run app.exe` prints what the guest prints and Vitreo's
/// warnings and errors, nothing else. The informational lines (the Metal
/// device, the memory model, the JIT arena, translation-store banners and
/// exit statistics, the guest-exit summary) go through VITREO_LOG and print
/// when logging is on:
///   - VITREO_LOG is set to anything but empty or "0", or
///   - /tmp/vitreo-log exists (a store-launched guest does not inherit the
///     environment), or
///   - VITREO_TRACE is on (a trace includes the status lines), or
///   - `vitreo run --verbose` called enable_log().
/// Warnings and errors never go through this gate.

#include <cstdio>

namespace vitreo::diagnostics {

/// True when Vitreo's status lines should print. Resolved once per process
/// (enable_log() can still turn it on later).
[[nodiscard]] bool log_enabled() noexcept;

/// Turns logging on for this process and, through VITREO_LOG=1 in the
/// environment, for every guest process it starts.
void enable_log() noexcept;

}  // namespace vitreo::diagnostics

/// fprintf(stderr, ...) when logging is on (status_log.hpp).
#define VITREO_LOG(...)                                                \
    do {                                                               \
        if (::vitreo::diagnostics::log_enabled()) {                    \
            (void)std::fprintf(stderr, __VA_ARGS__);                   \
        }                                                              \
    } while (0)
