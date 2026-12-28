// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_state.cpp
/// @brief The stdio lock domain and the per-thread arena pointer.
///
/// The single definitions of the table lock, its per-thread depth, the
/// current-arena pointer and the descriptor locks; crt_stdio_internal.hpp
/// declares them for every translation unit of the stdio export table.

#include "winapi/msvcrt/io/crt_stdio_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"

namespace vitreo::winapi::crt_stdio_internal {

std::recursive_mutex s_stdio_state_mutex;
constinit thread_local unsigned s_stdio_lock_depth = 0;
constinit thread_local StdioArena* current_stdio_arena = nullptr;

#include "crt_lowio_limits.inc"
i32 lowio_limit() {
    return CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt
        ? kLegacyLowioLimit : kUcrtLowioLimit;
}

std::unique_lock<std::recursive_mutex> lock_standard_descriptor(i32 index) {
    if (index < 0 || index > 2) return {};
    StdioStateSuspension unlocked;
    return std::unique_lock(standard_descriptor_mutex(index));
}

std::unique_lock<std::recursive_mutex> lock_lowio_descriptor(i32 index) {
    if (index < 0 || index >= lowio_limit()) return {};
    std::recursive_mutex* mutex;
    {
        StdioStateLock lookup;
        mutex = &lowio_descriptor_mutex(index);
    }
    StdioStateSuspension unlocked;
    return std::unique_lock(*mutex);
}

std::recursive_mutex& standard_descriptor_mutex(i32 index) {
    return stdio_arena().standard_mutexes[static_cast<usize>(index)];
}
std::recursive_mutex& lowio_descriptor_mutex(i32 index) {
    if (index <= 2) return standard_descriptor_mutex(index);
    auto& mutex = stdio_arena().lowio_mutexes[index];
    if (!mutex) mutex = std::make_unique<std::recursive_mutex>();
    return *mutex;
}

namespace {
/// With the tables locked. The entry lives as long as the arena.
StreamLock& stream_lock_entry(GuestAddr key) {
    auto& entry = stdio_arena().stream_locks[key];
    if (!entry) entry = std::make_unique<StreamLock>();
    return *entry;
}

/// Sends the guest's own fgetc and ungetc of an owned stream to the host,
/// where they wait for the owner; they check the marker under the FILE's
/// character lock.
void mark_guest_character_io(GuestAddr key, bool enabled) {
    const auto it = stdio_arena().files.find(key);
    if (it == stdio_arena().files.end() || it->second.guest_buffer == 0) return;
    GuestStreamLock quiet(it->second);
    if (u32* marker = guest_stream_cell(it->second, crt_stdio_buffer::kMagic)) {
        std::atomic_ref<u32>(*marker).store(enabled ? crt_stdio_buffer::kMagicValue : 0u,
                                            std::memory_order_release);
    }
}
}  // namespace

std::unique_lock<std::recursive_mutex> lock_stream(GuestAddr key) {
    if (key == 0) return {};
    StreamLock* stream;
    {
        StdioStateLock lookup;
        stream = &stream_lock_entry(key);
    }
    StdioStateSuspension unlocked;
    return std::unique_lock(stream->mutex);
}

void own_stream(GuestAddr key) {
    auto held = lock_stream(key);
    if (!held.owns_lock()) return;
    (void)held.release();  // until disown_stream
    StdioStateLock tables;
    StreamLock& stream = stream_lock_entry(key);
    stream.owner = std::this_thread::get_id();
    if (stream.nesting++ == 0) mark_guest_character_io(key, false);
}

void disown_stream(GuestAddr key) {
    StdioStateLock tables;
    const auto it = stdio_arena().stream_locks.find(key);
    if (it == stdio_arena().stream_locks.end()) return;
    StreamLock& stream = *it->second;
    if (stream.nesting == 0 || stream.owner != std::this_thread::get_id()) return;
    if (--stream.nesting == 0) {
        stream.owner = {};
        mark_guest_character_io(key, true);
    }
    stream.mutex.unlock();
}

} // namespace vitreo::winapi::crt_stdio_internal
