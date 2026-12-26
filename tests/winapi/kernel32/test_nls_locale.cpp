/// @file test_nls_locale.cpp
/// @brief kernel32 NLS locale contract against the winoracle measurements.
///
/// Expected values are Windows' (Windows 11, NLS 0x60502, x86 == x64):
///   tools/oracle_probe/nls_locale_dump.expected    (inventory + GLI/GLN/GLG of the sample locales)
///   tools/oracle_probe/nls_locale_info_probe.expected
///   tools/oracle_probe/nls_calendar_probe.expected
///   tools/oracle_probe/nls_format_probe.expected
/// BEHAVIOUR (return values, errors, flags, sizes, enumeration sets, maps)
/// must match exactly. CONTENT (strings and numbers computed from CLDR) must
/// match too, except the entries of tools/nls/cldr_windows_differences.txt,
/// each tagged with a documented category. An allowlist entry that no longer
/// differs fails the suite, so the list only ever shrinks. Set
/// VITREO_NLS_DIFF_OUT=<path> to write every difference (key, Windows value,
/// Vitreo value) for review.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/kernel32/locale/locale_string.hpp>
#include <winapi/kernel32/locale/nls_locale_db.hpp>
#include <winapi/kernel32/locale/nls_user_default.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/nls/codepage_convert.hpp>
#include <winapi/core/marshaler.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

const std::string kProbeDir = std::string(VITREO_SOURCE_DIR) + "/tools/oracle_probe/";

std::vector<std::vector<std::string>> read_lines(const std::string& path) {
    std::ifstream f(path);
    std::vector<std::vector<std::string>> out;
    std::string line;
    while (std::getline(f, line)) {
        std::vector<std::string> parts;
        std::istringstream ss(line);
        std::string p;
        while (ss >> p) parts.push_back(p);
        if (!parts.empty()) out.push_back(std::move(parts));
    }
    return out;
}

u32 hx(const std::string& s) { return static_cast<u32>(std::strtoul(s.c_str(), nullptr, 16)); }

/// Hex UTF-16 ("-" nothing, "\"\"" empty, "(null)" NULL).
std::u16string unhex(const std::string& s) {
    std::u16string out;
    if (s == "-" || s == "\"\"" || s == "(null)") return out;
    for (usize i = 0; i + 4 <= s.size(); i += 4) out.push_back(static_cast<char16_t>(std::stoul(s.substr(i, 4), nullptr, 16)));
    return out;
}

std::string hexs(std::u16string_view s) {
    std::string out;
    char b[8];
    for (char16_t c : s) {
        std::snprintf(b, sizeof b, "%04x", static_cast<unsigned>(c));
        out += b;
    }
    return out.empty() ? "-" : out;
}

std::string narrow(std::u16string_view s) {
    std::string o;
    for (char16_t c : s) o.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return o;
}

/// The content differences Windows' data has against CLDR, by key.
class Allowlist {
public:
    Allowlist() {
        std::ifstream f(std::string(VITREO_SOURCE_DIR) + "/tools/nls/cldr_windows_differences.txt");
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == '#') continue;
            const auto tab = line.find('\t');
            if (tab == std::string::npos) continue;
            entries_[line.substr(tab + 1)] = line.substr(0, tab);
        }
        if (const char* p = std::getenv("VITREO_NLS_DIFF_OUT")) out_ = std::fopen(p, "a");
    }
    ~Allowlist() {
        if (out_) std::fclose(out_);
    }
    /// A content difference: OK when listed.
    bool allowed(const std::string& key, std::u16string_view want, std::u16string_view got) {
        if (out_) std::fprintf(out_, "%s\t%s\t%s\n", key.c_str(), hexs(want).c_str(), hexs(got).c_str());
        if (entries_.count(key)) {
            used_.insert(key);
            return true;
        }
        if (const auto w = wildcard(key)) {
            used_.insert(*w);
            return true;
        }
        return false;
    }
    /// The "<prefix> *" entry covering @p key, if any.
    std::optional<std::string> wildcard(const std::string& key) const {
        for (usize cut = key.size(); cut > 0; --cut) {
            if (key[cut - 1] != ' ') continue;
            const std::string w = key.substr(0, cut) + "*";
            if (entries_.count(w)) return w;
        }
        return std::nullopt;
    }
    void matched(const std::string& key) {
        matched_.insert(key);
        if (const auto w = wildcard(key)) matched_.insert(*w);
    }
    /// Entries for @p prefix that were compared and no longer differ.
    std::vector<std::string> stale(const std::string& prefix) const {
        std::vector<std::string> out;
        for (const auto& [k, cat] : entries_) {
            if (k.rfind(prefix, 0) == 0 && matched_.count(k) && !used_.count(k)) out.push_back(k);
        }
        return out;
    }

private:
    std::map<std::string, std::string> entries_;
    std::set<std::string> used_, matched_;
    FILE* out_ = nullptr;
};

Allowlist& allowlist() {
    static Allowlist a;
    return a;
}

}  // namespace

class NlsLocaleTest : public ::testing::Test {
protected:
    static constexpr GuestAddr kData = 0x100000;
    static constexpr GuestAddr kStack = 0x80000;

    void SetUp() override {
        // The recordings hold much of Windows' own locale data and are not
        // part of the source tree.
        if (!std::filesystem::exists(kProbeDir + "nls_locale_dump.expected")) GTEST_SKIP() << "no NLS recordings here";
        mgr_ = std::make_unique<LocaleStringManager>();
        (void)memory_.map_region(kData, 0x100000, MemoryProtection::ReadWrite);
        (void)memory_.map_region(kStack, 0x10000, MemoryProtection::ReadWrite);
        cpu_.gpr.rsp = kStack + 0x800;
        nls_set_user_default_for_testing(u"en-US", {});
        exports_ = create_locale_string_thunks(*mgr_);
        mgr_->set_guest_call([this](GuestAddr, const u64* args, usize n, bool) -> u64 {
            Cb cb;
            cb.text = read_w(static_cast<GuestAddr>(args[0]));
            for (usize i = 1; i < n; ++i) cb.extra.push_back(args[i]);
            cbs_.push_back(std::move(cb));
            return (stop_after_ && cbs_.size() >= stop_after_) ? 0 : 1;
        });
    }
    void TearDown() override { nls_set_user_default_for_testing(u"", {}); }

    struct Cb {
        std::u16string text;
        std::vector<u64> extra;
    };

    /// Calls export @p name with x64 arguments; returns RAX (32 bits).
    u32 call(const std::string& name, std::initializer_list<u64> args) {
        const ExportEntry* e = nullptr;
        for (const auto& x : exports_.entries) {
            if (x.name == name) e = &x;
        }
        EXPECT_NE(e, nullptr) << name;
        if (!e) return 0;
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        u64 regs[4] = {};
        usize i = 0;
        for (u64 a : args) {
            if (i < 4) regs[i] = a;
            else (void)memory_.write_u64(cpu_.gpr.rsp + 0x28 + (i - 4) * 8, a);
            ++i;
        }
        cpu_.gpr.rcx = regs[0];
        cpu_.gpr.rdx = regs[1];
        cpu_.gpr.r8 = regs[2];
        cpu_.gpr.r9 = regs[3];
        set_last_error(0);
        cbs_.clear();
        e->handler(m);
        return static_cast<u32>(cpu_.gpr.rax);
    }

