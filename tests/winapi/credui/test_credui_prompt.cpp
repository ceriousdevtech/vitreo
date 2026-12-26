// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_credui_prompt.cpp
/// @brief CredUIPromptForCredentialsW replayed against Windows without a
///        desktop (tools/oracle_probe/wine_staples_security_probe.c credui_*
///        rows, run over ssh: what Windows answers where it cannot prompt,
///        which is what Vitreo answers because it never collects credentials).
///
/// The credui_store_* / credui_stored_* rows are not replayed: over ssh the
/// oracle's credential manager refused CredWrite (ERROR_NO_SUCH_LOGON_SESSION),
/// so they measure nothing about a stored credential.

#include "../guest_export_api.hpp"

#include <winapi/system/credui/credui.hpp>
#include <winapi/system/ntdll/error/error.hpp>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::test;

namespace {

void replay(bool is64) {
    GuestExportApi api(is64);
    api.use(create_credui_thunks());
    const auto lines = oracle_lines(std::string("wine_staples_security_probe") + (is64 ? "64" : "32") + ".expected");
    const u32 ps = api.ps();
    const GuestAddr user = api.alloc(515 * 2, 8), pass = api.alloc(258 * 2, 8), save = api.alloc(4, 4);
    std::u16string long_target(399, u'a');
    const GuestAddr target = api.put_wstring(u"vitreo-probe"), empty = api.put_wstring(u"");
    const GuestAddr longt = api.put_wstring(long_target);
    const GuestAddr message = api.put_wstring(u"probe message"), caption = api.put_wstring(u"probe caption");
    auto make_ui = [&](u32 cb) {
        const GuestAddr ui = api.alloc(5 * ps, 8);
        api.w32(ui, cb);
        api.wptr(ui + 2 * ps, message);
        api.wptr(ui + 3 * ps, caption);
        return ui;
    };
    const GuestAddr ui = make_ui(5 * ps), badui = make_ui(5 * ps - 1);
    constexpr u32 G = 0x40000, NP = 0x2, AS = 0x80;
    struct Case { const char* n; GuestAddr ui, target, ctx; u32 ul, pl; bool nu, np, ns; u32 flags; };
    const Case cases[] = {
        {"credui_null_target", 0, 0, 0, 514, 257, false, false, false, G | NP | AS},
        {"credui_null_target_ui", ui, 0, 0, 514, 257, false, false, false, G | NP | AS},
        {"credui_empty_target", 0, empty, 0, 514, 257, false, false, false, G | NP | AS},
        {"credui_long_target", 0, longt, 0, 514, 257, false, false, false, G | NP | AS},
        {"credui_context", 0, target, 0x10, 514, 257, false, false, false, G | NP | AS},
        {"credui_bad_cbsize", badui, target, 0, 514, 257, false, false, false, G | NP | AS},
        {"credui_always_without_generic", 0, target, 0, 514, 257, false, false, false, NP | AS},
        {"credui_smartcard_and_cert", 0, target, 0, 514, 257, false, false, false, NP | 0x100 | 0x10},
        {"credui_cert_and_exclude", 0, target, 0, 514, 257, false, false, false, NP | 0x10 | 0x8},
        {"credui_username_target_generic", 0, target, 0, 514, 257, false, false, false, NP | G | 0x80000},
        {"credui_persist_and_not", 0, target, 0, 514, 257, false, false, false, G | AS | NP | 0x1000},
        {"credui_undefined_flag", 0, target, 0, 514, 257, false, false, false, G | NP | AS | 0x80000000},
        {"credui_flag_0x200000", 0, target, 0, 514, 257, false, false, false, G | NP | AS | 0x200000},
        {"credui_zero_user_len", 0, target, 0, 0, 257, false, false, false, G | NP | AS},
        {"credui_zero_pass_len", 0, target, 0, 514, 0, false, false, false, G | NP | AS},
        {"credui_huge_user_len", 0, target, 0, 515, 257, false, false, false, G | NP | AS},
        {"credui_huge_pass_len", 0, target, 0, 514, 258, false, false, false, G | NP | AS},
        {"credui_null_user", 0, target, 0, 514, 257, true, false, false, G | NP | AS},
        {"credui_null_pass", 0, target, 0, 514, 257, false, true, false, G | NP | AS},
        {"credui_null_save_checkbox", 0, target, 0, 514, 257, false, false, true, G | NP | AS | 0x40},
        {"credui_password_only_and_require_cert", 0, target, 0, 514, 257, false, false, false, NP | 0x200 | 0x10},
        {"credui_valid_no_desktop", 0, target, 0, 514, 257, false, false, false, G | NP | AS},
        {"credui_valid_domain_no_desktop", ui, target, 0, 514, 257, false, false, false, NP | 0x8},
    };
    for (const auto& c : cases) {
        api.w16(user, u'u'); api.w16(user + 2, 0);
        api.w16(pass, u'p'); api.w16(pass + 2, 0);
        api.w32(save, 0x55);
        set_last_error(0xdead);
        const u64 r = api.call("CredUIPromptForCredentialsW",
                               {c.ui, c.target, c.ctx, 0, c.nu ? 0 : user, c.ul, c.np ? 0 : pass, c.pl,
                                c.ns ? 0 : save, c.flags});
        const u32 err = get_last_error();
        std::string u = c.nu ? "user-null"
                      : (api.u16_at(user) == u'u' && api.u16_at(user + 2) == 0) ? "user-kept"
                      : api.u16_at(user) == 0 ? "user-empty" : "user-changed";
        const u32 sv = api.u32_at(save);
        std::string s = c.ns ? "save-null" : sv == 0x55 ? "save-kept" : sv ? "save-true" : "save-false";
        const std::string line = std::string(c.n) + "\t" + hexs(r) + "\t" + hexs(err) + "\t" + u + "\t" + s;
        EXPECT_EQ(line, oracle_row(lines, c.n)) << (is64 ? "x64" : "x86");
    }
}

}  // namespace

TEST(CreduiPromptOracle, MatchesWindowsWithoutDesktopX64) { replay(true); }
TEST(CreduiPromptOracle, MatchesWindowsWithoutDesktopX86) { replay(false); }

TEST(CreduiPromptOracle, ExportsHaveSdkStdcallSizes) {
    const DllExports exports = create_credui_thunks();
    for (const char* name : {"CredUIPromptForCredentialsW", "CredUIPromptForCredentialsA"}) {
        bool found = false;
        for (const auto& e : exports.entries) {
            if (e.name == name) { found = true; EXPECT_EQ(e.stdcall_bytes, 40u) << name; }
        }
        EXPECT_TRUE(found) << name;
    }
}
