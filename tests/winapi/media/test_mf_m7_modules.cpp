// SPDX-License-Identifier: LGPL-2.1-only
//
// One assembly for every Media Foundation module, for both states of the
// gate, and the in-process class table (recorded
// tests/oracle_data/mf_m7_probe{64,32}.expected "== M7 inproc servers").
#include "mf_m7_live_fixture.hpp"
#include "vitreo/com_iids.hpp"

#include "winapi/media/mf/mf_session_exports.hpp"
#include "winapi/media/mf_inproc_classes.hpp"
#include "winapi/media/mfplat/mf_core_exports.hpp"
#include "winapi/media/mfplat/mf_dxgi_exports.hpp"
#include "winapi/media/mfplat/mf_transform_exports.hpp"
#include "winapi/media/mfplat/mfplat.hpp"
#include "winapi/media/mfreadwrite/mfreadwrite_exports.hpp"
#include "winapi/media/mfsrc/mf_source_exports.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/loader/module.hpp"

#include <set>
#include <unordered_map>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr u32 kClassNotAvailable = 0x80040111u;

std::set<std::string> dll_set(const std::vector<MfModule>& mods) {
    std::set<std::string> s;
    for (const auto& m : mods) s.insert(m.dll);
    return s;
}

const ExportEntry* find_entry(const DllExports& t, const std::string& name) {
    for (const auto& e : t.entries)
        if (e.name == name) return &e;
    return nullptr;
}

/// The x86 stdcall bytes of every SDK import-library export (mf_export_table.inc).
std::unordered_map<std::string, u16> import_library_bytes(const std::string& dll) {
    struct Row { const char* dll; const char* name; u16 bytes; };
#define HRESULT 0
#define BOOL 0
#define PTR 0
#define VOID 0
#define I64 0
#define MF_EXPORT(d, n, b, k) Row{d, n, static_cast<u16>(b)},
    static constexpr Row kTable[] = {
#include "winapi/media/mfplat/mf_export_table.inc"
    };
#undef MF_EXPORT
#undef HRESULT
#undef BOOL
#undef PTR
#undef VOID
#undef I64
    std::unordered_map<std::string, u16> out;
    for (const Row& r : kTable)
        if (dll == r.dll) out[r.name] = r.bytes;
    return out;
}

class MfM7Modules : public MfM7LiveFixture {};

TEST_P(MfM7Modules, KillSwitchTablesAreTodays) {
    auto mods = create_media_foundation_modules(mgr, false);
    EXPECT_EQ(dll_set(mods), (std::set<std::string>{"mfplat.dll", "mfreadwrite.dll", "evr.dll", "msmpeg2vdec.dll",
                                                     "dxva2.dll"}));
    std::map<std::string, DllExports> today;
    today["mfplat.dll"] = create_mfplat_thunks(mgr);
    today["mfreadwrite.dll"] = create_mfreadwrite_thunks();
    today["evr.dll"] = create_evr_thunks();
    today["msmpeg2vdec.dll"] = create_msmpeg2vdec_thunks();
    today["dxva2.dll"] = create_dxva2_thunks();
    for (const auto& m : mods) {
        const DllExports& t = today.at(m.dll);
        ASSERT_EQ(m.exports.entries.size(), t.entries.size()) << m.dll;
        for (usize i = 0; i < t.entries.size(); ++i) {
            EXPECT_EQ(m.exports.entries[i].name, t.entries[i].name) << m.dll;
            EXPECT_EQ(m.exports.entries[i].stdcall_bytes, t.entries[i].stdcall_bytes) << m.dll << "!" << t.entries[i].name;
        }
    }
}

TEST_P(MfM7Modules, GateOnDllSet) {
    auto mods = create_media_foundation_modules(mgr, true);
    std::set<std::string> want = {"mfplat.dll", "mf.dll", "mfreadwrite.dll", "evr.dll", "msmpeg2vdec.dll", "dxva2.dll"};
    for (const auto& c : mf_inproc_classes()) want.insert(c.dll);
    EXPECT_EQ(dll_set(mods), want);
}

TEST_P(MfM7Modules, NoDuplicateNames) {
    for (bool ws8 : {false, true})
        for (const auto& m : create_media_foundation_modules(mgr, ws8))
            EXPECT_FALSE(has_duplicate_exports(m.exports)) << m.dll << " ws8=" << ws8;
}

