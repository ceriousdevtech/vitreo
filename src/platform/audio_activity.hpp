// SPDX-License-Identifier: LGPL-2.1-only
/// @file audio_activity.hpp
/// @brief Whether this process is playing sound.

#pragma once

namespace vitreo::platform {

/// An audio output was opened in this process. Until then
/// audio_output_running() answers without starting the host's audio client.
void note_audio_output_opened() noexcept;

/// True while this process runs sound on the default output device.
[[nodiscard]] bool audio_output_running() noexcept;

/// True while process @p pid of this Mac runs sound on any output device, and
/// where the system does not tell (before macOS 14.2).
[[nodiscard]] bool audio_output_running(int pid) noexcept;

} // namespace vitreo::platform
