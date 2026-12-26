/// @file test_wine_staples_payload.cpp
/// @brief The payload-app exports (app-model package queries,
///        AppPolicyGetWindowingModel, NeedCurrentDirectoryForExePathW,
///        CreateWaitableTimerExA, IsPwr*Allowed, WNetGetConnectionW,
///        WSCGetProviderInfo, ImmGetCompositionStringA,
///        ImageDirectoryEntryToData) against Windows 11: the probe's own
///        lines are rebuilt and must appear in its transcript
///        (tests/oracle_data/wine_staples_payload_probe{32,64}.expected).

#include "../wine_staples_test_support.hpp"

#include <capsule/vfs/vfs.hpp>
#include <winapi/kernel32/environment/environment.hpp>
#include <winapi/kernel32/kernel32_ext.hpp>
#include <winapi/kernel32/synchronization/sync_exports.hpp>
#include <winapi/kernel32/system/sysinfo.hpp>
#include <winapi/networking/mpr/mpr.hpp>
#include <winapi/networking/ws2_32/ws2_32.hpp>
#include <winapi/system/dbghelp/dbghelp.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/sync/sync.hpp>
#include <winapi/system/powrprof/powrprof.hpp>
#include <winapi/ui/imm32/imm32.hpp>

#include <algorithm>
#include <fstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::wine_staples_test;

namespace {

std::string hex(u64 v, int digits) {
    static const char* d = "0123456789abcdef";
    std::string s(static_cast<usize>(digits), '0');
    for (int i = digits - 1; i >= 0; --i, v >>= 4) s[static_cast<usize>(i)] = d[v & 15];
    return s;
}

class PayloadTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        g.setup(GetParam());
        std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/wine_staples_payload_probe" +
                         (GetParam() ? "64" : "32") + ".expected");
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            expected.push_back(line);
        }
        ASSERT_GT(expected.size(), 50u);
    }
    void expect_line(const std::string& line) {
        EXPECT_NE(std::find(expected.begin(), expected.end(), line), expected.end())
            << "not in Windows' transcript: " << line;
    }
    void expect_t(const std::string& name, u64 ret) {
        expect_line(name + " ret=" + hex(ret, 8) + " err=" + hex(get_last_error(), 8));
    }
    std::string wide_text(GuestAddr p) {
        std::string s;
        for (;; p += 2) {
            const u16 c = g.memory.read_u16(p).value();
            if (c == 0) return s;
            s.push_back(c < 0x80 ? static_cast<char>(c) : '?');
        }
    }
    GuestCall g;
    std::vector<std::string> expected;
};

