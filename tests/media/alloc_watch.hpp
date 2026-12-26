// SPDX-License-Identifier: LGPL-2.1-only

/// @file alloc_watch.hpp
/// @brief Largest single operator-new request made on this thread while a
/// watch is open. Backed by the test binary's replacement of the global
/// `operator new(size_t)` (alloc_watch.cpp), which forwards to malloc and
/// only records when a watch is active on the calling thread.

#pragma once

#include <cstddef>

namespace vitreo::mediatest {

class AllocWatch {
public:
    AllocWatch();
    ~AllocWatch();
    AllocWatch(const AllocWatch&) = delete;
    AllocWatch& operator=(const AllocWatch&) = delete;
    /// Largest request (bytes) seen since construction.
    [[nodiscard]] std::size_t largest() const;
};

}  // namespace vitreo::mediatest
