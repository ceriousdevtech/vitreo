#include "runtime/execution/crossing_thread.hpp"

#include "runtime/execution/guest_run_loop.hpp"
#include "winapi/system/ntdll/error/error.hpp"

namespace vitreo::cli {

CrossingThread::CrossingThread() noexcept
    : last_error(*winapi::last_error_slot()),
      fp(math::thread_fp_environment()),
      host_fp(math::host_fp_environment_installed(fp)),
      leaving_levels(*leaving_callback_levels_flag()),
      lease(*cpu::jit::JitCodeArena::ArenaReadLease::thread_state()) {}

const u8* GuestPageView::locate(const GuestMemory& memory, GuestAddr addr,
                                usize size) noexcept {
    // The sequences first: a change that lands while the page is being
    // located leaves them behind, and the next find() locates it again.
    const u64 translation = memory.translation_generation();
    const u64 protection = memory.protect_sequence();
    const GuestAddr offset = addr & (kPage - 1);
    if (size <= kPage - offset) {
        if (const u8* const page = memory.host_ptr(addr - offset, kPage)) {
            m_memory = &memory;
            m_host = page;
            m_page = addr - offset;
            m_translation = translation;
            m_protection = protection;
            return page + offset;
        }
    }
    // Not one whole readable page: only what was asked for, every time.
    return memory.host_ptr(addr, size);
}

}  // namespace vitreo::cli