TEST_P(PayloadTest, AppModelOfAnUnpackagedProcess) {
    capsule::Vfs vfs;
    Kernel32ExtManager k32(g.memory, vfs);
    HandleTable handles;
    k32.set_handle_table(&handles);
    DllExports exports = create_kernel32_ext_thunks(k32);
    auto e = [&](const char* n) -> ExportEntry& { return *find_export(exports, n); };
    const GuestAddr len = g.alloc(4), buf = g.alloc(1024), count = g.alloc(4), ref = g.alloc(8);
    auto lb = [&](const std::string& name, u64 r, bool with_text) {
        std::string l = name + " ret=" + hex(r, 8) + " err=" + hex(get_last_error(), 8) + " len=" + hex(g.u32_at(len), 8);
        if (r == 0 && with_text) l += " s=" + wide_text(buf);
        expect_line(l);
    };
    (void)g.memory.write_u32(len, 512);
    lb("fam", g.call(e("GetCurrentPackageFamilyName"), {len, buf}), false);
    (void)g.memory.write_u32(len, 0);
    lb("fam_len0_null", g.call(e("GetCurrentPackageFamilyName"), {len, 0}), false);
    (void)g.memory.write_u32(len, 512);
    lb("aumid", g.call(e("GetCurrentApplicationUserModelId"), {len, buf}), false);
    (void)g.memory.write_u32(count, 0xCCCC);
    (void)g.memory.write_u32(len, 512);
    const u64 r = g.call(e("GetCurrentPackageInfo"), {0x10, len, buf, count});
    expect_line("curinfo ret=" + hex(r, 8) + " err=" + hex(get_last_error(), 8) + " len=" + hex(g.u32_at(len), 8) +
                " count=" + hex(g.u32_at(count), 8));
    g.put_ptr(ref, 0xCCCC);
    const u64 ro = g.call(e("OpenPackageInfoByFullName"), {g.wstr(u"Vitreo.NoSuchPackage_1.0.0.0_x64__8wekyb3d8bbwe"), 0, ref});
    expect_line("open_missing ret=" + hex(ro, 8) + " err=" + hex(get_last_error(), 8) +
                " ref_untouched=" + hex(g.ptr_at(ref) == 0xCCCC, 1));
    expect_t("open_bad_name", g.call(e("OpenPackageInfoByFullName"), {g.wstr(u"not a package name"), 0, ref}));
    expect_t("open_null", g.call(e("OpenPackageInfoByFullName"), {0, 0, ref}));
    expect_t("close_null", g.call(e("ClosePackageInfo"), {0}));
    expect_t("info_null", g.call(e("GetPackageInfo"), {0, 0x10, len, 0, count}));
    expect_t("find_flags0", g.call(e("FindPackagesByPackageFamily"),
                                   {g.wstr(u"Vitreo.NoSuchPackage_8wekyb3d8bbwe"), 0, count, 0, len, 0, 0}));
    const std::u16string names[] = {u"Microsoft.WindowsCalculator_10.0.0.0_x64__8wekyb3d8bbwe",
                                    u"Contoso.App_1.2.3.4_neutral_en-us_8wekyb3d8bbwe",
                                    u"A_0.0.0.0_x86__1234567890abc", u"no_underscores", u""};
    for (const auto& n : names) {
        const std::string narrow(n.begin(), n.end());
        const GuestAddr name = g.wstr(n);
        (void)g.memory.write_u32(len, 512);
        lb("f2f " + narrow, g.call(e("PackageFamilyNameFromFullName"), {name, len, buf}), true);
        (void)g.memory.write_u32(len, 0);
        lb("f2f_size " + narrow, g.call(e("PackageFamilyNameFromFullName"), {name, len, 0}), false);
        const GuestAddr idb = g.alloc(1024);
        std::vector<u8> fill(1024, 0xCC);
        (void)g.memory.write_bytes(idb, fill.data(), fill.size());
        (void)g.memory.write_u32(len, 1024);
        const u64 ri = g.call(e("PackageIdFromFullName"), {name, 0, len, idb});
        std::string l = "id " + narrow + " ret=" + hex(ri, 8) + " err=" + hex(get_last_error(), 8) + " len=" + hex(g.u32_at(len), 8);
        if (ri == 0) {
            const u32 ps = g.is64 ? 8 : 4;
            l += " arch=" + hex(g.u32_at(idb + 4), 8) + " ver=" + hex(g.memory.read_u64(idb + 8).value(), 16);
            for (u32 f = 0; f < 4; ++f) {
                const u64 p = g.ptr_at(idb + 16 + f * ps);
                l += " f" + hex(f, 1) + "=" + (p ? hex(p - idb, 4) + ":" + wide_text(p) : std::string("null"));
            }
        }
        expect_line(l);
        (void)g.memory.write_u32(len, 0);
        const u64 rs = g.call(e("PackageIdFromFullName"), {name, 0, len, 0});
        expect_line("id_size " + narrow + " ret=" + hex(rs, 8) + " err=" + hex(get_last_error(), 8) + " len=" + hex(g.u32_at(len), 8));
    }
    expect_t("f2f_null", g.call(e("PackageFamilyNameFromFullName"), {0, len, buf}));
    const GuestAddr model = g.alloc(4);
    auto policy = [&](const char* name, u64 token) {
        (void)g.memory.write_u32(model, 0xCCCC);
        const u64 rp = g.call(e("AppPolicyGetWindowingModel"), {token, model});
        expect_line(std::string(name) + " ret=" + hex(rp, 8) + " err=" + hex(get_last_error(), 8) + " model=" +
                    hex(g.u32_at(model), 8));
    };
    policy("policy_process_token", g.is64 ? static_cast<u64>(-4) : 0xFFFFFFFCull);
    policy("policy_null_token", 0);
    policy("policy_bogus_token", 0x1234);
}

