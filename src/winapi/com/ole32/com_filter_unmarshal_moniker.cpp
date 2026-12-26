// SPDX-License-Identifier: LGPL-2.1-only
/// @file com_filter_unmarshal_moniker.cpp
/// @brief CoRegisterMessageFilter, CoUnmarshalInterface and CoGetObject.
///
/// Contract: Learn (objbase.h / combaseapi.h) and, where Learn is silent,
/// tools/oracle_probe/chrome_delayload_probe.c (tests/oracle_data copies;
/// x86 = x64):
///
/// CoRegisterMessageFilter(lpMessageFilter, lplpMessageFilter)
///  - an STA thread: S_OK; the new filter is AddRef'd and held; the previous
///    one goes to *lplpMessageFilter with its reference (the caller releases
///    it), or is Released when lplpMessageFilter is NULL; NULL revokes
///    (mf_sta*);
///  - an MTA thread: CO_E_NOT_SUPPORTED, *lplpMessageFilter untouched, no
///    AddRef (mf_mta);
///  - the filter is Released when the STA's final CoUninitialize runs.
///  - Known difference: Windows faults on a thread outside every apartment
///    (mf_uninit); this returns CO_E_NOTINITIALIZED. Vitreo's in-process
///    apartments make no cross-apartment calls, so no filter method is ever
///    invoked; there is no call for one to filter.
///
/// CoUnmarshalInterface(pStm, riid, ppv)
///  - NULL pStm or ppv: E_INVALIDARG, *ppv untouched (unm_null*); else *ppv
///    is NULL before anything is read;
///  - the stream starts with an OBJREF header (signature 'MEOW', flags, IID:
///    24 bytes). Fewer than 24 bytes: STG_E_READFAULT (unm_empty, nothing
///    consumed); a bad signature or flags: RPC_E_INVALID_OBJREF with the 24
///    bytes consumed (unm_junk / unm_meow_badflags);
///  - a stream from CoMarshalInterThreadInterfaceInStream unmarshals in the
///    same process to the original object, QueryInterface'd for riid; that
///    normal marshal is then spent, so a second unmarshal is
///    CO_E_OBJNOTCONNECTED (unm_roundtrip / unm_again);
///  - an OBJREF from another process: CO_E_OBJNOTCONNECTED with a one-time
///    UNIMPLEMENTED line (Vitreo writes no OBJREFs, so no exporter exists).
///
/// CoGetObject(pszName, pBindOptions, riid, ppv)
///  - NULL ppv, NULL or empty name: E_INVALIDARG; otherwise *ppv = NULL
///    first (cgo_*);
///  - "new:{CLSID}": a new object of the class, as CoCreateInstance
///    (CLSCTX_ALL) makes it; an unregistered class is REGDB_E_CLASSNOTREG
///    (cgo_new_unreg);
///  - a name with no moniker prefix and nothing else to parse ("foo", "!"):
///    MK_E_SYNTAX (cgo_foo / cgo_bang);
///  - "Elevation:" (an elevated out-of-process class object):
///    CO_E_ELEVATION_DISABLED with a one-time UNIMPLEMENTED line;
///  - any other moniker (clsid:, file, ProgID, item, URL...): MK_E_SYNTAX
///    with a one-time UNIMPLEMENTED line (MkParseDisplayName is not built).

#include "com_core.hpp"
#include "ole_helper_objects.hpp"
#include "com_core_internal.hpp"
#include "ole_guid_internal.hpp"
#include "winapi/core/marshaler.hpp"

#include <cctype>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>

namespace vitreo::winapi::inline ole32 {

namespace {

constexpr u32 kEUnexpected = 0x8000FFFFu;
constexpr u32 CO_E_NOT_SUPPORTED = 0x80004021u;
constexpr u32 CO_E_OBJNOTCONNECTED = 0x800401FDu;
constexpr u32 CO_E_ELEVATION_DISABLED = 0x80080017u;
constexpr u32 STG_E_READFAULT = 0x8003001Eu;
constexpr u32 RPC_E_INVALID_OBJREF = 0x8001011Du;
constexpr u32 MK_E_SYNTAX = 0x800401E4u;
constexpr u32 kObjrefSignature = 0x574F454Du;  // 'MEOW'
constexpr u32 kClsctxAll = 0x17u;              // INPROC_SERVER|INPROC_HANDLER|LOCAL_SERVER|REMOTE_SERVER

void unimplemented_once(const char* api, const std::string& what) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard lock(mutex);
    if (seen.insert(std::string(api) + what).second) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ole32!%s: %s\n", api, what.c_str());
    }
}

}  // namespace

u32 ComCoreManager::co_register_message_filter(Marshaler& m) {
    const GuestAddr filter = m.arg_ptr(0);
    const GuestAddr previous_out = m.arg_ptr(1);
    const GuestAddr teb = guest_teb(m);
    GuestAddr previous = 0;
    {
        std::lock_guard lock(m_com_mutex);
        auto it = m_apartments.find(teb);
        const bool initialized = it != m_apartments.end() && it->second.init_count > 0;
        if (!initialized) {
            return process_mta_alive_locked() ? CO_E_NOT_SUPPORTED : CO_E_NOTINITIALIZED;
        }
        if (!it->second.sta) return CO_E_NOT_SUPPORTED;
        previous = it->second.message_filter;
        it->second.message_filter = filter;
    }
    if (filter != 0) (void)guest_iunknown_addref(m, filter);
    if (previous_out != 0) {
        (void)m.write_ptr(previous_out, previous);
    } else if (previous != 0) {
        guest_iunknown_release(m, previous);
    }
    return com::S_OK;
}

