// SPDX-License-Identifier: LGPL-2.1-only

/// @file ole_menu_accelerator.cpp
/// @brief ole32 accelerator and OLE menu-descriptor exports (fixed results).
///
/// IsAccelerator, OleTranslateAccelerator, OleCreateMenuDescriptor and
/// OleDestroyMenuDescriptor.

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

void ComCoreManager::impl_IsAccelerator(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2); (void)m.arg(3);
    VITREO_TRACE("[ole32] IsAccelerator -> FALSE\n");
    m.set_return(0);
}

void ComCoreManager::impl_OleTranslateAccelerator(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2);
    VITREO_TRACE("[ole32] OleTranslateAccelerator -> S_FALSE\n");
    m.set_return(com::S_FALSE);
}

void ComCoreManager::impl_OleDestroyMenuDescriptor(Marshaler& m) {
    if (m.arg(0) == 0) { m.set_return(0x80070006u /* E_HANDLE */); return; }
    VITREO_TRACE("[ole32] OleDestroyMenuDescriptor -> S_OK\n");
    m.set_return(com::S_OK);
}

void ComCoreManager::impl_OleCreateMenuDescriptor(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1);
    VITREO_TRACE("[ole32] OleCreateMenuDescriptor -> 0xFADE0001\n");
    m.set_return(0xFADE0001u);
}

} // namespace vitreo::winapi::ole32