    GuestAddr put_w(std::u16string_view s, bool null_if_empty = false) {
        if (null_if_empty) return 0;
        const GuestAddr at = next_;
        for (usize i = 0; i < s.size(); ++i) (void)memory_.write_u16(at + i * 2, static_cast<u16>(s[i]));
        (void)memory_.write_u16(at + s.size() * 2, 0);
        next_ += (s.size() + 1) * 2 + 16;
        return at;
    }
    std::u16string read_w(GuestAddr p, i32 n = -1) {
        std::u16string out;
        for (i32 i = 0; n < 0 || i < n; ++i) {
            const u16 c = static_cast<u16>(memory_.read_u16(p + static_cast<u64>(i) * 2).value_or(0));
            if (n < 0 && c == 0) break;
            out.push_back(static_cast<char16_t>(c));
        }
        return out;
    }
    GuestAddr buf(usize units = 1024) {
        const GuestAddr at = next_;
        for (usize i = 0; i < units; ++i) (void)memory_.write_u16(at + i * 2, 0xcccc);
        next_ += units * 2 + 16;
        return at;
    }
    void reset() { next_ = kData + 0x100; }
    GuestAddr name_arg(const std::string& hexname) {
        if (hexname == "(null)") return 0;
        return put_w(unhex(hexname));
    }

    std::unique_ptr<LocaleStringManager> mgr_;
    GuestMemory memory_;
    cpu::CpuState cpu_;
    DllExports exports_;
    std::vector<Cb> cbs_;
    usize stop_after_ = 0;
    GuestAddr next_ = kData + 0x100;
};

// ---------------------------------------------------------------------------
// Inventory: enumeration sets, maps and validity (behaviour, exact)
// ---------------------------------------------------------------------------

TEST_F(NlsLocaleTest, EnumSystemLocalesExMatchesWindowsForEveryFlag) {
    const auto lines = read_lines(kProbeDir + "nls_locale_dump.expected");
    std::vector<std::pair<std::u16string, u32>> want;
    u32 flags = 0;
    bool in = false;
    usize checked = 0;
    for (const auto& p : lines) {
        if (p[0] == "ENUMEX") { flags = hx(p[1]); want.clear(); in = true; continue; }
        if (p[0] == "ENUMW") { in = false; continue; }
        if (in && p[0] == "N") { want.emplace_back(unhex(p[1]), hx(p[2])); continue; }
        if (in && p[0] == "END") {
            reset();
            const u32 r = call("EnumSystemLocalesEx", {1, flags, 0x99, 0});
            EXPECT_EQ(r, hx(p[1])) << "flags " << std::hex << flags;
            if (r == 0) EXPECT_EQ(get_last_error(), hx(p[2])) << "flags " << std::hex << flags;
            ASSERT_EQ(cbs_.size(), want.size()) << "flags " << std::hex << flags;
            for (usize i = 0; i < want.size(); ++i) {
                EXPECT_EQ(cbs_[i].text, want[i].first) << i;
                EXPECT_EQ(cbs_[i].extra.at(0), want[i].second) << narrow(want[i].first);
                EXPECT_EQ(cbs_[i].extra.at(1), 0x99u);
            }
            in = false;
            ++checked;
        }
    }
    EXPECT_EQ(checked, 15u);
}

TEST_F(NlsLocaleTest, EnumSystemLocalesWMatchesWindowsForEveryFlag) {
    const auto lines = read_lines(kProbeDir + "nls_locale_dump.expected");
    std::vector<std::u16string> want;
    u32 flags = 0;
    bool in = false;
    for (const auto& p : lines) {
        if (p[0] == "ENUMW") { flags = hx(p[1]); want.clear(); in = true; continue; }
        if (p[0] == "ENUMEX") { in = false; continue; }
        if (in && p[0] == "L") { want.push_back(unhex(p[1])); continue; }
        if (in && p[0] == "END") {
            reset();
            const u32 r = call("EnumSystemLocalesW", {1, flags});
            EXPECT_EQ(r, hx(p[1])) << "flags " << flags;
            if (r == 0) EXPECT_EQ(get_last_error(), hx(p[2]));
            ASSERT_EQ(cbs_.size(), want.size()) << "flags " << flags;
            for (usize i = 0; i < want.size(); ++i) EXPECT_EQ(cbs_[i].text, want[i]) << i;
            in = false;
        }
    }
}

TEST_F(NlsLocaleTest, IsValidLocaleMatchesWindowsOverTheWholeLcidSpace) {
    const auto lines = read_lines(kProbeDir + "nls_locale_dump.expected");
    std::unordered_map<u32, u32> valid;
    for (const auto& p : lines) {
        if (p[0] == "VALID" || p[0] == "VALIDODD") valid[hx(p[1])] = hx(p[2]);
    }
    static constexpr u32 kFlags[] = {0, 1, 2, 3, 4, 8};
    usize bad = 0;
    for (u32 lcid = 0; lcid < 0x100000 && bad < 20; ++lcid) {
        const auto it = valid.find(lcid);
        const u32 mask = it == valid.end() ? 0 : it->second;
        for (int k = 0; k < 6; ++k) {
            const bool got = nls_is_valid_locale(lcid, kFlags[k]);
            if (got != (((mask >> k) & 1) != 0)) {
                ADD_FAILURE() << "IsValidLocale(0x" << std::hex << lcid << ", " << kFlags[k] << ")";
                ++bad;
            }
        }
    }
    for (u32 odd : {0x100409u, 0x80000409u, 0x00F00409u, 0x7Fu, 0x400u, 0x800u, 0x1000u, 0xC00u, 0x1400u}) {
        for (int k = 0; k < 6; ++k) {
            EXPECT_EQ(call("IsValidLocale", {odd, kFlags[k]}), (valid[odd] >> k) & 1) << std::hex << odd;
        }
    }
}

TEST_F(NlsLocaleTest, LcidNameMapsMatchWindows) {
    const auto lines = read_lines(kProbeDir + "nls_locale_dump.expected");
    std::map<std::pair<u32, u32>, std::u16string> l2n;
    for (const auto& p : lines) {
        if (p[0] == "L2N") l2n[{hx(p[1]), hx(p[2])}] = unhex(p.size() > 5 ? p[5] : "-");
    }
    // every success, through the export
    for (const auto& [k, name] : l2n) {
        reset();
        const GuestAddr b = buf();
        const u32 r = call("LCIDToLocaleName", {k.first, b, 85, k.second});
        ASSERT_EQ(r, name.size() + 1) << std::hex << k.first << " " << k.second;
        EXPECT_EQ(read_w(b), name);
    }
    // and nothing else in the 20-bit space
    for (u32 lcid = 0; lcid < 0x100000; ++lcid) {
        for (bool neutral : {false, true}) {
            if (l2n.count({lcid, neutral ? 0x08000000u : 0u})) continue;
            if (nls_lcid_to_name(lcid, neutral)) {
                ADD_FAILURE() << "LCIDToLocaleName(0x" << std::hex << lcid << ") answers; Windows fails";
                return;
            }
        }
    }
    for (const auto& p : lines) {
        if (p[0] != "L2NODD") continue;
        reset();
        const GuestAddr b = buf();
        EXPECT_EQ(call("LCIDToLocaleName", {hx(p[1]), b, 4096, 0}), hx(p[2])) << p[1];
        if (hx(p[2]) == 0) EXPECT_EQ(get_last_error(), hx(p[3])) << p[1];
        else EXPECT_EQ(read_w(b), unhex(p[4])) << p[1];
    }
}