u32 ComCoreManager::co_unmarshal_interface(Marshaler& m) {
    const GuestAddr stream = m.arg_ptr(0);
    const GuestAddr riid_ptr = m.arg_ptr(1);
    const GuestAddr out_ptr = m.arg_ptr(2);
    if (stream == 0 || out_ptr == 0) return com::E_INVALIDARG;
    (void)m.write_ptr(out_ptr, 0);
    if (riid_ptr == 0) return com::E_INVALIDARG;

    // Same-process inter-thread packets are keyed by their stream.
    InterThreadMarshal entry{};
    bool ours = false;
    {
        std::lock_guard lock(m_interthread_mutex);
        auto it = m_interthread_marshals.find(stream);
        if (it != m_interthread_marshals.end()) {
            entry = it->second;
            m_interthread_marshals.erase(it);
            m_spent_interthread_streams.insert(stream);
            ours = true;
        } else if (m_spent_interthread_streams.contains(stream)) {
            return CO_E_OBJNOTCONNECTED;
        }
    }
    if (ours) {
        const u32 hr = guest_iunknown_qi(m, entry.punk, riid_ptr, out_ptr);
        guest_iunknown_release(m, entry.punk);  // the marshal-time reference
        return hr;
    }

    // Anything else is read as an OBJREF: IStream::Read (vtable slot 3).
    if (!m_guest_call) return STG_E_READFAULT;
    const GuestAddr buffer = co_task_mem_alloc_guest(32);
    if (buffer == 0) return kEOutOfMemory;
    (void)m.write_u32(buffer + 24, 0);
    const auto vtable = m.read_ptr(stream);
    const auto read_fn = vtable.is_ok() ? m.read_ptr(static_cast<GuestAddr>(vtable.value()) + 3u * (m.cpu_is_64bit() ? 8u : 4u))
                                        : vtable;
    if (!read_fn.is_ok() || read_fn.value() == 0) {
        co_task_mem_free_guest(buffer);
        return STG_E_READFAULT;
    }
    const u64 args[4] = {stream, buffer, 24, buffer + 24};
    const u32 hr = static_cast<u32>(m_guest_call(static_cast<GuestAddr>(read_fn.value()), args, 4,
                                                 m.cpu_is_64bit()));
    const u32 got = m.read_u32(buffer + 24).value_or(0);
    u32 result = STG_E_READFAULT;
    if ((hr & 0x80000000u) == 0 && got == 24) {
        const u32 signature = m.read_u32(buffer).value_or(0);
        const u32 flags = m.read_u32(buffer + 4).value_or(0);
        const bool known_flags = flags == 1 || flags == 2 || flags == 4 || flags == 8;
        std::vector<u8> header(24);
        (void)m.memory().read_bytes(buffer, header.data(), header.size());
        std::optional<u32> handled;
        if (signature == kObjrefSignature && known_flags) {
            // OBJREFs CoMarshalInterface wrote in this process, and custom
            // ones (ole_helper_objects.cpp).
            handled = helper_objects().unmarshal_objref(m, stream, header, riid_ptr, out_ptr);
        }
        if (handled) {
            result = *handled;
        } else if (signature != kObjrefSignature || !known_flags) {
            result = RPC_E_INVALID_OBJREF;
        } else {
            unimplemented_once("CoUnmarshalInterface",
                               "an OBJREF exported by another process (no DCOM object exporter)");
            result = CO_E_OBJNOTCONNECTED;
        }
    }
    co_task_mem_free_guest(buffer);
    return result;
}

u32 ComCoreManager::co_get_object(Marshaler& m) {
    const GuestAddr name_ptr = m.arg_ptr(0);
    const GuestAddr riid_ptr = m.arg_ptr(2);
    const GuestAddr out_ptr = m.arg_ptr(3);
    if (out_ptr == 0) return com::E_INVALIDARG;
    (void)m.write_ptr(out_ptr, 0);
    if (name_ptr == 0 || riid_ptr == 0) return com::E_INVALIDARG;
    const std::string name = m.read_wide_string(name_ptr, 32768).value_or("");
    if (name.empty()) return com::E_INVALIDARG;

    const auto colon = name.find(':');
    std::string prefix = colon == std::string::npos ? std::string() : name.substr(0, colon);
    for (char& c : prefix) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (prefix == "new") {
        Guid clsid{};
        if (!parse_guid_string(std::string_view(name).substr(colon + 1), clsid)) return MK_E_SYNTAX;
        const GuestAddr clsid_ptr = co_task_mem_alloc_guest(sizeof(Guid));
        if (clsid_ptr == 0) return kEOutOfMemory;
        (void)m.write_struct(clsid_ptr, clsid);
        bool ok = false;
        const u32 hr = call_export(m, "ole32.dll", "CoCreateInstance",
                                   {clsid_ptr, 0, kClsctxAll, riid_ptr, out_ptr}, ok);
        co_task_mem_free_guest(clsid_ptr);
        return ok ? hr : kEUnexpected;
    }
    if (prefix == "elevation") {
        unimplemented_once("CoGetObject", "the Elevation moniker (elevated out-of-process class objects)");
        return CO_E_ELEVATION_DISABLED;
    }
    if (colon == std::string::npos) {
        // "foo", "!": with no prefix this would be a file or ProgID name.
        if (name.find_first_not_of('!') == std::string::npos) return MK_E_SYNTAX;
        unimplemented_once("CoGetObject", "file and ProgID display names (no MkParseDisplayName)");
        return MK_E_SYNTAX;
    }
    unimplemented_once("CoGetObject", "the \"" + prefix + ":\" moniker (no MkParseDisplayName)");
    return MK_E_SYNTAX;
}

}  // namespace vitreo::winapi::ole32
