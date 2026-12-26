// SPDX-License-Identifier: LGPL-2.1-only

/// @file com_security_blanket.cpp
/// @brief CoInitializeSecurity and CoSetProxyBlanket: both accept the call and
/// return S_OK.

#include "com_core.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "filter_graph.hpp"
#include "ole_guid_internal.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/com/rpcrt4/rpcrt4.hpp"
#include "capsule/registry/registry.hpp"
#include "capsule/vfs/vfs.hpp"
#include "ipc/ipc_gate.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ole32 {

void ComCoreManager::impl_CoInitializeSecurity(Marshaler& m) {
    for (int i = 0; i < 9; i++) (void)m.arg(i);
    VITREO_TRACE("[ole32] CoInitializeSecurity -> S_OK\n");
    m.set_return(com::S_OK);
}

void ComCoreManager::impl_CoSetProxyBlanket(Marshaler& m) {
    for (int i = 0; i < 8; i++) (void)m.arg(i);
    VITREO_TRACE("[ole32] CoSetProxyBlanket -> S_OK\n");
    m.set_return(com::S_OK);
}

} // namespace vitreo::winapi::ole32