TEST_P(PayloadTest, NeedCurrentDirectoryAndWaitableTimerExA) {
    capsule::Vfs vfs;
    Kernel32ExtManager k32(g.memory, vfs);
    EnvironmentManager env("p.exe", g.memory);
    k32.set_environment_manager(&env);
    DllExports exports = create_kernel32_ext_thunks(k32);
    ExportEntry& need = *find_export(exports, "NeedCurrentDirectoryForExePathW");
    env.delete_variable("NoDefaultCurrentDirectoryInExePath");
    expect_t("need_plain_unset", g.call(need, {g.wstr(u"cmd.exe")}));
    expect_t("need_path_unset", g.call(need, {g.wstr(u"c:\\x\\cmd.exe")}));
    expect_t("need_empty_unset", g.call(need, {g.wstr(u"")}));
    env.set_variable("NoDefaultCurrentDirectoryInExePath", "1");
    expect_t("need_plain_set", g.call(need, {g.wstr(u"cmd.exe")}));
    expect_t("need_path_set", g.call(need, {g.wstr(u"c:\\x\\cmd.exe")}));
    expect_t("need_relative_set", g.call(need, {g.wstr(u"x\\cmd.exe")}));
    expect_t("need_fwd_slash_set", g.call(need, {g.wstr(u"x/cmd.exe")}));
    expect_t("need_empty_set", g.call(need, {g.wstr(u"")}));

    HandleTable handles;
    SyncManager sync(handles);
    DllExports sync_exports = create_sync_thunks(sync);
    ExportEntry& cwt = *find_export(sync_exports, "CreateWaitableTimerExA");
    EXPECT_EQ(cwt.stdcall_bytes, 16);
    auto ok_line = [&](const char* name, u64 h) {
        expect_line(std::string(name) + " ok=" + hex(h != 0, 1) + " err=" + hex(get_last_error(), 8));
    };
    ok_line("cwt_flag4", g.call(cwt, {0, 0, 4, 0x1F0003}));
    ok_line("cwt_backslash", g.call(cwt, {0, g.str("bad\\name"), 0, 0x1F0003}));
    EXPECT_NE(g.call(cwt, {0, 0, 2, 0x1F0003}), 0u);  // cwt_high_res
}

TEST_P(PayloadTest, PowerQueriesAndNetworkAndImm) {
    SysInfoManager sysinfo;
    DllExports power = create_powrprof_thunks(sysinfo);
    for (const char* n : {"IsPwrHibernateAllowed", "IsPwrSuspendAllowed"}) {
        ExportEntry* e = find_export(power, n);
        ASSERT_NE(e, nullptr);
        EXPECT_EQ(e->stdcall_bytes, 0);
        EXPECT_EQ(g.call(*e, {}) & 0xFF, 0u);   // a guest can neither sleep nor hibernate the host
        EXPECT_EQ(get_last_error(), 0u);        // Windows clears it (hibernate_allowed err=0)
    }
    DllExports mpr = create_mpr_thunks();
    ExportEntry& gc = *find_export(mpr, "WNetGetConnectionW");
    EXPECT_EQ(gc.stdcall_bytes, 12);
    const GuestAddr buf = g.alloc(520), len = g.alloc(4);
    const std::pair<const char*, std::u16string> names[] = {
        {"c", u"C:"}, {"z", u"Z:"}, {"c_lower", u"c:"}, {"c_no_colon", u"C"}, {"c_root", u"C:\\"},
        {"lpt1", u"LPT1"}, {"lpt1_colon", u"LPT1:"}, {"unc", u"\\\\server\\share"}, {"empty", u""},
        {"nonsense", u"nonsense"}};
    for (const auto& [tag, n] : names) {
        (void)g.memory.write_u32(len, 260);
        (void)g.memory.write_u16(buf, 0xCCCC);
        const u64 r = g.call(gc, {g.wstr(n), buf, len});
        expect_line(std::string("getconn_") + tag + " ret=" + hex(r, 8) + " err=" + hex(get_last_error(), 8) +
                    " len=" + hex(g.u32_at(len), 8) + " buf0=" + hex(g.memory.read_u16(buf).value(), 4));
    }
    expect_t("getconn_null_local", g.call(gc, {0, buf, len}));

    Ws2Manager ws2;
    DllExports ws = create_ws2_thunks(ws2);
    ExportEntry& info = *find_export(ws, "WSCGetProviderInfo");
    EXPECT_EQ(info.stdcall_bytes, 24);
    const GuestAddr guid = g.alloc(16), out = g.alloc(256), size = g.alloc(8), err = g.alloc(4);
    std::vector<u8> bogus(16, 0x5A);
    (void)g.memory.write_bytes(guid, bogus.data(), 16);
    g.put_ptr(size, 256);
    u64 r = g.call(info, {guid, 0, out, size, 0, err});
    expect_line("info_bogus_guid ret=" + hex(r & 0xFFFFFFFFu, 8) + " errno=" + hex(g.u32_at(err), 8));
    r = g.call(info, {0, 0, out, size, 0, err});
    expect_line("info_null_guid ret=" + hex(r & 0xFFFFFFFFu, 8) + " errno=" + hex(g.u32_at(err), 8));
    r = g.call(info, {guid, 0, out, 0, 0, err});
    expect_line("info_null_size ret=" + hex(r & 0xFFFFFFFFu, 8) + " errno=" + hex(g.u32_at(err), 8));

    Imm32Manager imm;
    DllExports ie = create_imm32_thunks(imm);
    ExportEntry& a = *find_export(ie, "ImmGetCompositionStringA");
    ExportEntry& w = *find_export(ie, "ImmGetCompositionStringW");
    for (u32 idx : {0x1u, 0x8u, 0x800u}) {
        const u64 ra = g.call(a, {0, idx, buf, 64});
        const u32 ea = get_last_error();
        const u64 rw = g.call(w, {0, idx, buf, 64});
        const u32 ew = get_last_error();
        expect_line("comp_null idx=" + hex(idx, 4) + " a_ret=" + hex(ra, 8) + " a_err=" + hex(ea, 8) + " w_ret=" +
                    hex(rw, 8) + " w_err=" + hex(ew, 8) + " buf0=cc");
    }
}

