// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file jit_memo_lock.hpp
/// @brief The translator's locks for short critical sections.
///
/// The spin-then-sleep lock in core/sync/spin_rwlock.hpp; it lives there so
/// GuestMemory's sharded JIT code-page table can use the same lock without
/// depending on the JIT.

#include <core/sync/spin_rwlock.hpp>

namespace vitreo::cpu::jit {

/// Reader/writer lock for one compile-memo shard.
using JitMemoLock = vitreo::SpinRwLock;

/// A process-wide leaf lock that every compiling thread takes for well under
/// a microsecond. A contended std::mutex goes to the kernel at once, on both
/// sides: with twelve threads meeting new code that was 30% of their time.
using JitLeafLock = vitreo::SpinRwLock;

}  // namespace vitreo::cpu::jit
