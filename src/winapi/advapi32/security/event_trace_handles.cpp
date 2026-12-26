// SPDX-License-Identifier: LGPL-2.1-only

/// @file event_trace_handles.cpp
/// @brief Handle tables behind event tracing (ETW) providers and consumers.
///
/// EventRegister / RegisterTraceGuids hand out provider handles and OpenTrace
/// hands out consumer handles; these tables record which ones are live.

#include "winapi/advapi32/security/security.hpp"

#include <mutex>
#include <set>

namespace vitreo::winapi::inline advapi32 {

u64 SecurityStubs::register_trace_provider() {
    std::lock_guard lock(m_trace_mutex);
    const u64 handle = m_next_trace_handle++;
    m_trace_handles.insert(handle);
    return handle;
}

bool SecurityStubs::unregister_trace_provider(u64 handle) {
    std::lock_guard lock(m_trace_mutex);
    return m_trace_handles.erase(handle) != 0;
}

u64 SecurityStubs::open_trace_consumer() {
    std::lock_guard lock(m_trace_mutex);
    const u64 handle = m_next_trace_consumer++;
    m_trace_consumers.insert(handle);
    return handle;
}

bool SecurityStubs::close_trace_consumer(u64 handle) {
    std::lock_guard lock(m_trace_mutex);
    return m_trace_consumers.erase(handle) != 0;
}

bool SecurityStubs::is_trace_consumer(u64 handle) const {
    std::lock_guard lock(m_trace_mutex);
    return m_trace_consumers.contains(handle);
}

bool SecurityStubs::is_trace_provider_registered(u64 handle) const {
    std::lock_guard lock(m_trace_mutex);
    return m_trace_handles.contains(handle);
}

} // namespace vitreo::winapi::advapi32
