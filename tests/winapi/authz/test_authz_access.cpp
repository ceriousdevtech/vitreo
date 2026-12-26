// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_authz_access.cpp
/// @brief AuthzInitializeResourceManager / AuthzInitializeContextFrom{Token,Sid}
///        / AuthzAccessCheck replayed against Windows.
///
/// Replays the authz_* and ac*_ rows of tools/oracle_probe/
/// wine_staples_security_probe.c at both pointer widths and compares them
/// with tests/oracle_data/wine_staples_security_probe{32,64}.expected. The
/// "tok" context of the probe is the oracle's own ssh logon token (network
/// logon groups, an elevated administrator's privileges), so its rows are
/// not replayed; every other context is built from SIDs and is the same on
/// any machine.

#include <gtest/gtest.h>

#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/advapi32/security/sddl.hpp>
#include <winapi/advapi32/security/security.hpp>
#include <winapi/common/elevation.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/kernel32/memory/global_local.hpp>
#include <winapi/system/authz/authz.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/vm/memory.hpp>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

std::string hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
    return b;
}

/// Calls the authz exports through their thunks the way a guest does.
class AuthzApi {
public:
    explicit AuthzApi(bool is64) : m_is64(is64) {
        m_base = is64 ? 0x200100000ULL : 0x00100000ULL;
        EXPECT_TRUE(m_memory.map_region(m_base, kSize + kStack, MemoryProtection::ReadWrite).is_ok());
        if (is64) m_cpu.init_long_mode(); else m_cpu.init_protected_mode();
        m_next = m_base;
        m_mgr.set_security(&m_security);
        m_exports = create_authz_thunks(m_mgr);
    }
    u64 call(const char* name, std::initializer_list<u64> args) {
        const ExportEntry* entry = nullptr;
        for (const auto& e : m_exports.entries) if (e.name == name) entry = &e;
        EXPECT_NE(entry, nullptr) << name;
        if (entry == nullptr) return 0;
        const GuestAddr sp = m_base + kSize + kStack - 0x400;
        m_cpu.set_sp(sp);
        usize i = 0;
        for (const u64 v : args) {
            if (m_is64) {
                switch (i) {
                    case 0: m_cpu.gpr.rcx = v; break;
                    case 1: m_cpu.gpr.rdx = v; break;
                    case 2: m_cpu.gpr.r8 = v; break;
                    case 3: m_cpu.gpr.r9 = v; break;
                    default: EXPECT_TRUE(m_memory.write_u64(sp + 8 + 8 * i, v).is_ok());
                }
            } else {
                EXPECT_TRUE(m_memory.write_u32(sp + 4 + 4 * i, static_cast<u32>(v)).is_ok());
            }
            ++i;
        }
        Marshaler marshaler(m_memory);
        marshaler.attach_cpu(m_cpu);
        entry->handler(marshaler);
        return m_is64 ? m_cpu.gpr.rax : static_cast<u32>(m_cpu.gpr.rax);
    }
    /// The LUID Identifier argument: one slot on x64, two on x86.
    std::vector<u64> luid() const { return m_is64 ? std::vector<u64>{0} : std::vector<u64>{0, 0}; }
    u64 call_luid(const char* name, std::vector<u64> before, std::vector<u64> after) {
        std::vector<u64> all = std::move(before);
        for (u64 v : luid()) all.push_back(v);
        all.insert(all.end(), after.begin(), after.end());
        switch (all.size()) {
            case 7: return call(name, {all[0], all[1], all[2], all[3], all[4], all[5], all[6]});
            default: return call(name, {all[0], all[1], all[2], all[3], all[4], all[5], all[6], all[7]});
        }
    }
    GuestAddr alloc(usize n, usize align = 16) {
        m_next = (m_next + align - 1) / align * align;
        const GuestAddr at = m_next;
        m_next += n ? n : 1;
        for (usize i = 0; i < n; ++i) (void)m_memory.write_u8(at + i, 0);
        return at;
    }
    GuestAddr put(const std::vector<u8>& bytes) {
        const GuestAddr at = alloc(bytes.size(), 8);
        if (!bytes.empty()) EXPECT_TRUE(m_memory.write_bytes(at, bytes.data(), bytes.size()).is_ok());
        return at;
    }
    GuestAddr put_wstring(const std::u16string& s) {
        std::vector<u8> b;
        for (char16_t c : s) { b.push_back(static_cast<u8>(c)); b.push_back(static_cast<u8>(c >> 8)); }
        b.push_back(0); b.push_back(0);
        return put(b);
    }
    GuestAddr sid(const char* text) {
        std::vector<u8> s;
        EXPECT_EQ(sddl::string_to_sid(text, s), 0u) << text;
        return put(s);
    }
    GuestAddr sd(const char* text) {
        std::vector<u8> s;
        if (sddl::string_to_sd(text, s) != 0) return 0;
        return put(s);
    }
    u32 u32_at(GuestAddr a) { return m_memory.read_u32(a).value_or(0xFEEEFEEE); }
    u64 ptr_at(GuestAddr a) { return m_is64 ? m_memory.read_u64(a).value_or(0) : m_memory.read_u32(a).value_or(0); }
    void w32(GuestAddr a, u32 v) { EXPECT_TRUE(m_memory.write_u32(a, v).is_ok()); }
    void wptr(GuestAddr a, u64 v) {
        if (m_is64) EXPECT_TRUE(m_memory.write_u64(a, v).is_ok());
        else EXPECT_TRUE(m_memory.write_u32(a, static_cast<u32>(v)).is_ok());
    }
    u32 ps() const { return m_is64 ? 8u : 4u; }
    SecurityStubs& security() { return m_security; }

private:
    static constexpr u64 kSize = 0x100000, kStack = 0x10000;
    bool m_is64;
    GuestAddr m_base{0}, m_next{0};
    GuestMemory m_memory;
    cpu::CpuState m_cpu;
    HandleTable m_handles;
    // The oracle's account is an elevated administrator: so is this one, so
    // the local account's S4U groups include Administrators as there.
    GuestElevationState m_elevation{true};
    SecurityStubs m_security{m_handles, nullptr, &m_elevation};
    AuthzManager m_mgr;
    DllExports m_exports;
};

