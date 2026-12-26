// SPDX-License-Identifier: LGPL-2.1-only
/// @file input_idle.hpp
/// @brief WaitForInputIdle state of a guest process, shared across the Vitreo
///        host processes so any process holding a handle can wait on it.
///
/// Learn (nf-winuser-waitforinputidle): the wait is satisfied once the process
/// "has finished processing its initial input and is waiting for user input
/// with no input pending", and returns immediately for a console application.
/// wait_input_idle_probe: a GUI process that never waits for input times out,
/// whether or not it created a window or called USER32 at all.

#pragma once

#include <vitreo/common.hpp>

#include <atomic>
#include <memory>
#include <sys/types.h>

namespace vitreo::ipc {

class SharedMemory;
struct ProcessObject;

/// One word in a one-page shared block named by the process's Windows client
/// ID and host pid. Every bit latches: it is only ever set.
class InputIdleBlock {
public:
    /// A thread waited for input with nothing queued for it.
    static constexpr u32 kInputIdle = 1u << 1;
    /// The image is a console (IMAGE_SUBSYSTEM_WINDOWS_CUI) application.
    static constexpr u32 kConsole = 1u << 2;
    /// A process tracking the host pid saw it exit.
    static constexpr u32 kExited = 1u << 3;

    /// Open the block of the process with @p client_id and @p host_pid,
    /// creating it when no other process holds it yet. nullptr when either
    /// identity is zero or the block cannot be mapped.
    [[nodiscard]] static std::unique_ptr<InputIdleBlock> open(u32 client_id,
                                                              pid_t host_pid);
    ~InputIdleBlock();

    InputIdleBlock(const InputIdleBlock&) = delete;
    InputIdleBlock& operator=(const InputIdleBlock&) = delete;

    [[nodiscard]] u32 state() const noexcept {
        return m_word->load(std::memory_order_acquire);
    }

    /// Set @p bits and wake every waiter in every process.
    void publish(u32 bits) noexcept;

    /// Park while the word still equals @p seen, for at most @p timeout_ms
    /// (0xFFFFFFFF: no limit). Returns early on any change or a spurious wake.
    void wait_while(u32 seen, u32 timeout_ms) noexcept;

private:
    InputIdleBlock() = default;

    std::shared_ptr<SharedMemory> m_shm;
    void* m_map{nullptr};
    std::atomic<u32>* m_word{nullptr};
};

/// This process's block, opened on first use; nullptr when it has no Windows
/// client ID or the block cannot be mapped.
[[nodiscard]] InputIdleBlock* current_process_input_idle();

enum class InputIdleWait {
    Idle,                ///< the process went input-idle
    NotGuiProcess,       ///< console application
    Timeout,
    ExitedWhileWaiting,  ///< exited during the wait without going idle
    AlreadyExited,       ///< had exited before the wait started
    Unavailable,         ///< the process has no Windows identity or no block
};

/// Wait until @p process is input-idle or exits, for at most @p timeout_ms
/// (0xFFFFFFFF: no limit). wait_input_idle_probe: a process that has exited
/// already fails before anything else is checked; one that exits during the
/// wait satisfies it whether or not it ever used USER32.
[[nodiscard]] InputIdleWait wait_for_input_idle(ProcessObject& process,
                                                u32 timeout_ms);

/// Reaper side: @p process has exited. Wakes its WaitForInputIdle waiters.
void notify_input_idle_exit(ProcessObject& process) noexcept;

} // namespace vitreo::ipc
