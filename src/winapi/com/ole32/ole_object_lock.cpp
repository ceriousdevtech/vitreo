// SPDX-License-Identifier: LGPL-2.1-only

/// @file ole_object_lock.cpp
/// @brief ole32 object lock exports: OleLockRunning and CoLockObjectExternal.
///
/// Both validate the object pointer and answer S_OK; no lock is recorded.

#include "com_core.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "filter_graph.hpp"
#include "ole_guid_internal.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/com/rpcrt4/rpcrt4.hpp"
#include "capsule/registry/registry.hpp"
#include "capsule/vfs/vfs.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <limits>
#include <string>
#include <vector>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline ole32 {

void ComCoreManager::impl_OleLockRunning(Marshaler& m) {
    if (m.arg(0) == 0) { m.set_return(0x80070057u /* E_INVALIDARG */); return; }
    (void)m.arg(1); (void)m.arg(2);
    VITREO_TRACE("[ole32] OleLockRunning -> S_OK\n");
    m.set_return(com::S_OK);
}

void ComCoreManager::impl_CoLockObjectExternal(Marshaler& m) {
    if (m.arg(0) == 0) { m.set_return(0x80070057u /* E_INVALIDARG */); return; }
    (void)m.arg(1); (void)m.arg(2);
    VITREO_TRACE("[ole32] CoLockObjectExternal -> S_OK\n");
    m.set_return(com::S_OK);
}

} // namespace vitreo::winapi::ole32