std::vector<std::string> expected(bool is64) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/wine_staples_security_probe" +
                     (is64 ? "64" : "32") + ".expected");
    EXPECT_TRUE(in.good());
    std::vector<std::string> lines;
    for (std::string l; std::getline(in, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        lines.push_back(l);
    }
    return lines;
}

/// The probe's rows that this replay reproduces, keyed by their first field.
std::map<std::string, std::string> windows_rows(bool is64) {
    std::map<std::string, std::string> rows;
    for (const auto& l : expected(is64)) {
        const auto tab = l.find('\t');
        const std::string key = l.substr(0, tab);
        if (key.rfind("authz_", 0) == 0 || key.rfind("ac", 0) == 0) rows[key] = l;
    }
    return rows;
}

void replay(bool is64) {
    AuthzApi api(is64);
    const auto want = windows_rows(is64);
    std::vector<std::pair<std::string, std::string>> got;
    auto row = [&](const std::string& name, u64 ret, std::string tail = {}) {
        got.emplace_back(name, name + "\t" + hex(ret) + "\t" + hex(get_last_error()) + tail);
    };
    const u32 ps = api.ps();
    const GuestAddr out = api.alloc(8, 8);
    const GuestAddr name = api.put_wstring(u"probe");

    static const u32 rm_flags[] = {0, 1, 2, 3, 4, 5, 7, 8, 0x80000000};
    for (const u32 f : rm_flags) {
        api.wptr(out, 0x77);
        set_last_error(0xdead);
        const u64 ok = api.call("AuthzInitializeResourceManager", {f, 0, 0, 0, name, out});
        const u64 h = api.ptr_at(out);
        row("authz_rm_flags" + hex(f), ok, std::string("\t") + (h == 0x77 ? "untouched" : h ? "set" : "null"));
        if (ok) {
            set_last_error(0xdead);
            row("authz_rm_free", api.call("AuthzFreeResourceManager", {h}));
        }
    }
    set_last_error(0xdead);
    row("authz_rm_null_out", api.call("AuthzInitializeResourceManager", {1, 0, 0, 0, 0, 0}));
    set_last_error(0xdead);
    row("authz_rm_null_name", api.call("AuthzInitializeResourceManager", {1, 0, 0, 0, 0, out}));
    const u64 rm = api.ptr_at(out);
    set_last_error(0xdead);
    row("authz_rm_free_null", api.call("AuthzFreeResourceManager", {0}));

    // Token contexts: only the argument checks (the token's content is the
    // oracle's ssh logon).
    Handle token = 0, noquery = 0;
    u32 err = 0;
    ASSERT_TRUE(api.security().open_process_token(0xFFFFFFFFu, 0x0008, token, err));
    ASSERT_TRUE(api.security().open_process_token(0xFFFFFFFFu, 0x0002, noquery, err));
    struct TokenCase { const char* n; u32 f; u64 t; bool null_rm, null_out; };
    const TokenCase tcs[] = {
        {"authz_ctx_token_flags1", 1, token, false, false},
        {"authz_ctx_token_flags8", 8, token, false, false},
        {"authz_ctx_token_noquery", 0, noquery, false, false},
        {"authz_ctx_token_bogus", 0, 0x1234, false, false},
        {"authz_ctx_token_null", 0, 0, false, false},
        {"authz_ctx_token_pseudo", 0, 0xFFFFFFFCu, false, false},
        {"authz_ctx_token_null_rm", 0, token, true, false},
        {"authz_ctx_token_null_out", 0, token, false, true},
    };
    for (const auto& c : tcs) {
        api.wptr(out, 0x77);
        set_last_error(0xdead);
        const u64 ok = api.call_luid("AuthzInitializeContextFromToken",
                                     {c.f, is64 && c.t == 0xFFFFFFFCu ? 0xFFFFFFFFFFFFFFFCull : c.t,
                                      c.null_rm ? 0 : rm, 0},
                                     {0, c.null_out ? 0 : out});
        const u64 h = api.ptr_at(out);
        row(c.n, ok, std::string("\t") + (h == 0x77 ? "untouched" : h ? "set" : "null"));
        if (ok && !c.null_out) (void)api.call("AuthzFreeContext", {h});
    }

    const GuestAddr world = api.sid("S-1-1-0"), admins = api.sid("S-1-5-32-544");
    const GuestAddr me = api.put(SecurityStubs::synthetic_sid());
    const GuestAddr nobody = api.sid("S-1-5-21-1-2-3-1001"), system = api.sid("S-1-5-18");
    const GuestAddr bad = api.put({2, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0});
    std::map<std::string, u64> keep;
    struct SidCase { const char* n; u32 f; GuestAddr s; bool null_rm, null_out; const char* keep; };
    const SidCase scs[] = {
        {"authz_ctx_sid_world", 0, world, false, false, "world"},
        {"authz_ctx_sid_world_skip", 2, world, false, false, "wskip"},
        {"authz_ctx_sid_me", 0, me, false, false, "me"},
        {"authz_ctx_sid_admins", 0, admins, false, false, "adm"},
        {"authz_ctx_sid_me_require_s4u", 4, me, false, false, nullptr},
        {"authz_ctx_sid_me_privileges", 8, me, false, false, "mpriv"},
        {"authz_ctx_sid_nobody", 0, nobody, false, false, nullptr},
        {"authz_ctx_sid_nobody_skip", 2, nobody, false, false, nullptr},
        {"authz_ctx_sid_system", 0, system, false, false, "sys"},
        {"authz_ctx_sid_world_s4u", 4, world, false, false, nullptr},
        {"authz_ctx_sid_flag10", 0x10, me, false, false, nullptr},
        {"authz_ctx_sid_flag1", 0x1, me, false, false, nullptr},
        {"authz_ctx_sid_bad", 0, bad, false, false, nullptr},
        {"authz_ctx_sid_bad_skip", 2, bad, false, false, nullptr},
        {"authz_ctx_sid_null", 0, 0, false, false, nullptr},
        {"authz_ctx_sid_null_rm", 2, world, true, false, nullptr},
        {"authz_ctx_sid_null_out", 2, world, false, true, nullptr},
    };
    for (const auto& c : scs) {
        api.wptr(out, 0x77);
        set_last_error(0xdead);
        const u64 ok = api.call_luid("AuthzInitializeContextFromSid",
                                     {c.f, c.s, c.null_rm ? 0 : rm, 0}, {0, c.null_out ? 0 : out});
        const u64 h = api.ptr_at(out);
        row(c.n, ok, std::string("\t") + (h == 0x77 ? "untouched" : h ? "set" : "null"));
        if (ok && !c.null_out) {
            if (c.keep) keep[c.keep] = h; else (void)api.call("AuthzFreeContext", {h});
        }
    }

    // AuthzAccessCheck over the probe's descriptors and requests.
    const GuestAddr request = api.alloc(40, 8);
    const GuestAddr reply = api.alloc(32, 8);
    const GuestAddr granted = api.alloc(16, 8), error = api.alloc(16, 8), sacl = api.alloc(8, 8);
    auto set_request = [&](u32 desired, GuestAddr self, GuestAddr list, u32 count) {
        api.w32(request, desired);
        api.wptr(request + ps, self);
        api.wptr(request + 2 * ps, list);
        api.w32(request + 3 * ps, count);
        api.wptr(request + 4 * ps, 0);
    };
    auto set_reply = [&](u32 length, GuestAddr sacl_ptr) {
        api.w32(reply, length);
        api.wptr(reply + ps, granted);
        api.wptr(reply + 2 * ps, sacl_ptr);
        api.wptr(reply + 3 * ps, error);
        for (u32 i = 0; i < 4; ++i) { api.w32(granted + 4 * i, 0xdeadbeef); api.w32(error + 4 * i, 0xdeadbeef); }
        api.w32(sacl, 0xdeadbeef);
    };
    static const char* sds[] = {
        "O:BAG:BAD:(A;;0x1;;;WD)(A;;0x2;;;BU)(A;;0x4;;;BA)(A;;0x8;;;AU)(A;;0x10;;;IU)(A;;0x20;;;NU)(A;;0x40;;;LS)(A;;0x80;;;SY)(A;;0x100;;;S-1-2-0)(A;;0x200;;;S-1-2-1)(A;;0x400;;;S-1-5-15)(A;;0x800;;;S-1-5-64-10)(A;;0x1000;;;S-1-5-113)",
        "O:BAG:BAD:(A;;FA;;;WD)",
        "O:BAG:BAD:(A;;FR;;;WD)(D;;FW;;;WD)",
        "O:BAG:BAD:(D;;0x1;;;WD)(A;;0x3;;;WD)",
        "O:BAG:BA",
        "O:BAG:BAD:",
        "G:BAD:(A;;FA;;;WD)",
        "O:BAD:(A;;FA;;;WD)",
        "O:WDG:BAD:",
        "O:WDG:BAD:(A;;0x1;;;OW)",
        "O:BAG:BAD:(A;;GA;;;WD)",
        "O:BAG:BAD:(A;;0x1;;;PS)",
        "O:BAG:BAD:(A;IO;0x1;;;WD)(A;;0x2;;;WD)",
        "O:BAG:BAD:(A;;0x1;;;WD)S:(ML;;NW;;;HI)",
        "O:BAG:BAD:(XA;;0x1;;;WD;(Member_of {SID(BA)}))(A;;0x2;;;WD)",
        "O:BAG:BAD:(A;;FA;;;WD)S:(ML;;NWNRNX;;;HI)",
        "O:BAG:BAD:(A;;FA;;;WD)S:(ML;;NW;;;LW)",
        "O:BAG:BAD:(A;;FA;;;WD)S:(ML;;NW;;;SI)",
    };
    static const u32 desired[] = {0x02000000, 0x1, 0x2, 0x3, 0x120089, 0x80000000, 0,
                                  0x01000000, 0x02000004, 0x40000, 0x80000};
    static const char* ctx_names[] = {"world", "wskip", "me", "adm", "mpriv", "sys"};
    for (int s = 0; s < 18; ++s) {
        const GuestAddr sd = api.sd(sds[s]);
        if (s == 14) continue;  // conditional ACE: see ConditionalAceFailsLoudly
        got.emplace_back("authz_sd" + std::to_string(s),
                         "authz_sd" + std::to_string(s) + "\t" + (sd ? "ok" : "no-sd"));
        for (const char* c : ctx_names) {
            for (int d = 0; d < 11; ++d) {
                if (s == 0 && d != 0) continue;
                if (s >= 15 && d != 0 && d != 1 && d != 2 && d != 9) continue;
                const std::string n = std::string("ac") + static_cast<char>('a' + s) + "_" + c + "_" +
                                      static_cast<char>('a' + d);
                set_request(desired[d], 0, 0, 0);
                set_reply(1, sacl);
                set_last_error(0xdead);
                const u64 ok = api.call("AuthzAccessCheck", {0, keep[c], request, 0, sd, 0, 0, reply, 0});
                row(n, ok, "\t" + hex(api.u32_at(granted)) + "\t" + hex(api.u32_at(error)) + "\t" +
                               hex(api.u32_at(sacl)));
            }
        }
    }

    const u64 wskip = keep["wskip"];
    const GuestAddr sd = api.sd("O:BAG:BAD:(A;;FA;;;WD)");
    auto ac = [&](const std::string& n, u32 flags, u64 ctx, GuestAddr req, GuestAddr psd, GuestAddr opt,
                  u32 nopt, GuestAddr rep, GuestAddr res) {
        api.w32(granted, 0xdeadbeef);
        api.w32(error, 0xdeadbeef);
        set_last_error(0xdead);
        const u64 ok = api.call("AuthzAccessCheck", {flags, ctx, req, 0, psd, opt, nopt, rep, res});
        row(n, ok, "\t" + hex(api.u32_at(granted)) + "\t" + hex(api.u32_at(error)));
    };
    set_request(0x02000000, 0, 0, 0);
    set_reply(1, 0);
    ac("ac_arg_flags1_nohandle", 1, wskip, request, sd, 0, 0, reply, 0);
    ac("ac_arg_flags2", 2, wskip, request, sd, 0, 0, reply, 0);
    ac("ac_arg_flags_hi", 0x10000, wskip, request, sd, 0, 0, reply, 0);
    ac("ac_arg_null_ctx", 0, 0, request, sd, 0, 0, reply, 0);
    ac("ac_arg_null_sd", 0, wskip, request, 0, 0, 0, reply, 0);
    api.w32(reply, 0);
    ac("ac_arg_list0", 0, wskip, request, sd, 0, 0, reply, 0);
    api.w32(reply, 2);
    ac("ac_arg_list2", 0, wskip, request, sd, 0, 0, reply, 0);
    api.w32(reply, 1);
    const GuestAddr extra = api.alloc(2 * ps, 8);
    api.wptr(extra, api.sd("O:BAG:BAD:(A;;0x2;;;WD)"));
    api.wptr(extra + ps, api.sd("O:BAG:BAD:(D;;0x1;;;WD)"));
    const GuestAddr base = api.sd("O:BAG:BAD:(A;;0x1;;;WD)");
    ac("ac_opt_one", 0, wskip, request, base, extra, 1, reply, 0);
    ac("ac_opt_two", 0, wskip, request, base, extra, 2, reply, 0);
    got.emplace_back("ac_opt_sds", "ac_opt_sds\tok");
    api.w32(request, 0x1);
    ac("ac_opt_two_read1", 0, wskip, request, base, extra, 2, reply, 0);
    api.w32(request, 0x02000000);
    const GuestAddr res = api.alloc(8, 8);
    ac("ac_results_handle", 0, wskip, request, sd, 0, 0, reply, res);
    const u64 results = api.ptr_at(res);
    got.emplace_back("ac_results_handle_value", std::string("ac_results_handle_value\t") + (results ? "set" : "null"));
    api.w32(granted, 0xdeadbeef);
    api.w32(error, 0xdeadbeef);
    set_last_error(0xdead);
    u64 ok = api.call("AuthzCachedAccessCheck", {0, results, request, 0, reply});
    row("ac_cached", ok, "\t" + hex(api.u32_at(granted)) + "\t" + hex(api.u32_at(error)));
    set_last_error(0xdead);
    row("ac_free_handle", api.call("AuthzFreeHandle", {results}));
    api.wptr(res, 0);
    ac("ac_results_nodeep", 1, wskip, request, sd, 0, 0, reply, res);
    (void)api.call("AuthzFreeHandle", {api.ptr_at(res)});

    // Object type lists.
    const GuestAddr ga = api.put({0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 1, 1, 1, 1, 1, 1, 1, 1});
    const GuestAddr gb = api.put({0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 2, 2, 2, 2, 2, 2, 2, 2});
    const GuestAddr gc = api.put({0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 3, 3, 3, 3, 3, 3, 3, 3});
    const u32 entry = is64 ? 16 : 8;
    auto list = [&](std::vector<std::pair<u16, GuestAddr>> items) {
        const GuestAddr at = api.alloc(items.size() * entry, 8);
        for (usize i = 0; i < items.size(); ++i) {
            api.w32(at + i * entry, items[i].first);
            api.wptr(at + i * entry + ps, items[i].second);
        }
        return at;
    };
    const GuestAddr two = list({{0, ga}, {1, gb}});
    const GuestAddr osd = api.sd("O:BAG:BAD:(OA;;0x10;22222222-2222-2222-0202-020202020202;;WD)(A;;0x1;;;WD)");
    got.emplace_back("ac_obj_sd", std::string("ac_obj_sd\t") + (osd ? "ok" : "no-sd"));
    set_request(0x02000000, 0, two, 2);
    set_reply(2, 0);
    ac("ac_obj_max", 0, wskip, request, osd, 0, 0, reply, 0);
    got.emplace_back("ac_obj_max_1", "ac_obj_max_1\t" + hex(api.u32_at(granted + 4)) + "\t" + hex(api.u32_at(error + 4)));
    api.w32(request, 0x10);
    api.w32(granted + 4, 0xdeadbeef);
    api.w32(error + 4, 0xdeadbeef);
    ac("ac_obj_10", 0, wskip, request, osd, 0, 0, reply, 0);
    got.emplace_back("ac_obj_10_1", "ac_obj_10_1\t" + hex(api.u32_at(granted + 4)) + "\t" + hex(api.u32_at(error + 4)));
    api.w32(reply, 1);
    ac("ac_obj_list_short", 0, wskip, request, osd, 0, 0, reply, 0);
    auto three_row = [&](const std::string& n, GuestAddr psd) {
        set_reply(3, 0);
        set_last_error(0xdead);
        const u64 r = api.call("AuthzAccessCheck", {0, wskip, request, 0, psd, 0, 0, reply, 0});
        std::string tail;
        for (u32 i = 0; i < 3; ++i) tail += "\t" + hex(api.u32_at(granted + 4 * i));
        for (u32 i = 0; i < 3; ++i) tail += "\t" + hex(api.u32_at(error + 4 * i));
        row(n, r, tail);
    };
    {
        set_reply(3, 0);
        set_last_error(0xdead);
        const u64 r = api.call("AuthzAccessCheck", {0, wskip, request, 0, osd, 0, 0, reply, 0});
        row("ac_obj_list_long", r, "\t" + hex(api.u32_at(granted)) + "\t" + hex(api.u32_at(granted + 4)) + "\t" +
                                       hex(api.u32_at(granted + 8)) + "\t" + hex(api.u32_at(error + 8)));
    }
    const GuestAddr three = list({{0, ga}, {1, gb}, {1, gc}});
    set_request(0x02000000, 0, three, 3);
    three_row("ac_obj_siblings", osd);
    three_row("ac_obj_deny_root",
              api.sd("O:BAG:BAD:(OD;;0x1;11111111-1111-1111-0101-010101010101;;WD)(A;;0x3;;;WD)"));
    api.w32(request, 0x2);
    three_row("ac_obj_siblings_2", osd);
    set_request(0x10, 0, list({{1, ga}, {0, gb}}), 2);
    set_reply(2, 0);
    ac("ac_obj_badlevel", 0, wskip, request, osd, 0, 0, reply, 0);

    const GuestAddr psd = api.sd("O:BAG:BAD:(A;;0x1;;;PS)");
    set_request(0x02000000, world, 0, 0);
    set_reply(1, 0);
    ac("ac_self_world", 0, wskip, request, psd, 0, 0, reply, 0);
    api.wptr(request + ps, admins);
    ac("ac_self_admins", 0, wskip, request, psd, 0, 0, reply, 0);

    set_last_error(0xdead);
    row("authz_free_ctx_null", api.call("AuthzFreeContext", {0}));
    set_last_error(0xdead);
    ok = api.call("AuthzFreeResourceManager", {rm});
    row("authz_rm_free_last", ok);

    // Compare: every replayed row must equal Windows' row of the same name.
    // "me" and "mpriv" are the S4U groups of the capsule's local account,
    // which is an administrator as the oracle's account is.
    for (const auto& [key, line] : got) {
        auto it = want.find(key);
        ASSERT_NE(it, want.end()) << "no Windows row " << key;
        EXPECT_EQ(line, it->second) << (is64 ? "x64 " : "x86 ") << key;
    }
}

}  // namespace