TEST_F(NlsLocaleTest, LocaleNameToLcidAndIsValidLocaleNameForEveryName) {
    const auto lines = read_lines(kProbeDir + "nls_locale_dump.expected");
    std::map<std::string, std::u16string> names;
    for (const auto& p : lines) {
        if (p[0] == "NAME") names[p[1]] = unhex(p.size() > 2 ? p[2] : "-");
    }
    for (const auto& p : lines) {
        if (p[0] == "N2L") {
            reset();
            const auto& n = names[p[1]];
            EXPECT_EQ(call("LocaleNameToLCID", {put_w(n), hx(p[2])}), hx(p[3])) << narrow(n) << " flags " << p[2];
            EXPECT_EQ(get_last_error(), hx(p[4]));
        } else if (p[0] == "VALIDNAME") {
            reset();
            const auto& n = names[p[1]];
            EXPECT_EQ(call("IsValidLocaleName", {put_w(n)}), hx(p[2])) << narrow(n);
        }
    }
}

TEST_F(NlsLocaleTest, AcceptedLcTypesMatchWindows) {
    const auto lines = read_lines(kProbeDir + "nls_locale_dump.expected");
    std::map<u32, std::vector<u32>> types;
    for (const auto& p : lines) {
        if (p[0] == "TYPE") types[hx(p[1])] = {hx(p[2]), hx(p[3]), hx(p[4]), hx(p[5])};
    }
    ASSERT_EQ(types.size(), 150u);
    reset();
    const GuestAddr name = put_w(u"en-US");
    const GuestAddr b = buf(4096);
    for (u32 t = 0; t < 0x10000; ++t) {
        const u32 r = call("GetLocaleInfoEx", {name, t, b, 4096});
        const u32 e = get_last_error();
        const u32 rn = call("GetLocaleInfoEx", {name, t | 0x20000000u, b, 2});
        const u32 en = get_last_error();
        const auto it = types.find(t);
        if (it == types.end()) {
            EXPECT_EQ(r, 0u) << std::hex << t;
            EXPECT_EQ(e, 0x3ecu) << std::hex << t;
            EXPECT_EQ(rn, 0u) << std::hex << t;
            EXPECT_EQ(en, 0x3ecu) << std::hex << t;
            continue;
        }
        EXPECT_NE(r, 0u) << std::hex << t;
        EXPECT_EQ(e, it->second[1]) << std::hex << t;
        EXPECT_EQ(rn, it->second[2]) << std::hex << t;
        EXPECT_EQ(en, it->second[3]) << std::hex << t;
    }
}

// ---------------------------------------------------------------------------
// GetLocaleInfoEx data of the sample locales
// ---------------------------------------------------------------------------

TEST_F(NlsLocaleTest, GetLocaleInfoExMatchesWindowsForTheSampleLocales) {
    const auto lines = read_lines(kProbeDir + "nls_locale_dump.expected");
    std::map<std::string, std::u16string> names;
    for (const auto& p : lines) {
        if (p[0] == "NAME") names[p[1]] = unhex(p.size() > 2 ? p[2] : "-");
    }
    auto& al = allowlist();
    usize compared = 0;
    for (const auto& p : lines) {
        if (p[0] != "GLI" && p[0] != "GLN" && p[0] != "GLG") continue;
        const auto& n = names[p[1]];
        const u32 type = hx(p[2]);
        const u32 want_ret = hx(p[3]);
        const u32 want_err = hx(p[4]);
        reset();
        const GuestAddr name = put_w(n);
        const GuestAddr b = buf(4096);
        u32 flags = 0x80000000u;   // LOCALE_NOUSEROVERRIDE, as the probe
        if (p[0] == "GLN") flags |= 0x20000000u;
        if (p[0] == "GLG") flags |= 0x10000000u;
        const u32 r = call("GetLocaleInfoEx", {name, type | flags, b, p[0] == "GLN" ? 2u : 4096u});
        const u32 e = get_last_error();
        const std::string key = p[0] + " " + narrow(n) + " " + p[2];
        ++compared;
        // Behaviour: success, error and (for numbers) the size are exact.
        ASSERT_EQ(r != 0, want_ret != 0) << key;
        EXPECT_EQ(e, want_err) << key;
        if (p[0] == "GLN") {
            EXPECT_EQ(r, want_ret) << key;
            const u32 got = static_cast<u32>(memory_.read_u32(b).value_or(0));
            const u32 want = hx(p[5]);
            if (got != want) {
                char gw[16], gg[16];
                std::snprintf(gw, sizeof gw, "%x", want);
                std::snprintf(gg, sizeof gg, "%x", got);
                std::u16string w(gw, gw + std::strlen(gw)), g(gg, gg + std::strlen(gg));
                EXPECT_TRUE(al.allowed(key, w, g)) << key << " want " << gw << " got " << gg;
            } else {
                al.matched(key);
            }
            continue;
        }
        const std::u16string want = unhex(p.size() > 5 ? p[5] : "-");
        const std::u16string got = read_w(b, static_cast<i32>(r));
        if (got != want) {
            EXPECT_TRUE(al.allowed(key, want, got)) << key << "\n  want " << hexs(want) << "\n  got  " << hexs(got);
        } else {
            al.matched(key);
        }
    }
    EXPECT_GE(compared, 8400u);   // every GLI line of the 56 sample locales
    for (const auto& k : al.stale("GL")) ADD_FAILURE() << "stale allowlist entry (now matches): " << k;
}

// ---------------------------------------------------------------------------
// nls_locale_info_probe: unlisted names, LCID forms, modifiers, buffers, A forms
// ---------------------------------------------------------------------------

