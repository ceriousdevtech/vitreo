// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <mach/mach.h>

#include <utility>

/// @file idle_cores.hpp
/// @brief How much of the machine nothing uses.

namespace vitreo::graphics {

/// The cores that ran nothing, of any program, between two calls of take().
class IdleCores {
public:
    /// Their mean number since the last call, or since the first one ever;
    /// negative when nothing can be said (that first call, or none counted).
    [[nodiscard]] double take() noexcept {
        // Not host_statistics: asked more than about once a second, that one
        // answers with what it said before.
        const mach_port_t host = ::mach_host_self();
        natural_t cores = 0;
        processor_info_array_t info = nullptr;
        mach_msg_type_number_t count = 0;
        const kern_return_t got =
            ::host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &cores, &info, &count);
        (void)::mach_port_deallocate(::mach_task_self(), host);
        if (got != KERN_SUCCESS) return -1;
        // Each core's counters wrap by themselves; so do their sums here.
        natural_t all = 0;
        natural_t idle = 0;
        const auto* load = reinterpret_cast<const processor_cpu_load_info*>(info);
        for (natural_t core = 0; core < cores; ++core) {
            for (const natural_t ticks : load[core].cpu_ticks) all += ticks;
            idle += load[core].cpu_ticks[CPU_STATE_IDLE];
        }
        (void)::vm_deallocate(::mach_task_self(), reinterpret_cast<vm_address_t>(info),
                              count * sizeof(integer_t));
        const natural_t since = all - std::exchange(m_all, all);
        const natural_t unused = idle - std::exchange(m_idle, idle);
        if (std::exchange(m_first, false) || since == 0) return -1;
        return static_cast<double>(cores) * unused / since;
    }

private:
    natural_t m_all{0};
    natural_t m_idle{0};
    bool m_first{true};
};

}  // namespace vitreo::graphics