TEST_P(PayloadTest, ImageDirectoryEntryToDataMatchesWindows) {
    DllExports exports = create_dbghelp_thunks();
    ExportEntry& d = *find_export(exports, "ImageDirectoryEntryToData");
    EXPECT_EQ(d.stdcall_bytes, 16);
    // A small image: one section, an import directory at RVA 0x1010 (size
    // 0x28) inside it, a TLS directory left empty.
    const bool pe64 = g.is64;
    const GuestAddr img = g.alloc(0x3000);
    (void)g.memory.write_u16(img, 0x5A4D);
    (void)g.memory.write_u32(img + 0x3C, 0x40);
    (void)g.memory.write_u32(img + 0x40, 0x4550);
    const GuestAddr opt = img + 0x40 + 24;
    const u16 opt_size = pe64 ? 0xF0 : 0xE0;
    (void)g.memory.write_u16(img + 0x40 + 6, 1);
    (void)g.memory.write_u16(img + 0x40 + 20, opt_size);
    (void)g.memory.write_u16(opt, pe64 ? 0x20B : 0x10B);
    (void)g.memory.write_u32(opt + 60, 0x200);
    (void)g.memory.write_u32(opt + (pe64 ? 108 : 92), 16);
    const GuestAddr dd = opt + (pe64 ? 112 : 96);
    (void)g.memory.write_u32(dd + 8, 0x1010);
    (void)g.memory.write_u32(dd + 12, 0x28);
    const GuestAddr sec = opt + opt_size;
    (void)g.memory.write_u32(sec + 8, 0x100);    // VirtualSize
    (void)g.memory.write_u32(sec + 12, 0x1000);  // VirtualAddress
    (void)g.memory.write_u32(sec + 16, 0x200);   // SizeOfRawData
    (void)g.memory.write_u32(sec + 20, 0x400);   // PointerToRawData
    const GuestAddr size = g.alloc(4);
    EXPECT_EQ(g.call(d, {img, 1, 1, size}), img + 0x1010);  // dir_mapped entry=01: is_rva
    EXPECT_EQ(g.u32_at(size), 0x28u);
    EXPECT_EQ(g.call(d, {img, 0, 1, size}), img + 0x410);   // dir_file entry=01: is_file_offset
    EXPECT_EQ(get_last_error(), 0xDEADu);
    EXPECT_EQ(g.call(d, {img, 1, 9, size}), 0u);            // empty directory: NULL, size 0
    EXPECT_EQ(g.u32_at(size), 0u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    auto line = [&](const char* name, u64 base, u32 entry) {
        (void)g.memory.write_u32(size, 0xCCCC);
        const u64 r = g.call(d, {base, 1, entry, size});
        expect_line(std::string(name) + " null=" + hex(r == 0, 1) + " size=" + hex(g.u32_at(size), 8) +
                    " err=" + hex(get_last_error(), 8));
    };
    line("dir_null_base", 0, 1);
    line("dir_not_pe", g.alloc(0x200), 1);
    line("dir_entry100", img, 100);
}

auto bitness_name = [](const auto& info) { return info.param ? "x64" : "x86"; };
INSTANTIATE_TEST_SUITE_P(Bitness, PayloadTest, ::testing::Values(false, true), bitness_name);

}  // namespace