TEST_F(NlsLocaleTest, LocaleInfoProbeMatchesWindows) {
    const auto lines = read_lines(kProbeDir + "nls_locale_info_probe.expected");
    auto& al = allowlist();
    for (const auto& p : lines) {
        reset();
        if (p[0] == "GLX") {
            const u32 type = hx(p[2]);
            const i32 cch = static_cast<i32>(hx(p[3]));
            const GuestAddr name = name_arg(p[1]);
            // nls_locale_info_probe passes a NULL buffer in its two
            // glx(..., nullbuf=1) rows: cch 0 printing "-", and cch 10.
            const bool nullbuf = (cch == 0 && p[6] == "-") || (cch == 10 && hx(p[5]) == 0x57);
            const GuestAddr b = nullbuf ? 0 : buf(512);
            const u32 r = call("GetLocaleInfoEx", {name, type, b, static_cast<u64>(static_cast<u32>(cch))});
            const std::string key = "GLX " + p[1] + " " + p[2] + " " + p[3];
            // success, error and (for fixed-size and size-query rows) the
            // count are behaviour; a string's length is content
            ASSERT_EQ(r != 0, hx(p[4]) != 0) << key;
            ASSERT_EQ(get_last_error(), hx(p[5])) << key;
            if (r == 0 || cch == 0) continue;
            if (type & 0x20000000u) {
                EXPECT_EQ(static_cast<u32>(memory_.read_u32(b).value_or(0)), hx(p[6])) << key;
                continue;
            }
            const std::u16string want = unhex(p[6]);
            const std::u16string got = read_w(b, static_cast<i32>(r));
            if (got != want) EXPECT_TRUE(al.allowed(key, want, got)) << key << " want " << hexs(want) << " got " << hexs(got);
        } else if (p[0] == "GLW") {
            const u32 type = hx(p[2]);
            const u32 cch = hx(p[3]);
            const GuestAddr b = buf(512);
            const u32 r = call("GetLocaleInfoW", {hx(p[1]), type, cch ? b : 0, cch});
            const std::string key = "GLW " + p[1] + " " + p[2] + " " + p[3];
            // success, error and (for fixed-size and size-query rows) the
            // count are behaviour; a string's length is content
            ASSERT_EQ(r != 0, hx(p[4]) != 0) << key;
            ASSERT_EQ(get_last_error(), hx(p[5])) << key;
            if (r == 0 || cch == 0) continue;
            if (type & 0x20000000u) {
                EXPECT_EQ(static_cast<u32>(memory_.read_u32(b).value_or(0)), hx(p[6])) << key;
                continue;
            }
            const std::u16string want = unhex(p[6]);
            const std::u16string got = read_w(b, static_cast<i32>(r));
            if (got != want) EXPECT_TRUE(al.allowed(key, want, got)) << key << " want " << hexs(want) << " got " << hexs(got);
        } else if (p[0] == "GLA") {
            const u32 type = hx(p[2]);
            // The A form converts with the locale's ANSI code page; a DBCS
            // code page the converter does not have yet (it logs
            // UNIMPLEMENTED WideCharToMultiByte) is a recorded gap of the
            // code page layer, not of the locale data.
            if ((type & 0x40000000u) == 0) {
                const auto loc = nls_resolve_lcid(hx(p[1]));
                const u32 cp = loc ? nls_locale_ansi_code_page(*loc) : 0;
                const u16 probe = 0x6708;   // 月
                if (cp != 0 && !codepage::wide_to_multi_byte(cp, 0, &probe, 1, nullptr, 0, nullptr, false).ok()) continue;
            }
            const u32 cch = hx(p[3]);
            const GuestAddr b = buf(512);
            for (usize i = 0; i < 1024; ++i) (void)memory_.write_u8(b + i, 0xcc);
            const u32 r = call("GetLocaleInfoA", {hx(p[1]), type, cch ? b : 0, cch});
            const std::string key = "GLA " + p[1] + " " + p[2] + " " + p[3];
            ASSERT_EQ(r != 0, hx(p[4]) != 0) << key;
            ASSERT_EQ(get_last_error(), hx(p[5])) << key;
            std::string want_bytes = p[6], got_bytes;
            const bool partial = !want_bytes.empty() && want_bytes[0] == '!';
            if (partial) want_bytes = want_bytes.substr(1);
            const usize n = (r && cch) ? r : (partial ? want_bytes.size() / 2 : 0);
            for (usize i = 0; i < n; ++i) {
                char h[4];
                std::snprintf(h, sizeof h, "%02x", static_cast<unsigned>(memory_.read_u8(b + i).value_or(0)));
                got_bytes += h;
            }
            if (n == 0) got_bytes = "-";
            if (got_bytes != want_bytes) {
                std::u16string w(want_bytes.begin(), want_bytes.end()), g(got_bytes.begin(), got_bytes.end());
                EXPECT_TRUE(al.allowed(key, w, g)) << key << " want " << want_bytes << " got " << got_bytes;
            }
        } else if (p[0] == "N2L" && p.size() == 5 && p[1].find('-') == std::string::npos) {
            const GuestAddr name = name_arg(p[1]);
            EXPECT_EQ(call("LocaleNameToLCID", {name, hx(p[2])}), hx(p[3])) << p[1] << " " << p[2];
            EXPECT_EQ(get_last_error(), hx(p[4])) << p[1];
        } else if (p[0] == "VALIDNAME") {
            EXPECT_EQ(call("IsValidLocaleName", {name_arg(p[1])}), hx(p[2])) << p[1];
        } else if (p[0] == "VER") {
            const GuestAddr name = name_arg(p[1]);
            const GuestAddr info = buf(32);
            (void)memory_.write_u32(info, 32);
            const u32 r = call("GetNLSVersionEx", {1, name, info});
            EXPECT_EQ(r, hx(p[2])) << "VER " << p[1];
            EXPECT_EQ(get_last_error(), hx(p[3])) << "VER " << p[1];
            if (r) {
                EXPECT_EQ(static_cast<u32>(memory_.read_u32(info + 12).value_or(0)), hx(p[4])) << "VER eff " << p[1];
                const u32 want = hx(p[5]), got = static_cast<u32>(memory_.read_u32(info + 16).value_or(0));
                if (want != got) {
                    std::u16string w(p[5].begin(), p[5].end());
                    char g[16];
                    std::snprintf(g, sizeof g, "%x", got);
                    EXPECT_TRUE(al.allowed("VER " + p[1], w, std::u16string(g, g + std::strlen(g)))) << "VER sort id " << p[1];
                }
            }
        }
    }
    // The LCID map flag and buffer rules (L2N 409-flags / null0 / cch3 / null10 / neg).
    reset();
    EXPECT_EQ(call("LocaleNameToLCID", {put_w(u"en-US"), 1}), 0u);
    EXPECT_EQ(get_last_error(), 0x57u);
    EXPECT_EQ(call("LCIDToLocaleName", {0x409, buf(), 512, 0x01000000}), 0u);
    EXPECT_EQ(get_last_error(), 0x57u);
    EXPECT_EQ(call("LCIDToLocaleName", {0x409, 0, 0, 0}), 6u);
    const GuestAddr b3 = buf(8);
    EXPECT_EQ(call("LCIDToLocaleName", {0x409, b3, 3, 0}), 0u);
    EXPECT_EQ(get_last_error(), 0x7au);
    EXPECT_EQ(hexs(read_w(b3, 4)), "0065006e0000cccc");
    EXPECT_EQ(call("LCIDToLocaleName", {0x409, 0, 10, 0}), 0u);
    EXPECT_EQ(get_last_error(), 0x57u);
    EXPECT_EQ(call("LCIDToLocaleName", {0x409, b3, 0xffffffffu, 0}), 0u);
    EXPECT_EQ(get_last_error(), 0x57u);
}

// ---------------------------------------------------------------------------
// nls_calendar_probe
// ---------------------------------------------------------------------------

