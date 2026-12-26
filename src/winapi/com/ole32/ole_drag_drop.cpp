// SPDX-License-Identifier: LGPL-2.1-only

/// @file ole_drag_drop.cpp
/// @brief OLE drag-and-drop: RegisterDragDrop, RevokeDragDrop and DoDragDrop.
///
/// Contract: Learn (ole2.h) and tools/oracle_probe/s7_ole_probe.expected.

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

// RegisterDragDrop / RevokeDragDrop (ole2.h). Measured
// (tools/oracle_probe/s7_ole_probe.expected):
//  - Register needs OleInitialize on the thread: CoInitialize alone gives
//    E_OUTOFMEMORY and no AddRef.
//  - A NULL or non-window hwnd is DRAGDROP_E_INVALIDHWND, a NULL target
//    E_INVALIDARG, a second registration DRAGDROP_E_ALREADYREGISTERED.
//  - Success AddRefs the target and sets the "OleDropTargetInterface" window
//    property; Revoke Releases it, and an unregistered window is
//    DRAGDROP_E_NOTREGISTERED.
namespace {
constexpr u32 kDragDropENotRegistered = 0x80040100u;
constexpr u32 kDragDropEAlreadyRegistered = 0x80040101u;
constexpr u32 kDragDropEInvalidHwnd = 0x80040102u;
constexpr char16_t kDropTargetProp[] = u"OleDropTargetInterface";
} // namespace

void ComCoreManager::impl_RevokeDragDrop(Marshaler& m) {
    const u64 hwnd = m.arg_ptr(0);
    if (hwnd == 0 || call_guest_export(m, "user32.dll", "IsWindow", {hwnd}) == 0) {
        m.set_return(kDragDropEInvalidHwnd);
        return;
    }
    GuestAddr target = 0;
    {
        std::lock_guard lock(m_drop_targets_mutex);
        auto it = m_drop_targets.find(hwnd);
        if (it == m_drop_targets.end()) {
            m.set_return(kDragDropENotRegistered);
            return;
        }
        target = it->second;
        m_drop_targets.erase(it);
    }
    const GuestAddr name = co_task_mem_alloc_guest(sizeof(kDropTargetProp));
    if (name != 0) {
        for (usize i = 0; i < std::size(kDropTargetProp); ++i) {
            (void)m.write_u16(name + i * 2, static_cast<u16>(kDropTargetProp[i]));
        }
        (void)call_guest_export(m, "user32.dll", "RemovePropW", {hwnd, name});
        co_task_mem_free_guest(name);
    }
    guest_iunknown_release(m, target);
    m.set_return(com::S_OK);
}

void ComCoreManager::impl_RegisterDragDrop(Marshaler& m) {
    const u64 hwnd = m.arg_ptr(0);
    const GuestAddr target = m.arg_ptr(1);
    if (!thread_ole_initialized(m)) {
        m.set_return(0x8007000Eu);  // E_OUTOFMEMORY (measured)
        return;
    }
    if (hwnd == 0 || call_guest_export(m, "user32.dll", "IsWindow", {hwnd}) == 0) {
        m.set_return(kDragDropEInvalidHwnd);
        return;
    }
    if (target == 0) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    {
        std::lock_guard lock(m_drop_targets_mutex);
        if (m_drop_targets.contains(hwnd)) {
            m.set_return(kDragDropEAlreadyRegistered);
            return;
        }
        m_drop_targets.emplace(hwnd, target);
    }
    (void)guest_iunknown_addref(m, target);
    const GuestAddr name = co_task_mem_alloc_guest(sizeof(kDropTargetProp));
    if (name != 0) {
        for (usize i = 0; i < std::size(kDropTargetProp); ++i) {
            (void)m.write_u16(name + i * 2, static_cast<u16>(kDropTargetProp[i]));
        }
        (void)call_guest_export(m, "user32.dll", "SetPropW", {hwnd, name, target});
        co_task_mem_free_guest(name);
    }
    m.set_return(com::S_OK);
}

void ComCoreManager::impl_DoDragDrop(Marshaler& m) {
    // HRESULT DoDragDrop(IDataObject*, IDropSource*, DWORD, DWORD* pdwEffect)
    // The modal drag loop (IDropSource::QueryContinueDrag/GiveFeedback over
    // registered IDropTargets) is not built; report E_UNEXPECTED, the
    // documented failure, rather than inventing a user cancel.
    if (m.arg_ptr(0) == 0 || m.arg_ptr(1) == 0 || m.arg_ptr(3) == 0) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ole32!DoDragDrop: modal drag loop\n");
    });
    m.set_return(0x8000FFFFu);  // E_UNEXPECTED
}

} // namespace vitreo::winapi::ole32