TEST(AuthzAccessOracle, MatchesWindowsX64) { replay(true); }
TEST(AuthzAccessOracle, MatchesWindowsX86) { replay(false); }

// A conditional (callback) ACE is not evaluated: the whole check fails with
// ERROR_CALL_NOT_IMPLEMENTED rather than granting or denying on a guess
// (Windows grants 0x1 only to members of BA here: probe aco_* rows).
TEST(AuthzAccessOracle, ConditionalAceFailsLoudly) {
    AuthzManager::Principal world;
    std::vector<u8> sid;
    ASSERT_EQ(sddl::string_to_sid("S-1-1-0", sid), 0u);
    world.user = sid;
    // ACL { ACCESS_ALLOWED_CALLBACK_ACE (type 9) 0x1 for Everyone with
    // "artx" conditional data }, built by hand: the SDDL parser does not
    // read conditional ACEs.
    const std::vector<u8> ace = {0x09, 0x00, 0x18, 0x00, 0x01, 0x00, 0x00, 0x00,
                                 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
                                 'a', 'r', 't', 'x'};
    AuthzManager::Descriptor d;
    std::vector<u8> owner;
    ASSERT_EQ(sddl::string_to_sid("BA", owner), 0u);
    d.owner = owner;
    d.dacl_present = true;
    d.dacl = {0x02, 0x00, static_cast<u8>(8 + ace.size()), 0x00, 0x01, 0x00, 0x00, 0x00};
    d.dacl.insert(d.dacl.end(), ace.begin(), ace.end());
    std::vector<u32> granted, errors;
    EXPECT_EQ(AuthzManager::evaluate(world, 0x02000000, {}, {}, {d}, granted, errors),
              error_codes::ERROR_CALL_NOT_IMPLEMENTED);
}