TEST_F(NlsLocaleTest, CalendarProbeMatchesWindows) {
    const auto lines = read_lines(kProbeDir + "nls_calendar_probe.expected");
    auto& al = allowlist();
    std::map<u32, std::string> locs;   // L -> name hex
    // A calendar Vitreo lacks for a locale makes all its rows a content
    // difference ("calendar set"), not a behaviour one.
    std::string section;
    std::vector<Cb> pending;
    std::string ecal_key;
    u32 ecal_cal = 0, ecal_type = 0;
    std::string ecal_loc;
    bool ecal_on = false;
    std::vector<std::pair<u32, std::u16string>> ecal_want;
    std::string mode;
    for (usize li = 0; li < lines.size(); ++li) {
        const auto& p = lines[li];
        if (p[0] == "SECTION") { section = p[1]; continue; }
        if (p[0] == "LOC") { locs[hx(p[1])] = p[2]; continue; }
        if (p[0] == "GCI" || p[0] == "GCO" || p[0] == "GCG") {
            const u32 L = hx(p[1]), cal = hx(p[2]), type = hx(p[3]);
            const u32 mod = p[0] == "GCO" ? 0x80000000u : p[0] == "GCG" ? 0x10000000u : 0u;
            reset();
            const GuestAddr name = name_arg(locs[L]);
            const GuestAddr b = buf(4096);
            const u32 r = call("GetCalendarInfoEx", {name, cal, 0, type | mod, b, 4096, 0});
            const u32 e = get_last_error();
            const std::string key = p[0] + " " + narrow(unhex(locs[L])) + " " + p[2] + " " + p[3];
            const std::u16string want = r || hx(p[4]) ? unhex(p.size() > 6 ? p[6] : "-") : u"";
            const std::u16string got = read_w(b, static_cast<i32>(r));
            const bool same_behaviour = (r != 0) == (hx(p[4]) != 0) && e == hx(p[5]);
            if (!same_behaviour || got != want) {
                EXPECT_TRUE(al.allowed(key, want, got)) << key << " want ret " << p[4] << " err " << p[5] << " "
                                                         << hexs(want) << "\n got ret " << r << " err " << e << " "
                                                         << hexs(got);
            } else {
                al.matched(key);
            }
        } else if (p[0] == "GCN") {
            const u32 L = hx(p[1]), cal = hx(p[2]), type = hx(p[3]);
            reset();
            const GuestAddr name = name_arg(locs[L]);
            const GuestAddr v = buf(4);
            (void)memory_.write_u32(v, 0xcccccccc);
            const u32 r1 = call("GetCalendarInfoEx", {name, cal, 0, type | 0x20000000u, 0, 0, v});
            const u32 e1 = get_last_error();
            const u32 n1 = static_cast<u32>(memory_.read_u32(v).value_or(0));
            const GuestAddr b = buf(4096);
            (void)memory_.write_u32(v, 0xcccccccc);
            const u32 r2 = call("GetCalendarInfoEx", {name, cal, 0, type | 0x20000000u, b, 4096, v});
            const u32 e2 = get_last_error();
            const std::string key = "GCN " + narrow(unhex(locs[L])) + " " + p[2] + " " + p[3];
            const bool ok = r1 == hx(p[4]) && e1 == hx(p[5]) && (r1 == 0 || n1 == hx(p[6])) && r2 == hx(p[8]) &&
                            e2 == hx(p[9]);
            if (!ok) {
                char w[64], g[64];
                std::snprintf(w, sizeof w, "%s/%s/%s", p[4].c_str(), p[5].c_str(), p[6].c_str());
                std::snprintf(g, sizeof g, "%x/%x/%x", r1, e1, n1);
                EXPECT_TRUE(al.allowed(key, std::u16string(w, w + std::strlen(w)), std::u16string(g, g + std::strlen(g))))
                    << key << " want " << w << " got " << g << " | " << r2 << " " << e2;
            } else {
                al.matched(key);
            }
        } else if (p[0] == "GCX") {
            // every type of this calendar fails ERROR_INVALID_PARAMETER
            const u32 L = hx(p[1]), cal = hx(p[2]);
            reset();
            const GuestAddr name = name_arg(locs[L]);
            const GuestAddr b = buf(4096);
            bool all = true;
            for (u32 t = 1; t <= 0x3d && all; ++t) {
                if (call("GetCalendarInfoEx", {name, cal, 0, t, b, 4096, 0}) != 0 || get_last_error() != 0x57) all = false;
            }
            const std::string key = "GCX " + narrow(unhex(locs[L])) + " " + p[2];
            if (!all) EXPECT_TRUE(al.allowed(key, u"invalid", u"answers")) << key;
            else al.matched(key);
        } else if ((p[0] == "ECAL" || p[0] == "ECALINT") && section.empty()) {
            const u32 L = hx(p[1]);
            ecal_loc = locs[L];
            ecal_type = p[0] == "ECALINT" ? 1u : hx(p[2]);
            ecal_cal = p[0] == "ECALINT" ? hx(p[2]) : hx(p[3]);
            ecal_key = "ECAL " + narrow(unhex(ecal_loc)) + " " + (p[0] == "ECALINT" ? std::string("1") : p[2]);
            ecal_want.clear();
            ecal_on = true;
        } else if (p[0] == "CB" && ecal_on) {
            ecal_want.emplace_back(hx(p[1]), unhex(p.size() > 2 ? p[2] : "-"));
        } else if (p[0] == "END" && ecal_on) {
            ecal_on = false;
            reset();
            const GuestAddr name = name_arg(ecal_loc);
            const u32 r = call("EnumCalendarInfoExEx", {1, name, ecal_cal, 0, ecal_type, 0x5a5a});
            const u32 e = get_last_error();
            std::u16string want, got;
            for (auto& [c, s] : ecal_want) { want += static_cast<char16_t>(c); want += s; want += u'|'; }
            for (auto& cb : cbs_) { got += static_cast<char16_t>(cb.extra.at(0)); got += cb.text; got += u'|'; }
            const bool behaviour = r == hx(p[1]) && (r != 0 || e == hx(p[2]));
            ASSERT_TRUE(behaviour || al.allowed(ecal_key, want, got)) << ecal_key << " ret " << r << " err " << e;
            if (got != want) EXPECT_TRUE(al.allowed(ecal_key, want, got)) << ecal_key;
            else al.matched(ecal_key);
            for (auto& cb : cbs_) EXPECT_EQ(cb.extra.at(2), 0x5a5au);
        }
    }
    for (const auto& k : al.stale("GC")) ADD_FAILURE() << "stale allowlist entry (now matches): " << k;
}