// Every gate-on module's synthetic image publishes its whole export directory:
// an export table larger than the image's slots used to be published with no
// export directory at all ("synthetic export image overflow", mfplat.dll's
// 1861 exports in one 64 KiB slot), so a guest that walks the PE export table
// (GetProcAddress over the image, a protector's import check) found nothing.
TEST_P(MfM7Modules, EverySyntheticImageHoldsItsExportDirectory) {
    for (const auto& m : create_media_foundation_modules(mgr, true)) {
        SCOPED_TRACE(m.dll);
        GuestMemory memory;
        if (is64) memory.set_maximum_user_address(0x00007FFF'FFFEFFFFULL);
        capsule::Vfs vfs;
        ThunkRegistry registry(is64 ? 0x00007FFB'00000000ULL : 0x70000000);
        ModuleManager modules(registry);
        modules.attach_dynamic_loader(memory, vfs, is64);
        DllExports copy = m.exports;
        usize named = 0;
        // Internal entries (runtime tail targets) are absent from guest lookup by design.
        for (const auto& e : copy.entries) named += (e.name.empty() || e.internal) ? 0 : 1;
        ASSERT_TRUE(registry.register_dll(m.dll, std::move(copy)).is_ok());
        const GuestAddr base = modules.load_library(m.dll);
        ASSERT_NE(base, 0u);
        ASSERT_EQ(memory.read_u16(base).value(), 0x5A4Du);
        const GuestAddr optional = base + memory.read_u32(base + 0x3C).value() + 24;
        const GuestAddr directory = optional + (is64 ? 0x70 : 0x60);
        const u32 export_rva = memory.read_u32(directory).value();
        ASSERT_NE(export_rva, 0u) << "no export directory";
        const GuestAddr table = base + export_rva;
        EXPECT_EQ(memory.read_u32(table + 24).value(), named);  // NumberOfNames
        for (const auto& e : m.exports.entries)
            if (!e.name.empty() && !e.internal && modules.get_proc_address(base, e.name) == 0)
                ADD_FAILURE() << "unresolved " << e.name;
        // The last named export resolves through the image's own table.
        std::string last;
        for (const auto& e : m.exports.entries)
            if (!e.name.empty() && !e.internal) last = e.name;
        ASSERT_FALSE(last.empty());
        EXPECT_NE(modules.get_proc_address(base, last), 0u) << last;
    }
}

TEST_P(MfM7Modules, EveryStagedNameIsServedByTheStagedHandler) {
    auto mods = create_media_foundation_modules(mgr, true);
    std::map<std::string, const DllExports*> by_dll;
    for (const auto& m : mods) by_dll[m.dll] = &m.exports;
    struct Staged { const char* dll; DllExports t; };
    std::vector<Staged> staged;
    staged.push_back({"mfplat.dll", create_mfplat_core_exports(mgr)});
    staged.push_back({"mfplat.dll", create_mfplat_transform_exports(mgr)});
    staged.push_back({"mfplat.dll", create_mfplat_dxgi_exports(mgr)});
    staged.push_back({"mfplat.dll", create_mfplat_source_exports(mgr)});
    staged.push_back({"mfplat.dll", create_mfplat_session_exports(mgr)});
    staged.push_back({"mf.dll", create_mf_session_exports(mgr)});
    staged.push_back({"mfreadwrite.dll", create_mfreadwrite_exports(mgr)});
    staged.push_back({"evr.dll", create_evr_exports(mgr)});
    staged.push_back({"dxva2.dll", create_dxva2_exports(mgr)});
    // A later staged table wins a name an earlier one also has (milestone order).
    std::map<std::pair<std::string, std::string>, const ExportEntry*> last;
    for (const auto& s : staged)
        for (const auto& e : s.t.entries) last[{s.dll, e.name}] = &e;
    for (const auto& [key, e] : last) {
        if (key.second == "MFStartup" || key.second == "MFShutdown") continue;  // the gate-on pair wins
        const ExportEntry* got = find_entry(*by_dll.at(key.first), key.second);
        ASSERT_NE(got, nullptr) << key.first << "!" << key.second;
        // Which handler serves the name is proven by ReplaceExportsByNameFromWins
        // (replace_exports applies the staged tables in this order).
        EXPECT_EQ(got->direct.fn, e->direct.fn) << key.first << "!" << key.second;
        EXPECT_EQ(got->stdcall_bytes, e->stdcall_bytes) << key.first << "!" << key.second;
    }
}

TEST_P(MfM7Modules, ReplaceExportsByNameFromWins) {
    auto entry = [](const char* name, u32 tag) {
        return ExportEntry{name, 0, [tag](Marshaler& m) { m.set_return(tag); }, 4};
    };
    DllExports into, from;
    into.entries = {entry("A", 1), entry("B", 2), entry("C", 3)};
    from.entries = {entry("B", 20), entry("D", 40)};
    replace_exports(into, std::move(from));
    ASSERT_EQ(into.entries.size(), 4u);
    EXPECT_FALSE(has_duplicate_exports(into));
    std::vector<std::pair<std::string, u32>> got;
    for (auto& e : into.entries) {
        e.handler(marshaler);
        got.emplace_back(e.name, static_cast<u32>(cpu.gpr.rax));
    }
    EXPECT_EQ(got, (std::vector<std::pair<std::string, u32>>{{"A", 1}, {"B", 20}, {"C", 3}, {"D", 40}}));
}

TEST_P(MfM7Modules, StdcallBytesMatchTheImportLibraries) {
    for (const auto& m : create_media_foundation_modules(mgr, true)) {
        const auto lib = import_library_bytes(m.dll);
        for (const auto& e : m.exports.entries) {
            auto it = lib.find(e.name);
            if (it == lib.end()) continue;  // Dll* COM entry points, not in the SDK import libraries
            EXPECT_EQ(e.stdcall_bytes, it->second) << m.dll << "!" << e.name;
        }
    }
}

TEST_P(MfM7Modules, StartupSucceedsThroughTheMergedTable) {
    load_modules(true);
    EXPECT_EQ(call32("mfplat.dll", "MFStartup", {0x20070, 0}), 0u);
    EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
    load_modules(false, false);
    EXPECT_EQ(call32("mfplat.dll", "MFStartup", {0x20070, 0}), 0x80004001u);  // the kill switch: today's E_NOTIMPL
}

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7Modules, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

// ---------------------------------------------------------------- in-process classes
class MfM7InprocClasses : public MfM7LiveFixture {
protected:
    /// DllGetClassObject(clsid, IID_IClassFactory) of @p dll: HRESULT and *ppv.
    std::pair<u32, GuestAddr> get_class_object(const std::string& dll, const MfGuid& clsid) {
        const GuestAddr c = put_guid(clsid), i = put_guid(kIID_IClassFactory), out = out_ptr();
        const u32 h = call32(dll, "DllGetClassObject", {c, i, out});
        return {h, static_cast<GuestAddr>(rd_ptr(out))};
    }
    static constexpr MfGuid kIidIUnknown = kIID_IUnknown;
};

TEST_P(MfM7InprocClasses, ServesOnlyItsOwnClasses) {
    load_modules(true);
    std::set<std::string> dlls;
    for (const auto& c : mf_inproc_classes()) dlls.insert(c.dll);
    for (const auto& c : mf_inproc_classes()) {
        for (const auto& dll : dlls) {
            auto [h, cf] = get_class_object(dll, c.clsid);
            if (dll == c.dll) {
                // Recorded "<dll> DllGetClassObject(<own class>) -> 00000000 out=set".
                EXPECT_EQ(h, 0u) << dll;
                EXPECT_NE(cf, 0u) << dll;
                if (cf) EXPECT_EQ(release(MfIface::ClassFactory, cf), 0u) << dll;
            } else {
                // Recorded "-> 80040111 out=null".
                EXPECT_EQ(h, kClassNotAvailable) << dll;
                EXPECT_EQ(cf, 0u) << dll;
            }
        }
    }
    for (const MfGuid& absent : {mfsrc::kClsidMFSourceResolver, mfsrc::kClsidMFSourceReader, mfsrc::kClsidMFSinkWriter}) {
        for (const auto& dll : dlls) {
            auto [h, cf] = get_class_object(dll, absent);
            EXPECT_EQ(h, kClassNotAvailable) << dll;
            EXPECT_EQ(cf, 0u) << dll;
        }
    }
}

TEST_P(MfM7InprocClasses, TransformFactoriesCreateTheHostClass) {
    load_modules(true);
    // Recorded "CreateInstance(IUnknown) -> 00000000 set" for every transform class.
    for (const auto& c : mf_inproc_classes()) {
        if (std::string(c.dll) == "evr.dll" || std::string(c.dll) == "mfreadwrite.dll") continue;
        auto [h, cf] = get_class_object(c.dll, c.clsid);
        ASSERT_EQ(h, 0u) << c.dll;
        const GuestAddr out = out_ptr();
        EXPECT_EQ(hr(MfIface::ClassFactory, cf, 3, {0, put_guid(kIidIUnknown), out}), 0u) << c.dll;
        const GuestAddr obj = static_cast<GuestAddr>(rd_ptr(out));
        EXPECT_NE(obj, 0u) << c.dll;
        EXPECT_EQ(release(MfIface::ClassFactory, cf), 0u);
        if (obj) (void)mgr.table().release(marshaler, obj);
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7InprocClasses, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
