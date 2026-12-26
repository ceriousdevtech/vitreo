// SPDX-License-Identifier: LGPL-2.1-only
/// @file guarded_copy.hpp
/// @brief A copy out of memory another thread may take away meanwhile.
///
/// A guest thread can free or protect a range between the moment Vitreo looks
/// it up and the moment Vitreo reads it. A thread that translates code ahead
/// of need reads images no guest thread holds in place for it, at a low
/// priority, so it can lose its core exactly there: FreeLibrary then left it
/// reading a page that was gone. Holding a lock across the read instead would
/// let that thread, off its core, hold up every thread that changes a mapping.
#pragma once

#include <vitreo/common.hpp>

#include <cstdint>

namespace vitreo {

/// Copy @p size bytes; false when some of them could not be read (@p dst then
/// holds a part). Recovery needs guarded_copy_resume in the SIGSEGV / SIGBUS
/// handler (cpu::jit::install_linear_fault_handler); without it such a read
/// is the crash it would be anywhere else.
[[nodiscard]] bool guarded_copy(void* dst, const void* src, usize size) noexcept;

/// The FNV-1a hash (vitreo/hash.hpp) of @p size bytes, read the same way.
/// False leaves @p hash as it was.
[[nodiscard]] bool guarded_fnv1a64(const void* data, usize size, u64& hash) noexcept;

/// For a signal handler: where a thread that faulted at @p pc goes on, or 0
/// when @p pc is not in guarded_copy. Only the program counter changes.
[[nodiscard]] uintptr_t guarded_copy_resume(uintptr_t pc) noexcept;

}  // namespace vitreo