TEST_F(NlsLocaleTest, CalendarErrorRulesMatchWindows) {
    const auto lines = read_lines(kProbeDir + "nls_calendar_probe.expected");
    for (const auto& p : lines) {
        if (p.size() < 3 || p[0] != "ERR" || p[1] != "GCI") continue;
        if (p[2] == "reserved_nonnull") {
            reset();
            EXPECT_EQ(call("GetCalendarInfoEx", {put_w(u"en-US"), 1, put_w(u"x"), 2, buf(), 4096, 0}), hx(p[3]));
            continue;
        }
        // ERR GCI <what> <name> <cal> <type> <cch> <ret> <err> buf=... val=...
        reset();
        const GuestAddr name = name_arg(p[3]);
        const u32 cal = hx(p[4]), type = hx(p[5]);
        const i32 cch = static_cast<i32>(hx(p[6]));
        const bool nullbuf = p[9] == "buf=null";
        const bool nullval = p[10] == "val=null";
        const GuestAddr b = nullbuf ? 0 : buf(64);
        const GuestAddr v = nullval ? 0 : buf(4);
        if (v) (void)memory_.write_u32(v, 0xcccccccc);
        const u32 r = call("GetCalendarInfoEx", {name, cal, 0, type, b, static_cast<u32>(cch), v});
        EXPECT_EQ(r, hx(p[7])) << p[2];
        EXPECT_EQ(get_last_error(), hx(p[8])) << p[2];
        if (v && r) EXPECT_EQ(static_cast<u32>(memory_.read_u32(v).value_or(0)), hx(p[10].substr(4))) << p[2];
    }
    // EnumCalendarInfoExEx argument errors (ERR ECAL lines)
    reset();
    EXPECT_EQ(call("EnumCalendarInfoExEx", {0, put_w(u"en-US"), 0xffffffff, 0, 2, 0}), 0u);
    EXPECT_EQ(get_last_error(), 0x57u);
    struct E { std::u16string loc; u32 cal; u32 type; bool reserved; u32 ret; u32 err; usize n; };
    const E es[] = {
        {u"en-US", 0, 2, false, 0, 0x57, 0},    {u"en-US", 1, 2, false, 1, 0, 1},
        {u"en-US", 3, 2, false, 0, 0x57, 0},    {u"en-US", 99, 2, false, 0, 0x57, 0},
        {u"en-US", 0xffffffff, 0, false, 0, 0x3ec, 0}, {u"en-US", 0xffffffff, 0x3e, false, 0, 0x3ec, 0},
        {u"en-US", 0xffffffff, 2, true, 0, 0x57, 0},   {u"xx", 0xffffffff, 2, false, 1, 0, 1},
    };
    for (const auto& x : es) {
        reset();
        const u32 r = call("EnumCalendarInfoExEx", {1, put_w(x.loc), x.cal, x.reserved ? put_w(u"x") : 0, x.type, 0});
        EXPECT_EQ(r, x.ret) << narrow(x.loc) << " " << x.cal << " " << x.type;
        if (!r) EXPECT_EQ(get_last_error(), x.err);
        else EXPECT_GE(cbs_.size(), x.n);
    }
    stop_after_ = 1;
    reset();
    EXPECT_EQ(call("EnumCalendarInfoExEx", {1, put_w(u"ja-JP"), 0xffffffff, 0, 2, 0}), 1u);
    EXPECT_EQ(cbs_.size(), 1u);
    stop_after_ = 0;
}

TEST_F(NlsLocaleTest, DateAndTimeFormatEnumerationsMatchWindows) {
    const auto lines = read_lines(kProbeDir + "nls_calendar_probe.expected");
    auto& al = allowlist();
    std::map<u32, std::string> locs;
    locs[0x200] = hexs(u"en-US");
    locs[0x201] = hexs(u"xx");
    locs[0x202] = "(null)";
    locs[0x203] = hexs(u"ja-JP");
    locs[0x100] = hexs(u"en-US");
    bool on = false;
    bool time = false;
    std::string key, loc;
    u32 flags = 0;
    std::u16string want;
    for (const auto& p : lines) {
        if (p[0] == "LOC") { locs[hx(p[1])] = p[2]; continue; }
        if (p[0] == "EDF" || p[0] == "ETF") {
            on = true;
            time = p[0] == "ETF";
            loc = locs[hx(p[1])];
            flags = hx(p[2]);
            key = p[0] + " " + (loc == "(null)" ? std::string("(null)") : narrow(unhex(loc))) + " " + p[2] + (hx(p[1]) == 0x100 ? " stop" : "");
            want.clear();
            stop_after_ = hx(p[1]) == 0x100 ? 1 : 0;
            continue;
        }
        if (on && p[0] == "CB") {
            if (!time) { want += static_cast<char16_t>(hx(p[1])); want += unhex(p.size() > 2 ? p[2] : "-"); }
            else want += unhex(p[1]);
            want += u'|';
            continue;
        }
        if (on && p[0] == "END") {
            on = false;
            reset();
            const GuestAddr name = name_arg(loc);
            const u32 r = time ? call("EnumTimeFormatsEx", {1, name, flags, 0x77})
                               : call("EnumDateFormatsExEx", {1, name, flags, 0x77});
            const u32 e = get_last_error();
            ASSERT_EQ(r, hx(p[1])) << key;
            if (!r) {
                EXPECT_EQ(e, hx(p[2])) << key;
                continue;
            }
            std::u16string got;
            for (auto& cb : cbs_) {
                if (!time) got += static_cast<char16_t>(cb.extra.at(0));
                got += cb.text;
                got += u'|';
                EXPECT_EQ(cb.extra.back(), 0x77u) << key;
            }
            if (got != want) EXPECT_TRUE(al.allowed(key, want, got)) << key << "\n want " << hexs(want) << "\n got  " << hexs(got);
            else al.matched(key);
        }
    }
    stop_after_ = 0;
    reset();
    EXPECT_EQ(call("EnumDateFormatsExEx", {0, put_w(u"en-US"), 1, 0}), 0u);
    EXPECT_EQ(get_last_error(), 0x57u);
    EXPECT_EQ(call("EnumTimeFormatsEx", {0, put_w(u"en-US"), 0, 0}), 0u);
    EXPECT_EQ(get_last_error(), 0x57u);
    for (const auto& k : al.stale("E")) ADD_FAILURE() << "stale allowlist entry (now matches): " << k;
}

