// SPDX-License-Identifier: LGPL-2.1-only

/// @file com_interthread_marshal.cpp
/// @brief Inter-thread interface marshaling through a stream.
///
/// CoMarshalInterThreadInterfaceInStream, CoGetInterfaceAndReleaseStream and
/// CoReleaseMarshalData.

#include "com_core.hpp"
#include "ole_helper_objects.hpp"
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

void ComCoreManager::impl_CoMarshalInterThreadInterfaceInStream(Marshaler& m) {
    // HRESULT CoMarshalInterThreadInterfaceInStream(REFIID riid, LPUNKNOWN pUnk,
    //                                               LPSTREAM *ppStm)
    //
    // Same-process stand-in: create an empty IStream and remember (iid, punk)
    // keyed by that stream. CoGetInterfaceAndReleaseStream reconstitutes via
    // QI. This is a same-process handoff, not a real OBJREF.
    const GuestAddr riid_ptr = m.arg_ptr(0);
    const GuestAddr punk = m.arg_ptr(1);
    const GuestAddr out_ptr = m.arg_ptr(2);

    if (riid_ptr == 0 || punk == 0 || out_ptr == 0) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    (void)m.write_ptr(out_ptr, 0);

    auto iid_r = m.read_struct<Guid>(riid_ptr);
    if (!iid_r.is_ok()) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    if (!m_guest_call) {
        VITREO_TRACE("[ole32] CoMarshalInterThreadInterfaceInStream -> "
                     "E_NOTIMPL (no guest_call)\n");
        m.set_return(0x80004001u); // E_NOTIMPL
        return;
    }

    const GuestAddr stream = create_memory_stream(m, 0, 0);
    if (stream == 0) {
        m.set_return(0x8007000Eu); // E_OUTOFMEMORY
        return;
    }

    (void)guest_iunknown_addref(m, punk);

    {
        std::lock_guard lock(m_interthread_mutex);
        m_interthread_marshals[stream] =
            InterThreadMarshal{iid_r.value(), punk};
        m_spent_interthread_streams.erase(stream);
    }

    if (m.write_ptr(out_ptr, stream).is_err()) {
        guest_iunknown_release(m, punk);
        std::lock_guard lock(m_interthread_mutex);
        m_interthread_marshals.erase(stream);
        m.set_return(com::E_INVALIDARG);
        return;
    }

    VITREO_TRACE("[ole32] CoMarshalInterThreadInterfaceInStream("
                 "punk=0x%08x) -> stream=0x%08x\n",
                 static_cast<unsigned>(punk), static_cast<unsigned>(stream));
    m.set_return(com::S_OK);
}

void ComCoreManager::impl_CoGetInterfaceAndReleaseStream(Marshaler& m) {
    // HRESULT CoGetInterfaceAndReleaseStream(LPSTREAM pStm, REFIID riid,
    //                                        LPVOID *ppv)
    const GuestAddr stream = m.arg_ptr(0);
    const GuestAddr riid_ptr = m.arg_ptr(1);
    const GuestAddr out_ptr = m.arg_ptr(2);

    if (stream == 0 || riid_ptr == 0 || out_ptr == 0) {
        m.set_return(com::E_INVALIDARG);
        return;
    }
    (void)m.write_ptr(out_ptr, 0);

    InterThreadMarshal entry{};
    {
        std::lock_guard lock(m_interthread_mutex);
        auto it = m_interthread_marshals.find(stream);
        if (it == m_interthread_marshals.end()) {
            VITREO_TRACE("[ole32] CoGetInterfaceAndReleaseStream("
                         "stream=0x%08x) -> E_INVALIDARG (unknown stream)\n",
                         static_cast<unsigned>(stream));
            // Still release the stream object if it is one of ours.
            guest_iunknown_release(m, stream);
            m.set_return(com::E_INVALIDARG);
            return;
        }
        entry = it->second;
        m_interthread_marshals.erase(it);
    }

    const u32 hr = guest_iunknown_qi(m, entry.punk, riid_ptr, out_ptr);
    // Drop the marshal-time AddRef regardless of QI outcome.
    guest_iunknown_release(m, entry.punk);
    // Release the stream (API contract).
    guest_iunknown_release(m, stream);

    auto out_r = m.read_ptr(out_ptr);
    VITREO_TRACE("[ole32] CoGetInterfaceAndReleaseStream(stream=0x%08x) "
                 "-> hr=0x%08x iface=0x%08x\n",
                 static_cast<unsigned>(stream), hr,
                 static_cast<unsigned>(out_r.value_or(0)));
    m.set_return(hr);
}

void ComCoreManager::impl_CoReleaseMarshalData(Marshaler& m) {
    constexpr u32 STG_E_INVALIDPOINTER = 0x80030009u;
    const GuestAddr stream = m.arg_ptr(0);
    if (stream == 0) {
        m.set_return(STG_E_INVALIDPOINTER);
        return;
    }

    GuestAddr punk = 0;
    bool spent = false;
    {
        std::lock_guard lock(m_interthread_mutex);
        auto found = m_interthread_marshals.find(stream);
        if (found != m_interthread_marshals.end()) {
            punk = found->second.punk;
            m_interthread_marshals.erase(found);
            m_spent_interthread_streams.insert(stream);
        } else if (m_spent_interthread_streams.contains(stream)) {
            spent = true;  // an inter-thread packet already consumed
        }
    }
    if (punk == 0 && !spent) {
        // A packet CoMarshalInterface wrote (ole_helper_objects.cpp).
        if (auto handled = helper_objects().release_objref(m, stream)) {
            m.set_return(*handled);
            return;
        }
    }
    if (punk == 0) {
        VITREO_TRACE("[ole32] CoReleaseMarshalData(stream=0x%08x) "
                     "-> E_INVALIDARG (unknown packet)\n",
                     static_cast<unsigned>(stream));
        m.set_return(com::E_INVALIDARG);
        return;
    }
    guest_iunknown_release(m, punk);
    VITREO_TRACE("[ole32] CoReleaseMarshalData(stream=0x%08x) -> S_OK\n",
                 static_cast<unsigned>(stream));
    m.set_return(com::S_OK);
}

} // namespace vitreo::winapi::ole32
