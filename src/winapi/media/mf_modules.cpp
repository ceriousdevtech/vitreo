// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/media/mf_modules.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mf/mf_session_exports.hpp"
#include "winapi/media/mf_inproc_classes.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_core_exports.hpp"
#include "winapi/media/mfplat/mf_dxgi_exports.hpp"
#include "winapi/media/mfplat/mf_inventory_exports.hpp"
#include "winapi/media/mfplat/mf_transform_exports.hpp"
#include "winapi/media/mfplat/mfplat.hpp"
#include "winapi/media/mfreadwrite/mfreadwrite_exports.hpp"
#include "winapi/media/mfsrc/mf_source_exports.hpp"

#include <unordered_map>
#include <unordered_set>

namespace vitreo::winapi::inline media {

namespace {

constexpr u32 kSOk = 0;
constexpr u32 kSelfRegClass = 0x80040201u;       // SELFREG_E_CLASS

void mfplat_MFStartup(Marshaler& m, MfPlatManager& mgr) {
    const u32 version = m.arg32(0);
    (void)m.arg32(1);  // MFSTARTUP_NOSOCKET / LITE / FULL: accepted alike (recorded)
    m.set_return(mgr.startup(version));
}

void mfplat_MFShutdown(Marshaler& m, MfPlatManager& mgr) { m.set_return(mgr.shutdown(m)); }

constexpr ExportRow<MfPlatManager> kGateOnStartupExports[] = {
    row<MfPlatManager, mfplat_MFStartup>("MFStartup", 0, 8),
    row<MfPlatManager, mfplat_MFShutdown>("MFShutdown", 0, 0),
};

/// Gate-on MFStartup / MFShutdown (mfapi.h; Learn MFStartup / MFShutdown):
/// the version check and the startup reference of MfPlatManager::startup
/// (recorded mf_startup_probe: S_OK, MF_E_BAD_STARTUP_VERSION for a major
/// above 2, flags accepted) and the platform shutdown that ends the
/// process-local registrations and the work queues (MfPlatManager::
/// shutdown(Marshaler&); recorded unbalanced MFShutdown -> S_OK).
DllExports gate_on_startup_exports(MfPlatManager& mgr) {
    DllExports e;
    append_rows(e, kGateOnStartupExports, mgr);
    return e;
}

// DllCanUnloadNow: built-in modules are never unmapped, S_OK as before.
void mf_server_DllCanUnloadNow(Marshaler& m) { m.set_return(kSOk); }

void mf_server_DllRegisterServer(Marshaler& m) { m.set_return(kSelfRegClass); }

void mf_server_DllUnregisterServer(Marshaler& m) { m.set_return(kSelfRegClass); }

constexpr ExportRow<void> kServerUnloadExports[] = {
    row<void, mf_server_DllCanUnloadNow>("DllCanUnloadNow", 0, 0),
};

constexpr ExportRow<void> kServerSelfRegExports[] = {
    row<void, mf_server_DllRegisterServer>("DllRegisterServer", 0, 0),
    row<void, mf_server_DllUnregisterServer>("DllUnregisterServer", 0, 0),
};

/// DllGetClassObject / DllCanUnloadNow of an in-process server DLL over
/// mf_dll_get_class_object. A self-registering DLL keeps the table's
/// Dll(Un)RegisterServer refusal (SELFREG_E_CLASS): the capsule seed
/// registers the inbox classes; re-running a server's own registration
/// (its DMO category and MFT rows) is not reproduced.
DllExports server_exports(MfPlatManager& mgr, const char* dll, bool self_registering) {
    DllExports e;
    append_rows(e, kServerUnloadExports);
    e.entries.push_back(ExportEntry{
        "DllGetClassObject", 0,
        [&mgr, dll](Marshaler& m) {
            m.set_return(mf_dll_get_class_object(mgr, dll, m, m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2)));
        },
        12});
    if (self_registering) append_rows(e, kServerSelfRegExports);
    return e;
}

}  // namespace

void replace_exports(DllExports& into, DllExports&& from) {
    std::unordered_map<std::string, usize> index;
    for (usize i = 0; i < into.entries.size(); ++i) index.emplace(into.entries[i].name, i);
    for (auto& e : from.entries) {
        auto it = index.find(e.name);
        if (it != index.end()) {
            into.entries[it->second] = std::move(e);
        } else {
            index.emplace(e.name, into.entries.size());
            into.entries.push_back(std::move(e));
        }
    }
    for (auto& f : from.forwarders) into.forwarders.push_back(std::move(f));
}

bool has_duplicate_exports(const DllExports& e) {
    std::unordered_set<std::string> seen;
    for (const auto& x : e.entries) {
        if (x.name.empty()) continue;
        if (!seen.insert(x.name).second) return true;
    }
    return false;
}

std::vector<MfModule> create_media_foundation_modules(MfPlatManager& mgr, bool ws8) {
    std::vector<MfModule> out;
    if (!ws8) {
        out.push_back({"mfplat.dll", create_mfplat_thunks(mgr)});
        out.push_back({"mfreadwrite.dll", create_mfreadwrite_thunks()});
        out.push_back({"evr.dll", create_evr_thunks()});
        out.push_back({"msmpeg2vdec.dll", create_msmpeg2vdec_thunks()});
        out.push_back({"dxva2.dll", create_dxva2_thunks()});
        return out;
    }
    // mfplat.dll: the live table, then M1, M2, M4, M5, M6 by name, the M7
    // factory inventory, then the gate-on MFStartup / MFShutdown.
    DllExports mfplat = create_mfplat_thunks(mgr);
    replace_exports(mfplat, create_mfplat_core_exports(mgr));
    replace_exports(mfplat, create_mfplat_transform_exports(mgr));
    replace_exports(mfplat, create_mfplat_dxgi_exports(mgr));
    replace_exports(mfplat, create_mfplat_source_exports(mgr));
    replace_exports(mfplat, create_mfplat_session_exports(mgr));
    replace_exports(mfplat, create_mfplat_inventory_exports(mgr));
    replace_exports(mfplat, gate_on_startup_exports(mgr));
    out.push_back({"mfplat.dll", std::move(mfplat)});

    // mf.dll: the Media Session and the rest of M6 (recorded: mf.dll serves
    // none of the in-process classes, so its DllGetClassObject keeps the
    // live table's CLASS_E_CLASSNOTAVAILABLE).
    DllExports mf = create_mf_thunks(&mgr);
    replace_exports(mf, create_mf_session_exports(mgr));
    out.push_back({"mf.dll", std::move(mf)});

    DllExports mfreadwrite = create_mfreadwrite_thunks();
    replace_exports(mfreadwrite, create_mfreadwrite_exports(mgr));
    replace_exports(mfreadwrite, server_exports(mgr, "mfreadwrite.dll", false));
    out.push_back({"mfreadwrite.dll", std::move(mfreadwrite)});

    DllExports evr = create_evr_thunks();
    replace_exports(evr, create_evr_exports(mgr));
    {
        DllExports s = server_exports(mgr, "evr.dll", true);
        // evr.dll keeps the table's Dll(Un)RegisterServer refusal too.
        replace_exports(evr, std::move(s));
    }
    out.push_back({"evr.dll", std::move(evr)});

    DllExports dxva2 = create_dxva2_thunks();
    replace_exports(dxva2, create_dxva2_exports(mgr));
    out.push_back({"dxva2.dll", std::move(dxva2)});

    for (const auto& s : mf_server_dlls()) out.push_back({s.dll, server_exports(mgr, s.dll, s.self_registering)});
    return out;
}

}  // namespace vitreo::winapi::media