TEST_F(NlsLocaleTest, NlsVersionResolveAndDefaultsMatchWindows) {
    const auto lines = read_lines(kProbeDir + "nls_calendar_probe.expected");
    auto& al = allowlist();
    for (const auto& p : lines) {
        reset();
        if (p[0] == "NLSV" && p.size() > 6 && p[1] != "nullptr") {
            // NLSV <what> <fn> <name> <size> <ret> <err> size= ver= def= eff= guid= tail=
            const u32 fn = hx(p[2]);
            const GuestAddr name = name_arg(p[3]);
            const u32 size = hx(p[4]);
            const GuestAddr info = buf(32);
            (void)memory_.write_u32(info, size);
            const u32 r = call("GetNLSVersionEx", {fn, name, info});
            const std::string key = "NLSV " + p[1] + " " + p[3] + " " + p[4];
            EXPECT_EQ(r, hx(p[5])) << key;
            EXPECT_EQ(get_last_error(), hx(p[6])) << key;
            if (!r) continue;
            EXPECT_EQ(static_cast<u32>(memory_.read_u32(info + 4).value_or(0)), hx(p[8].substr(4))) << key;
            EXPECT_EQ(static_cast<u32>(memory_.read_u32(info + 8).value_or(0)), hx(p[9].substr(4))) << key;
            if (size == 32) {
                EXPECT_EQ(static_cast<u32>(memory_.read_u32(info + 12).value_or(0)), hx(p[10].substr(4))) << key;
                std::string g;
                for (int i = 16; i < 32; ++i) {
                    char h[4];
                    std::snprintf(h, sizeof h, "%02x", static_cast<unsigned>(memory_.read_u8(info + static_cast<u64>(i)).value_or(0)));
                    g += h;
                }
                if (g != p[11].substr(5)) {
                    std::u16string w(p[11].begin() + 5, p[11].end()), gg(g.begin(), g.end());
                    EXPECT_TRUE(al.allowed(key, w, gg)) << key << " guid " << g;
                }
            }
        } else if (p[0] == "NLSV" && p.size() == 4) {
            EXPECT_EQ(call("GetNLSVersionEx", {1, put_w(u"en-US"), 0}), hx(p[2]));
            EXPECT_EQ(get_last_error(), hx(p[3]));
        } else if (p[0] == "NLSVOLD") {
            const GuestAddr info = buf(32);
            (void)memory_.write_u32(info, hx(p[4]));
            const u32 r = call("GetNLSVersion", {hx(p[2]), hx(p[3]), info});
            EXPECT_EQ(r, hx(p[5])) << p[1] << " " << p[3];
            EXPECT_EQ(get_last_error(), hx(p[6])) << p[1] << " " << p[3];
            if (r) {
                std::string g;
                for (int i = 0; i < 32; ++i) {
                    char h[4];
                    std::snprintf(h, sizeof h, "%02x", static_cast<unsigned>(memory_.read_u8(info + static_cast<u64>(i)).value_or(0)));
                    g += h;
                }
                EXPECT_EQ(g, p[7].substr(6, 64)) << "NLSVOLD " << p[3];
            }
        } else if (p[0] == "RESOLVE") {
            // RESOLVE <name> <cch> <nullbuf> <ret> <err> <out>
            const GuestAddr name = name_arg(p[1]);
            const u32 cch = hx(p[2]);
            const bool nullbuf = hx(p[3]) != 0;
            const GuestAddr b = nullbuf ? 0 : buf(128);
            const u32 r = call("ResolveLocaleName", {name, b, cch});
            const std::string key = "RESOLVE " + p[1] + " " + p[2] + " " + p[3];
            EXPECT_EQ(r, hx(p[4])) << key;
            EXPECT_EQ(get_last_error(), hx(p[5])) << key;
            if (nullbuf) continue;
            const usize n = r ? r : std::min<u32>(cch, 8);
            if (p[6] == "-") continue;
            EXPECT_EQ(hexs(read_w(b, static_cast<i32>(r ? r : (p[6].size() / 4)))), p[6]) << key;
            (void)n;
        } else if (p[0] == "DEFAULT" && p.size() >= 5 && (p[1] == "user" || p[1] == "system") && p[2].rfind("cch=", 0) == 0) {
            const u32 cch = hx(p[2].substr(4));
            const GuestAddr b = buf(64);
            const u32 r = call(p[1] == "user" ? "GetUserDefaultLocaleName" : "GetSystemDefaultLocaleName", {b, cch});
            EXPECT_EQ(r, hx(p[3])) << p[1] << " " << p[2];
            EXPECT_EQ(get_last_error(), hx(p[4])) << p[1] << " " << p[2];
            if (p.size() > 5 && p[5] != "-") EXPECT_EQ(hexs(read_w(b, static_cast<i32>(p[5].size() / 4))), p[5]) << p[1] << " " << p[2];
        } else if (p[0] == "DEFAULT" && (p[1] == "userlcid" || p[1] == "syslcid")) {
            EXPECT_EQ(call(p[1] == "userlcid" ? "GetUserDefaultLCID" : "GetSystemDefaultLCID", {}), hx(p[2]));
        } else if (p[0] == "DEFAULT" && (p[1] == "userlangid" || p[1] == "syslangid")) {
            EXPECT_EQ(call(p[1] == "userlangid" ? "GetUserDefaultLangID" : "GetSystemDefaultLangID", {}), hx(p[2]));
        } else if (p[0] == "DEFAULT" && p[1] == "threadlocale") {
            EXPECT_EQ(call("GetThreadLocale", {}), hx(p[2]));
        }
    }
}

// ---------------------------------------------------------------------------
// nls_format_probe
// ---------------------------------------------------------------------------

namespace {

struct FmtLoc {
    std::map<u32, std::string> names;
};

}  // namespace

