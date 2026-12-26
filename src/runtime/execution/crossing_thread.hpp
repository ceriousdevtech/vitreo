#pragma once

/// @file crossing_thread.hpp
/// @brief What an API crossing needs of the thread it runs on, located once.
///
/// A crossing from translated code into a host export syncs the thread's last
/// error with its TEB, switches the floating-point environment, parks the
/// arena lease and reads the guest stack: work of a few instructions each,
/// but every one of them first had to find its object -- a thread_local (on
/// Darwin a call per access) or a guest address through the software TLB.
/// Neither moves between two calls of one dispatch loop, so the loop keeps
/// one CrossingThread and the crossings use it.
///
/// Belongs to the host thread that constructed it.

#include <vitreo/common.hpp>

#include "core/cpu/jit/jit_code_arena.hpp"
#include "core/math/host_fenv.hpp"
#include "core/memory/guest_memory.hpp"
#include "graphics/common/autorelease_scope.hpp"

namespace vitreo::cli {

/// The host address of the guest page last read through it.
///
/// A hit is exactly a GuestMemory::host_ptr hit: the page was readable through
/// one mapping when it was located, and neither a mapping, a commit, a
/// protection (a guard page included) nor a backing has changed since -- the
/// two sequences the software TLB itself is validated by.
class GuestPageView {
public:
    /// host_ptr(addr, size).
    [[nodiscard]] const u8* find(const GuestMemory& memory, GuestAddr addr,
                                 usize size) noexcept {
        const GuestAddr offset = addr & (kPage - 1);
        if (addr - offset == m_page && size <= kPage - offset &&
            m_host != nullptr && m_memory == &memory &&
            memory.translation_generation() == m_translation &&
            memory.protect_sequence() == m_protection) {
            return m_host + offset;
        }
        return locate(memory, addr, size);
    }

private:
    static constexpr usize kPage = 4096;  // the guest's protection granularity
    [[nodiscard]] const u8* locate(const GuestMemory& memory, GuestAddr addr,
                                   usize size) noexcept;

    const GuestMemory* m_memory{nullptr};
    const u8* m_host{nullptr};
    GuestAddr m_page{0};
    u64 m_translation{0};
    u64 m_protection{0};
};

struct CrossingThread {
    CrossingThread() noexcept;
    CrossingThread(const CrossingThread&) = delete;
    CrossingThread& operator=(const CrossingThread&) = delete;

    u32& last_error;                    ///< winapi::last_error_slot
    math::FpEnvironmentState& fp;       ///< math::thread_fp_environment
    const bool& host_fp;                ///< math::host_fp_environment_installed
    const bool& leaving_levels;         ///< leaving_callback_levels_flag
    cpu::jit::JitCodeArena::ArenaReadLease::ThreadState& lease;
    GuestPageView teb;                  ///< TEB.LastErrorValue's page
    GuestPageView stack;                ///< the page of the last stack arguments
    /// Shared by neighbouring calls that allow it (DirectThunk::shares_pool).
    graphics::AutoreleaseBatch pool;
};

}  // namespace vitreo::cli
