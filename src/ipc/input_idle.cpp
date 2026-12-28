// SPDX-License-Identifier: LGPL-2.1-only
/// @file input_idle.cpp

#include "ipc/input_idle.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "ipc/shared_memory.hpp"
#include "platform/host_address_wait.hpp"

#include <chrono>
#include <string>
#include <unistd.h>

namespace vitreo::ipc {

namespace {

constexpr usize kBlockBytes = 4096;
constexpr u32 kInfinite = 0xFFFFFFFFu;

/// The block installed on @p process, opened on first use. Once installed it
/// lives as long as the object, which is never freed.
InputIdleBlock* attach(ProcessObject& process) {
    if (auto* block = process.input_idle.load(std::memory_order_acquire)) {
        return block;
    }
    auto opened = InputIdleBlock::open(windows_process_id(process), process.pid);
    if (!opened) return nullptr;
    InputIdleBlock* expected = nullptr;
    if (process.input_idle.compare_exchange_strong(expected, opened.get(),
                                                   std::memory_order_seq_cst)) {
        return opened.release();
    }
    return expected;
}

} // namespace

std::unique_ptr<InputIdleBlock> InputIdleBlock::open(u32 client_id,
                                                     pid_t host_pid) {
    if (client_id == 0 || host_pid <= 0) return nullptr;
    // The host pid alone can be reused, and a client ID alone is only
    // process-local without a capsule scope.
    const std::string name = "Vitreo.InputIdle." + std::to_string(client_id) +
                             "." + std::to_string(host_pid);
    auto shm = SharedMemory::create_or_open(name, kBlockBytes, /*create=*/true);
    if (!shm) return nullptr;
    void* map = shm->map_view(0, kBlockBytes);
    if (map == nullptr) return nullptr;
    std::unique_ptr<InputIdleBlock> block(new InputIdleBlock());
    block->m_shm = std::move(shm);
    block->m_map = map;
    block->m_word = static_cast<std::atomic<u32>*>(map);
    return block;
}

InputIdleBlock::~InputIdleBlock() {
    SharedMemory::unmap_view(m_map, kBlockBytes);
}

void InputIdleBlock::publish(u32 bits) noexcept {
    if ((state() & bits) == bits) return;
    m_word->fetch_or(bits, std::memory_order_acq_rel);
    (void)platform::address_wake_all(m_word, sizeof(u32),
                                     ::vitreo::platform::kAddressWakeShared);
}

void InputIdleBlock::wait_while(u32 seen, u32 timeout_ms) noexcept {
    if (timeout_ms == kInfinite) {
        (void)platform::address_wait(m_word, seen, sizeof(u32),
                                     ::vitreo::platform::kAddressWaitShared);
        return;
    }
    if (timeout_ms == 0) return;
    (void)platform::address_wait_with_timeout(
        m_word, seen, sizeof(u32), ::vitreo::platform::kAddressWaitShared,
        OS_CLOCK_MACH_ABSOLUTE_TIME, static_cast<u64>(timeout_ms) * 1000000ull);
}

InputIdleBlock* current_process_input_idle() {
    // Never unmapped: guest threads may still publish while the host exits.
    static InputIdleBlock* const block =
        InputIdleBlock::open(guest_process_id(), ::getpid()).release();
    return block;
}

InputIdleWait wait_for_input_idle(ProcessObject& process, u32 timeout_ms) {
    InputIdleBlock* block = attach(process);
    if (block == nullptr) {
        ipc_log("WaitForInputIdle: no input-idle block for pid=%d client=%u",
                static_cast<int>(process.pid), windows_process_id(process));
        return InputIdleWait::Unavailable;
    }
    // Pairs with notify_input_idle_exit: either the reaper sees the block
    // installed and sets kExited, or this thread sees `exited`.
    std::atomic_thread_fence(std::memory_order_seq_cst);

    if (process.exited.load(std::memory_order_acquire) ||
        (block->state() & InputIdleBlock::kExited) != 0) {
        return InputIdleWait::AlreadyExited;
    }

    using namespace std::chrono;
    const bool infinite = timeout_ms == kInfinite;
    const auto deadline =
        steady_clock::now() + milliseconds(infinite ? 0 : timeout_ms);
    for (;;) {
        const bool exited = process.exited.load(std::memory_order_acquire);
        const u32 state = block->state();
        if (state & InputIdleBlock::kInputIdle) return InputIdleWait::Idle;
        if (state & InputIdleBlock::kConsole) return InputIdleWait::NotGuiProcess;
        if (exited || (state & InputIdleBlock::kExited)) {
            return InputIdleWait::ExitedWhileWaiting;
        }
        u32 wait_ms = kInfinite;
        if (!infinite) {
            const auto left = ceil<milliseconds>(deadline - steady_clock::now());
            if (left.count() <= 0) return InputIdleWait::Timeout;
            wait_ms = static_cast<u32>(left.count());
        }
        block->wait_while(state, wait_ms);
    }
}

void notify_input_idle_exit(ProcessObject& process) noexcept {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (auto* block = process.input_idle.load(std::memory_order_seq_cst)) {
        block->publish(InputIdleBlock::kExited);
    }
}

} // namespace vitreo::ipc