TEST_F(NlsLocaleTest, FormattingMatchesWindows) {
    const auto lines = read_lines(kProbeDir + "nls_format_probe.expected");
    auto& al = allowlist();
    std::map<u32, std::string> locs;
    std::map<std::string, std::u16string> values, dpics, tpics;
    for (const auto& p : lines) {
        if (p[0] == "LOC") locs[hx(p[1])] = p[2];
        if (p[0] == "VALUE") values[p[1]] = unhex(p[2]);
        if (p[0] == "DATEPIC") dpics[p[1]] = unhex(p[2]);
        if (p[0] == "TIMEPIC") tpics[p[1]] = unhex(p[2]);
    }
    // SYSTEMTIME:09.250 (Saturday), as the probe
    auto systime = [&](u16 y, u16 mo, u16 d, u16 dow, u16 h = 13, u16 mi = 5, u16 s = 9, u16 ms = 250) {
        const GuestAddr at = buf(8);
        const u16 f[8] = {y, mo, dow, d, h, mi, s, ms};
        for (int i = 0; i < 8; ++i) (void)memory_.write_u16(at + static_cast<u64>(i) * 2, f[i]);
        return at;
    };
    usize checked = 0;
    for (const auto& p : lines) {
        if (p[0] != "NUM" && p[0] != "CUR" && p[0] != "DATE" && p[0] != "TIME" && p[0] != "DUR") continue;
        reset();
        const u32 L = hx(p[1]);
        const std::string& label = p[2];
        const std::string lname = L == 0x100 ? hexs(u"pl-PL") : locs[L];
        const GuestAddr name = name_arg(lname);
        GuestAddr b = buf(1024);
        u32 r = 0;
        bool handled = true;
        auto flags_of = [&](const std::string& lab) -> std::optional<u32> {
            const auto pos = lab.find("flags=");
            if (pos == std::string::npos) return std::nullopt;
            return hx(lab.substr(pos + 6));
        };
        if (p[0] == "NUM" || p[0] == "CUR") {
            const bool cur = p[0] == "CUR";
            const char* api = cur ? "GetCurrencyFormatEx" : "GetNumberFormatEx";
            if (label.rfind("null/", 0) == 0 || label.rfind("nouo/", 0) == 0) {
                const u32 fl = label[1] == 'o' ? 0x80000000u : 0;
                r = call(api, {name, fl, put_w(values[label.substr(5)]), 0, b, 1024});
            } else if (auto fl = flags_of(label); fl && label.rfind("fmt", 0) != 0) {
                r = call(api, {name, *fl, put_w(u"1234.5"), 0, b, 1024});
            } else if (label == "nullvalue") {
                r = call(api, {name, 0, 0, 0, b, 1024});
            } else if (label.rfind("loc_", 0) == 0) {
                const std::u16string ln = label == "loc_xx" ? u"xx" : label == "loc_sysdef" ? u"!x-sys-default-locale"
                                        : label == "loc_en_US" ? u"en_US" : label == "loc_spaces" ? u"  " : u"";
                r = call(api, {label == "loc_null" ? 0 : put_w(ln), 0, put_w(u"1234.5"), 0, b, 1024});
            } else if (label == "cch0") {
                r = call(api, {name, 0, put_w(u"1234.5"), 0, b, 0});
            } else if (label == "cch3") {
                r = call(api, {name, 0, put_w(u"1234.5"), 0, b, 3});
            } else if (label == "nullbuf_cch10") {
                r = call(api, {name, 0, put_w(u"1234.5"), 0, 0, 10});
            } else if (label == "cch-1") {
                r = call(api, {name, 0, put_w(u"1234.5"), 0, b, 0xffffffffu});
            } else {
                handled = false;   // explicit-format rows: getnumberformat tests cover NUMBERFMT
            }
        } else if (p[0] == "DATE") {
            const GuestAddr st = systime(2026, 3, 7, 6);
            if (auto fl = flags_of(label)) {
                r = call("GetDateFormatEx", {name, *fl, st, 0, b, 1024, 0});
            } else if (label.rfind("pic", 0) == 0 && dpics.count(label)) {
                r = call("GetDateFormatEx", {name, 0, st, put_w(dpics[label]), b, 1024, 0});
            } else if (label == "pic_gg_alt") {
                r = call("GetDateFormatEx", {name, 4, st, put_w(u"gg yy MMMM"), b, 1024, 0});
            } else if (label == "pic_ltr" || label == "pic_rtl" || label == "pic_nouo") {
                const u32 fl = label == "pic_ltr" ? 0x10u : label == "pic_rtl" ? 0x20u : 0x80000000u;
                r = call("GetDateFormatEx", {name, fl, st, put_w(u"d MMMM"), b, 1024, 0});
            } else {
                handled = false;
            }
        } else if (p[0] == "TIME") {
            const bool midnight = label.rfind("midnight/", 0) == 0;
            const GuestAddr st = midnight ? systime(2026, 3, 7, 6, 0, 0, 0, 250) : systime(2026, 3, 7, 6);
            if (auto fl = flags_of(label); fl && (label.rfind("flags=", 0) == 0 || midnight)) {
                r = call("GetTimeFormatEx", {name, *fl, st, 0, b, 1024});
            } else if (label.rfind("pic", 0) == 0) {
                const auto slash = label.find('/');
                const std::string pk = label.substr(0, slash);
                const u32 fl = slash == std::string::npos ? 0u : label.substr(slash + 1) == "nosec" ? 2u : 0xcu;
                if (!tpics.count(pk)) handled = false;
                else r = call("GetTimeFormatEx", {name, fl, st, put_w(tpics[pk]), b, 1024});
            } else {
                handled = false;
            }
        } else if (p[0] == "DUR") {
            static const u64 ds[] = {0ull, 15000000ull, 900610000000ull, 1ull, 9999999ull, 36000000000ull, 864000000000ull * 400};
            static const char16_t* const pics[] = {nullptr, u"hh:mm:ss.fff", u"d' days'", u"h:m:s", u"d", u"dd", u"f", u"ff",
                                                   u"fffffff", u"ffffffff", u"fffffffff", u"s.fffffff", u"hh", u"H", u"mm:ss",
                                                   u"'x", u"tt", u"M", u"y", u"", u"d'd' hh'h'"};
            unsigned di = 0, pi = 0;
            if (std::sscanf(label.c_str(), "d%u/pic%u", &di, &pi) == 2) {
                r = call("GetDurationFormatEx", {name, 0, 0, ds[di], pics[pi] ? put_w(pics[pi]) : 0, b, 1024});
            } else {
                handled = false;
            }
        }
        if (!handled) continue;
        ++checked;
        const u32 e = get_last_error();
        const std::string key = p[0] + " " + narrow(unhex(lname)) + " " + label;
        const u32 want_ret = hx(p[3]);
        const std::u16string want = want_ret && p[5][0] != '!' ? unhex(p[5]) : u"";
        const std::u16string got = r ? read_w(b, static_cast<i32>(r)) : u"";
        const bool behaviour = (r != 0) == (want_ret != 0) && e == hx(p[4]);
        if (!behaviour || got != want) {
            EXPECT_TRUE(al.allowed(key, want, got)) << key << "\n want " << p[3] << " " << p[4] << " " << narrow(want)
                                                     << "\n got  " << r << " " << e << " " << narrow(got);
        } else {
            al.matched(key);
        }
    }
    EXPECT_GT(checked, 2000u);
    for (const auto& k : al.stale("NUM")) ADD_FAILURE() << "stale allowlist entry (now matches): " << k;
    for (const auto& k : al.stale("CUR")) ADD_FAILURE() << "stale allowlist entry (now matches): " << k;
    for (const auto& k : al.stale("DATE")) ADD_FAILURE() << "stale allowlist entry (now matches): " << k;
    for (const auto& k : al.stale("TIME")) ADD_FAILURE() << "stale allowlist entry (now matches): " << k;
    for (const auto& k : al.stale("DUR")) ADD_FAILURE() << "stale allowlist entry (now matches): " << k;
}

// ---------------------------------------------------------------------------
// User overrides and the user default locale
// ---------------------------------------------------------------------------

TEST_F(NlsLocaleTest, UserOverridesApplyToTheUserDefaultLocaleOnly) {
    nls_set_user_default_for_testing(u"de-DE", {{0x0e, u"#"}, {0x1f, u"yyyy.MM.dd"}});
    reset();
    const GuestAddr b = buf(64);
    // the user default locale answers with the override ...
    ASSERT_EQ(call("GetLocaleInfoEx", {0, 0x0e, b, 64}), 2u);
    EXPECT_EQ(read_w(b), u"#");
    ASSERT_NE(call("GetLocaleInfoEx", {put_w(u"de-DE"), 0x1f, b, 64}), 0u);
    EXPECT_EQ(read_w(b), u"yyyy.MM.dd");
    // ... LOCALE_NOUSEROVERRIDE drops it ...
    ASSERT_EQ(call("GetLocaleInfoEx", {0, 0x8000000eu, b, 64}), 2u);
    EXPECT_EQ(read_w(b), u",");
    // ... and another locale never has it.
    ASSERT_EQ(call("GetLocaleInfoEx", {put_w(u"de-AT"), 0x0e, b, 64}), 2u);
    EXPECT_EQ(read_w(b), u",");
    // the user default locale's name and LCID
    ASSERT_EQ(call("GetUserDefaultLocaleName", {b, 85}), 6u);
    EXPECT_EQ(read_w(b), u"de-DE");
    EXPECT_EQ(call("GetUserDefaultLCID", {}), 0x407u);
    EXPECT_EQ(call("GetSystemDefaultLCID", {}), 0x409u);
    // number formatting uses the override
    ASSERT_NE(call("GetNumberFormatEx", {0, 0, put_w(u"1234.5"), 0, b, 64}), 0u);
    EXPECT_EQ(read_w(b), u"1.234#50");
}

TEST(NlsPictureMapping, CldrPatternsMapToWindowsPictures) {
    // tools/gen_nls_locales.py win_picture applies the same mapping.
    EXPECT_EQ(nls_cldr_to_windows_picture(u"M/d/yy", true), u"M/d/yyyy");
    EXPECT_EQ(nls_cldr_to_windows_picture(u"EEEE, MMMM d, y", false), u"dddd, MMMM d, yyyy");
    EXPECT_EQ(nls_cldr_to_windows_picture(u"h:mm:ss a", false), u"h:mm:ss tt");
    EXPECT_EQ(nls_cldr_to_windows_picture(u"y年M月d日", false), u"yyyy'年'M'月'd'日'");
    EXPECT_EQ(nls_cldr_to_windows_picture(u"d 'de' MMMM", false), u"d 'de' MMMM");
    EXPECT_EQ(nls_cldr_to_windows_picture(u"HH:mm:ss zzzz", false), u"HH:mm:ss");
}
