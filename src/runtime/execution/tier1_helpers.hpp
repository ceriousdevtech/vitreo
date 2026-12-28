// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file tier1_helpers.hpp
/// @brief The host threads that compile tier 1 for guest threads.

#include <vitreo/common.hpp>

#include <memory>

namespace vitreo {
class GuestMemory;
}
namespace vitreo::winapi {
class ThunkRegistry;
}

namespace vitreo::cli {

/// Two threads that serve cpu::jit::Tier1Queue for one guest process, for as
/// long as this object lives. They run at UTILITY, below every guest thread of
/// ordinary priority: they use what the program leaves free, unless a request
/// has become old (Tier1Queue::kPatienceUs). Until the first request they cost
/// a sleeping thread each. @p memory and @p thunks must outlive the object.
class Tier1Helpers {
public:
    Tier1Helpers(GuestMemory& memory, winapi::ThunkRegistry& thunks);
    ~Tier1Helpers();
    Tier1Helpers(const Tier1Helpers&) = delete;
    Tier1Helpers& operator=(const Tier1Helpers&) = delete;

private:
    struct Threads;
    std::unique_ptr<Threads> m_threads;
};

}  // namespace vitreo::cli
