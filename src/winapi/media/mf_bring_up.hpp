// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "winapi/fwd.hpp"

/// @file mf_bring_up.hpp
/// @brief The per-process half of the gate: what a process does once its
/// Media Foundation services are installed. The environment is read once in
/// app/cli (VITREO_WS8) and passed down as
/// @p ws8; nothing under src/winapi reads it.

namespace vitreo::winapi::inline media {

/// ws8 == true: the staged contracts on (MfRuntime::staged_contracts), the
/// built-in decoders and converters registered as host classes, the inbox
/// transforms and in-process classes seeded into the capsule registry.
/// ws8 == false (the kill switch): the seeds removed again (a capsule that
/// ran with the gate on answers enumeration and CoCreateInstance as with the gate off),
/// nothing else. A failed seed write is logged once and leaves the gate on.
void bring_up_media_foundation(MfPlatManager& mgr, MfRegistry& registry, bool ws8);

}  // namespace vitreo::winapi::media
