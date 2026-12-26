// SPDX-License-Identifier: LGPL-2.1-only

/// @file ole_clipboard.cpp
/// @brief The OLE clipboard: OleGetClipboard, OleSetClipboard,
/// OleIsCurrentClipboard and OleFlushClipboard.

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

void ComCoreManager::impl_OleGetClipboard(Marshaler& m) {
    (void)m.arg(0);
    VITREO_TRACE("[ole32] OleGetClipboard -> E_FAIL\n");
    m.set_return(0x80004005u);
}

// ---- OLE clipboard ------------------------------------------------------
//
// Learn: https://learn.microsoft.com/en-us/windows/win32/api/ole2/nf-ole2-olesetclipboard
// Placing an IDataObject on the clipboard means rendering its formats through
// the object's own IDataObject::GetData. Vitreo has no bridge from a guest
// data object to the host pasteboard, so the data never reaches the
// clipboard; CLIPBRD_E_CANT_SET is the documented failure for exactly that,
// and it keeps OleGetClipboard's answer consistent.
void ComCoreManager::impl_OleSetClipboard(Marshaler& m) {
    constexpr u32 CLIPBRD_E_CANT_SET = 0x800401D0u;
    const GuestAddr data_object = m.arg_ptr(0);
    VITREO_TRACE("[ole32] OleSetClipboard(0x%llx) -> CLIPBRD_E_CANT_SET\n",
                 static_cast<unsigned long long>(data_object));
    m.set_return(CLIPBRD_E_CANT_SET);
}

// S_OK only when the object *is* the current clipboard owner. Nothing ever
// becomes the owner here, so the answer is always S_FALSE -- which is what a
// caller checks before deciding whether it still has to flush.
void ComCoreManager::impl_OleIsCurrentClipboard(Marshaler& m) {
    (void)m.arg(0);
    VITREO_TRACE("[ole32] OleIsCurrentClipboard -> S_FALSE\n");
    m.set_return(com::S_FALSE);
}

// Renders the owned object's data so it outlives the owner and releases
// ownership. With no OLE clipboard owner there is nothing to render, and
// Windows returns S_OK for that case too.
void ComCoreManager::impl_OleFlushClipboard(Marshaler& m) {
    VITREO_TRACE("[ole32] OleFlushClipboard -> S_OK\n");
    m.set_return(com::S_OK);
}

} // namespace vitreo::winapi::ole32
