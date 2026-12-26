/// @file test_nls_sort.cpp
/// @brief kernel32 NLS sorting (CompareString*, LCMapString*, FindNLSString*,
///        IsNLSDefinedString, lstrcmp*) against the winoracle measurements.
///
/// Expected values are Windows' (Windows 11, NLS 0x60502):
///   tools/oracle_probe/nls_sort_probe.expected   (+ .x86.expected)
///   tools/oracle_probe/nls_sort_probe2.expected  (+ .x86.expected)
///   tools/oracle_probe/nls_sort_probe3.expected
/// BEHAVIOUR (return values, errors, flag validation, sort-handle rules,
/// FindNLSStringEx results, IsNLSDefinedString, mappings) and the sort-key
/// LAYOUT (sections, Far-East and special sections, case/width and the
/// diacritic shape) must match exactly. ORDER comes from CLDR collation: a
/// CompareStringEx result, mapping or key property may differ from Windows
/// only when tools/nls/sort_windows_differences.txt lists it under a
/// documented category; an
/// entry that no longer differs fails the suite. Set
/// VITREO_NLS_SORT_DIFF_OUT=<path> to write every difference for review.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/kernel32/locale/lcmap.hpp>
#include <winapi/kernel32/locale/locale_string.hpp>
#include <winapi/kernel32/locale/locale_string_internal.hpp>
#include <winapi/kernel32/locale/nls_sort.hpp>
#include <winapi/kernel32/locale/nls_api_internal.hpp>
#include <winapi/kernel32/locale/nls_locale_db.hpp>
#include <winapi/kernel32/locale/nls_user_default.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/core/marshaler.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

const std::string kProbeDir = std::string(VITREO_SOURCE_DIR) + "/tools/oracle_probe/";

using Lines = std::vector<std::vector<std::string>>;

Lines read_lines(const std::string& path) {
    std::ifstream f(path);
    Lines out;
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

const Lines& probe(const std::string& name) {
    static std::map<std::string, Lines> cache;
    auto it = cache.find(name);
    if (it == cache.end()) it = cache.emplace(name, read_lines(kProbeDir + name)).first;
    return it->second;
}

u32 hx(const std::string& s) { return static_cast<u32>(std::strtoul(s.c_str(), nullptr, 16)); }

std::u16string unhex(const std::string& s) {
    std::u16string out;
    if (s == "-" || s == "\"\"" || s == "(null)") return out;
    for (usize i = 0; i + 4 <= s.size(); i += 4) out.push_back(static_cast<char16_t>(std::stoul(s.substr(i, 4), nullptr, 16)));
    return out;
}

std::vector<u8> unhex_bytes(const std::string& s) {
    std::vector<u8> out;
    if (s == "-") return out;
    for (usize i = 0; i + 2 <= s.size(); i += 2) out.push_back(static_cast<u8>(std::stoul(s.substr(i, 2), nullptr, 16)));
    return out;
}

std::string hex_bytes(const std::vector<u8>& v) {
    std::string out;
    char b[4];
    for (u8 x : v) {
        std::snprintf(b, sizeof b, "%02x", x);
        out += b;
    }
    return out.empty() ? "-" : out;
}

std::string hexw(std::u16string_view s) {
    std::string out;
    char b[8];
    for (char16_t c : s) {
        std::snprintf(b, sizeof b, "%04x", static_cast<unsigned>(c));
        out += b;
    }
    return out.empty() ? "-" : out;
}

std::string xs(u32 v) {
    char b[16];
    std::snprintf(b, sizeof b, "%x", v);
    return b;
}

/// Documented CLDR-vs-Windows differences, keyed "<KIND> <fields...>"; a key
/// ending in " *" covers every key with that prefix.
class Differences {
public:
    Differences() {
        std::ifstream f(std::string(VITREO_SOURCE_DIR) + "/tools/nls/sort_windows_differences.txt");
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == '#') continue;
            const auto tab = line.find('\t');
            if (tab == std::string::npos) continue;
            entries_[line.substr(tab + 1)] = line.substr(0, tab);
        }
        if (const char* p = std::getenv("VITREO_NLS_SORT_DIFF_OUT")) out_ = std::fopen(p, "a");
    }
    ~Differences() {
        if (out_) std::fclose(out_);
    }
    /// A difference: OK when listed.
    bool allowed(const std::string& key, const std::string& want, const std::string& got) {
        if (out_) std::fprintf(out_, "%s\t%s\t%s\n", key.c_str(), want.c_str(), got.c_str());
        if (const auto e = entry(key)) {
            used_.insert(*e);
            return true;
        }
        return false;
    }
    void matched(const std::string& key) {
        if (const auto e = entry(key)) matched_.insert(*e);
    }
    /// Listed keys (of @p kind) that were checked and never differed.
    std::vector<std::string> stale(const std::string& kind) const {
        std::vector<std::string> out;
        for (const auto& [k, cat] : entries_) {
            if (k.rfind(kind + " ", 0) == 0 && matched_.count(k) && !used_.count(k)) out.push_back(k);
        }
        return out;
    }

private:
    std::optional<std::string> entry(const std::string& key) const {
        if (entries_.count(key)) return key;
        for (usize cut = key.size(); cut > 0; --cut) {
            if (key[cut - 1] != ' ') continue;
            const std::string w = key.substr(0, cut) + "*";
            if (entries_.count(w)) return w;
        }
        return std::nullopt;
    }
    std::map<std::string, std::string> entries_;
    std::set<std::string> used_, matched_;
    FILE* out_ = nullptr;
};

Differences& differences() {
    static Differences d;
    return d;
}

/// Splits a sort key into its five sections (terminator dropped). A primary
/// byte is never 01, so the first four 01 bytes are the separators.
std::vector<std::vector<u8>> sections(const std::vector<u8>& key) {
    std::vector<std::vector<u8>> s(5);
    usize sec = 0;
    for (usize i = 0; i < key.size(); ++i) {
        if (sec < 4 && key[i] == 0x01) {
            ++sec;
            continue;
        }
        if (sec == 4 && i + 1 == key.size() && key[i] == 0) break;
        s[sec].push_back(key[i]);
    }
    return s;
}

std::vector<u8> diacritic_shape(std::vector<u8> d) {
    for (u8& b : d) b = b == 0x02 ? 0x02 : 0xdd;
    return d;
}

}  // namespace

class NlsSortTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr kData = 0x100000;
    static constexpr GuestAddr kStack = 0x80000;

    bool is64() const { return GetParam(); }

    void SetUp() override {
        // The recordings hold much of Windows' own collation data and are not
        // part of the source tree.
        if (!std::filesystem::exists(kProbeDir + "nls_sort_probe.expected")) GTEST_SKIP() << "no NLS recordings here";
        mgr_ = std::make_unique<LocaleStringManager>();
        (void)memory_.map_region(kData, 0x200000, MemoryProtection::ReadWrite);
        (void)memory_.map_region(kStack, 0x10000, MemoryProtection::ReadWrite);
        nls_set_user_default_for_testing(u"en-US", {});
        exports_ = create_locale_string_thunks(*mgr_);
    }
    void TearDown() override { nls_set_user_default_for_testing(u"", {}); }

    /// Runs @p body with a Marshaler whose arguments are @p args (stdcall on
    /// x86, the x64 convention on x64); returns EAX/RAX.
    u64 run(std::initializer_list<u64> args, const std::function<void(Marshaler&)>& body, u32 last_error = 0) {
        cpu::CpuState state;
        std::vector<u64> a(args);
        if (is64()) {
            state.init_long_mode();
            state.gpr.rsp = kStack + 0x800;
            u64* regs[4] = {&state.gpr.rcx, &state.gpr.rdx, &state.gpr.r8, &state.gpr.r9};
            for (usize i = 0; i < a.size(); ++i) {
                if (i < 4) *regs[i] = a[i];
                else (void)memory_.write_u64(state.gpr.rsp + 0x28 + (i - 4) * 8, a[i]);
            }
        } else {
            state.init_protected_mode();
            state.set_sp(kStack + 0x800);
            for (usize i = 0; i < a.size(); ++i) (void)memory_.write_u32(kStack + 0x800 + 4 + i * 4, static_cast<u32>(a[i]));
        }
        Marshaler m(memory_);
        m.attach_cpu(state);
        set_last_error(last_error);
        body(m);
        return is64() ? state.gpr.rax : (state.gpr.rax & 0xffffffffu);
    }

    u32 call(const std::string& name, std::initializer_list<u64> args, u32 last_error = 0) {
        const ExportEntry* e = nullptr;
        for (const auto& x : exports_.entries) {
            if (x.name == name) e = &x;
        }
        EXPECT_NE(e, nullptr) << name;
        if (!e) return 0;
        return static_cast<u32>(run(args, [&](Marshaler& m) { e->handler(m); }, last_error));
    }

    GuestAddr put_w(std::u16string_view s) {
        const GuestAddr at = next_;
        for (usize i = 0; i < s.size(); ++i) (void)memory_.write_u16(at + i * 2, static_cast<u16>(s[i]));
        (void)memory_.write_u16(at + s.size() * 2, 0);
        next_ += (s.size() + 1) * 2 + 16;
        return at;
    }
    GuestAddr put_a(std::string_view s) {
        const GuestAddr at = next_;
        for (usize i = 0; i < s.size(); ++i) (void)memory_.write_u8(at + i, static_cast<u8>(s[i]));
        (void)memory_.write_u8(at + s.size(), 0);
        next_ += s.size() + 16;
        return at;
    }
    GuestAddr name_arg(const std::string& hexname) { return hexname == "(null)" ? 0 : put_w(unhex(hexname)); }
    GuestAddr buf(usize bytes = 8192, u8 fill = 0xcc) {
        const GuestAddr at = next_;
        for (usize i = 0; i < bytes; ++i) (void)memory_.write_u8(at + i, fill);
        next_ += bytes + 16;
        return at;
    }
    std::vector<u8> bytes(GuestAddr p, usize n) {
        std::vector<u8> v;
        for (usize i = 0; i < n; ++i) v.push_back(static_cast<u8>(memory_.read_u8(p + i).value_or(0)));
        return v;
    }
    std::u16string units(GuestAddr p, usize n) {
        std::u16string v;
        for (usize i = 0; i < n; ++i) v.push_back(static_cast<char16_t>(memory_.read_u16(p + i * 2).value_or(0)));
        return v;
    }
    void reset() { next_ = kData + 0x100; }

    /// LCMapStringEx(LCMAP_SORTKEY | flags) through the export.
    std::pair<u32, std::vector<u8>> key(const std::u16string& loc, u32 flags, const std::u16string& s, i32 n) {
        reset();
        const GuestAddr name = put_w(loc), src = put_w(s), dst = buf(4096);
        const u32 r = call("LCMapStringEx", {name, 0x400u | flags, src, static_cast<u64>(static_cast<i64>(n)), dst,
                                             4096, 0, 0, 0});
        return {r, r ? bytes(dst, r) : std::vector<u8>{}};
    }

    std::unique_ptr<LocaleStringManager> mgr_;
    GuestMemory memory_;
    DllExports exports_;
    GuestAddr next_ = kData + 0x100;
};

INSTANTIATE_TEST_SUITE_P(Bitness, NlsSortTest, ::testing::Values(true, false),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

namespace {

struct Probe1 {
    std::map<u32, std::u16string> locales;  // LOC index -> name
    std::map<u32, std::u16string> strs;
    std::vector<u32> pair;
    std::map<u32, u32> flags;
};

const Probe1& probe1() {
    static const Probe1 p = [] {
        Probe1 r;
        for (const auto& l : probe("nls_sort_probe.expected")) {
            if (l[0] == "LOC") r.locales[hx(l[1])] = unhex(l[2]);
            else if (l[0] == "STR") r.strs[hx(l[1])] = unhex(l[2]);
            else if (l[0] == "FLAG") r.flags[hx(l[1])] = hx(l[2]);
            else if (l[0] == "PAIR") {
                for (usize i = 1; i < l.size(); ++i) r.pair.push_back(hx(l[i]));
            }
        }
        return r;
    }();
    return p;
}

}  // namespace

// ---------------------------------------------------------------------------
// CompareStringEx: every measured result (behaviour; order from CLDR)
// ---------------------------------------------------------------------------

TEST_P(NlsSortTest, CompareStringExMatrixMatchesWindows) {
    const Probe1& p = probe1();
    usize checked = 0;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] == "CMPERR") {
            // A refused flag set fails every pair with the same error.
            reset();
            const u32 f = p.flags.at(hx(l[2]));
            const u32 r = call("CompareStringEx", {put_w(p.locales.at(hx(l[1]))), f, put_w(u"a"), ~0ull, put_w(u"b"),
                                                   ~0ull, 0, 0, 0});
            EXPECT_EQ(r, 0u);
            EXPECT_EQ(get_last_error(), hx(l[3])) << "flags " << xs(f);
            continue;
        }
        if (l[0] != "CMP") continue;
        const u32 L = hx(l[1]), F = hx(l[2]), I = hx(l[3]);
        const u32 f = p.flags.at(F);
        const std::string& row = l[4];
        for (usize j = 0; j < row.size(); ++j) {
            const u32 want = static_cast<u32>(row[j] - '0');
            if (want == 0) continue;  // CMPERR rows
            reset();
            const u32 got = call("CompareStringEx", {put_w(p.locales.at(L)), f, put_w(p.strs.at(I)), ~0ull,
                                                     put_w(p.strs.at(p.pair[j])), ~0ull, 0, 0, 0});
            const u32 a = std::min(I, p.pair[j]), b = std::max(I, p.pair[j]);
            const std::string k = "CMP " + xs(L) + " " + xs(a) + " " + xs(b) + " " + xs(f);
            ++checked;
            if (got == want) {
                differences().matched(k);
                continue;
            }
            EXPECT_TRUE(differences().allowed(k, std::to_string(want), std::to_string(got)))
                << k << " Windows " << want << " Vitreo " << got;
        }
    }
    EXPECT_GT(checked, 150000u);
    EXPECT_TRUE(differences().stale("CMP").empty()) << differences().stale("CMP").front();
}

TEST_P(NlsSortTest, SortKeyMemcmpOrderIsCompareStringExOrder) {
    // LCMapStringEx keys compare with memcmp exactly as CompareStringEx does
    // (Windows' own keys do: nls_sort_probe KEY vs CMP rows agree).
    const Probe1& p = probe1();
    for (u32 L : {0u, 2u, 3u, 5u, 6u, 9u}) {
        for (const auto& [F, f] : p.flags) {
            if (f == 0x80000000u || f == 0x11u) continue;
            for (u32 a : p.pair) {
                for (u32 b : p.pair) {
                    const auto ka = key(p.locales.at(L), f, p.strs.at(a), -1);
                    const auto kb = key(p.locales.at(L), f, p.strs.at(b), -1);
                    reset();
                    const u32 c = call("CompareStringEx", {put_w(p.locales.at(L)), f, put_w(p.strs.at(a)), ~0ull,
                                                           put_w(p.strs.at(b)), ~0ull, 0, 0, 0});
                    if (ka.first == 0 || kb.first == 0) continue;  // the empty string has no key
                    const int m = std::memcmp(ka.second.data(), kb.second.data(),
                                              std::min(ka.second.size(), kb.second.size()));
                    const u32 want = m < 0 ? 1 : m > 0 ? 3 : ka.second.size() < kb.second.size() ? 1
                                   : ka.second.size() > kb.second.size() ? 3 : 2;
                    ASSERT_EQ(c, want) << xs(L) << " " << xs(f) << " " << xs(a) << " " << xs(b);
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// LCMAP_SORTKEY layout
// ---------------------------------------------------------------------------

TEST_P(NlsSortTest, SortKeyLayoutMatchesWindows) {
    const Probe1& p = probe1();
    usize checked = 0;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] != "KEY") continue;
        const u32 L = hx(l[1]), f = p.flags.at(hx(l[2])), S = hx(l[3]);
        const u32 want_ret = hx(l[4]), want_err = hx(l[5]);
        const std::u16string& s = p.strs.at(S);
        const auto [ret, got] = key(p.locales.at(L), f, s, static_cast<i32>(s.size()));
        if (want_ret == 0) {
            EXPECT_EQ(ret, 0u) << xs(L) << " " << xs(f) << " " << xs(S);
            EXPECT_EQ(get_last_error(), want_err) << xs(L) << " " << xs(f) << " " << xs(S);
            continue;
        }
        ASSERT_NE(ret, 0u) << xs(L) << " " << xs(f) << " " << xs(S) << " err " << get_last_error();
        ++checked;
        const auto w = sections(unhex_bytes(l[6]));
        const auto v = sections(got);
        ASSERT_EQ(got.back(), 0u);
        // Far-East and special sections: exact (positions, kana weights).
        EXPECT_EQ(hex_bytes(v[3]), hex_bytes(w[3])) << "Far-East " << xs(L) << " " << xs(f) << " " << xs(S);
        ASSERT_EQ(v[4].size(), w[4].size()) << "special " << xs(L) << " " << xs(f) << " " << xs(S);
        for (usize i = 0; i + 3 < w[4].size(); i += 4) {
            EXPECT_EQ(v[4][i], w[4][i]);
            EXPECT_EQ(v[4][i + 1], w[4][i + 1]) << "special position " << xs(L) << " " << xs(f) << " " << xs(S);
        }
        // Case/width bytes and the diacritic shape (where a byte is "none"):
        // exact unless the character's CLDR weights differ in kind.
        const std::string base = xs(L) + " " + xs(S) + " " + xs(f);
        const std::string kc = "KEYCASE " + base, kd = "KEYDIA " + base;
        if (v[2] == w[2]) differences().matched(kc);
        else EXPECT_TRUE(differences().allowed(kc, hex_bytes(w[2]), hex_bytes(v[2]))) << kc;
        if (diacritic_shape(v[1]) == diacritic_shape(w[1])) differences().matched(kd);
        else EXPECT_TRUE(differences().allowed(kd, hex_bytes(w[1]), hex_bytes(v[1]))) << kd;
    }
    EXPECT_GT(checked, 7000u);
    EXPECT_TRUE(differences().stale("KEYCASE").empty()) << differences().stale("KEYCASE").front();
    EXPECT_TRUE(differences().stale("KEYDIA").empty()) << differences().stale("KEYDIA").front();
}

TEST_P(NlsSortTest, SortKeyBufferAndArgumentRules) {
    // nls_sort_probe KEYERR rows (en-US, LCMAP_SORTKEY | flags).
    struct Case {
        const char* label;
        u32 flags;
        const char16_t* s;
        i32 n;
        i32 cch;
        bool null_dest;
        bool null_src;
    };
    const Case cases[] = {
        {"cch0_size", 0, u"abc", 3, 0, true, false},        {"cch1", 0, u"abc", 3, 1, false, false},
        {"cch_exact", 0, u"abc", 3, 13, false, false},      {"cch_exactm1", 0, u"abc", 3, 12, false, false},
        {"src_m1", 0, u"abc", -1, 4096, false, false},      {"src_0", 0, u"abc", 0, 4096, false, false},
        {"nullsrc", 0, nullptr, 3, 4096, false, true},      {"nulldest_cch10", 0, u"abc", 3, 10, true, false},
        {"sortkey|upper", 0x200, u"abc", 3, 4096, false, false}, {"sortkey|lower", 0x100, u"abc", 3, 4096, false, false},
        {"sortkey|hash", 0x40000, u"abc", 3, 4096, false, false}, {"sortkey|byterev", 0x800, u"abc", 3, 4096, false, false},
        {"sortkey|hiragana", 0x100000, u"abc", 3, 4096, false, false},
        {"sortkey|halfwidth", 0x400000, u"abc", 3, 4096, false, false},
        {"sortkey|ling_casing", 0x1000000, u"abc", 3, 4096, false, false},
        {"sortkey|usecpacp", 0x40000000, u"abc", 3, 4096, false, false},
        {"sortkey|nouo", 0x80000000, u"abc", 3, 4096, false, false},
        {"sortkey|0x40000000", 0x40000000, u"abc", 3, 4096, false, false},
        {"embedded_nul", 0, u"a\0b", 3, 4096, false, false}, {"embedded_nul_m1", 0, u"a\0b", -1, 4096, false, false},
        {"long_ab", 0, u"abababababababababababababababababababab", -1, 4096, false, false},
    };
    std::map<std::string, std::vector<std::string>> want;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] == "KEYERR") want[l[1]] = l;
    }
    for (const Case& c : cases) {
        reset();
        const std::u16string text = c.s ? std::u16string(c.s, c.n < 0 ? std::char_traits<char16_t>::length(c.s) : 3) : u"";
        const GuestAddr name = put_w(u"en-US");
        const GuestAddr src = c.null_src ? 0 : put_w(text);
        const GuestAddr dst = c.null_dest ? 0 : buf(4096);
        const u32 r = call("LCMapStringEx", {name, 0x400u | c.flags, src, static_cast<u64>(static_cast<i64>(c.n)), dst,
                                             static_cast<u64>(static_cast<i64>(c.cch)), 0, 0, 0});
        const auto& w = want.at(c.label);
        EXPECT_EQ(xs(r), w[2]) << c.label;
        EXPECT_EQ(xs(get_last_error()), w[3]) << c.label;
        if (std::string(c.label) == "sortkey|byterev") {
            // Byte pairs swapped; the odd terminator byte is not written.
            const auto plain = key(u"en-US", 0, u"abc", 3).second;
            reset();
            const GuestAddr n2 = put_w(u"en-US"), s2 = put_w(u"abc"), d2 = buf(64);
            ASSERT_EQ(call("LCMapStringEx", {n2, 0xc00u, s2, 3, d2, 4096, 0, 0, 0}), plain.size());
            const auto got = bytes(d2, plain.size());
            for (usize i = 0; i + 1 < plain.size(); i += 2) {
                EXPECT_EQ(got[i], plain[i + 1]);
                EXPECT_EQ(got[i + 1], plain[i]);
            }
            EXPECT_EQ(got.back(), 0xcc);
        }
    }
    // Reserved arguments, locale forms, the LCID and A exports.
    reset();
    const GuestAddr ver = buf(32, 0);
    (void)memory_.write_u32(ver, 32);
    EXPECT_EQ(call("LCMapStringEx", {put_w(u"en-US"), 0x400, put_w(u"abc"), 3, buf(4096), 4096, ver, 0, 0}), 0xbu);
    EXPECT_EQ(call("LCMapStringEx", {put_w(u"en-US"), 0x400, put_w(u"abc"), 3, buf(4096), 4096, 0, 1, 0}), 0xbu);
    EXPECT_EQ(call("LCMapStringEx", {put_w(u"en-US"), 0x400, put_w(u"abc"), 3, buf(4096), 4096, 0, 0, 1}), 0u);
    EXPECT_EQ(get_last_error(), 0x57u);
    EXPECT_EQ(call("LCMapStringEx", {put_w(u"xx"), 0x400, put_w(u"abc"), 3, buf(4096), 4096, 0, 0, 0}), 0xbu);
    EXPECT_EQ(call("LCMapStringEx", {0, 0x400, put_w(u"abc"), 3, buf(4096), 4096, 0, 0, 0}), 0xbu);
    EXPECT_EQ(call("LCMapStringA", {0x409, 0x400, put_a("abc"), 3, buf(64), 64}), 0xbu);
    EXPECT_EQ(call("LCMapStringA", {0x409, 0x400, put_a("abc"), ~0ull, 0, 0}), 0xbu);  // LCID lcma_key_m1_size
    // The A and W sort keys are the same bytes.
    const GuestAddr ad = buf(64);
    ASSERT_EQ(call("LCMapStringA", {0x409, 0x400, put_a("a-b"), 3, ad, 64}), 0xdu);  // LCID lcma_key_ahb
    EXPECT_EQ(bytes(ad, 13), key(u"en-US", 0, u"a-b", 3).second);
}

TEST_P(NlsSortTest, SortKeySpecialAndNumberLayout) {
    // Word sort: a hyphen or apostrophe leaves the primary and is recorded
    // as <0xFFFF - units before it> <code> <tail> (KEY 0 0 b: fffd8212).
    const auto co_op = sections(key(u"en-US", 0, u"co-op", 5).second);
    ASSERT_EQ(co_op[4].size(), 4u);
    EXPECT_EQ(co_op[4][0], 0xffu);
    EXPECT_EQ(co_op[4][1], 0xfdu);
    EXPECT_EQ(co_op[4][3], 0x12u);
    EXPECT_EQ(co_op[0], sections(key(u"en-US", 0, u"coop", 4).second)[0]);
    // SORT_STRINGSORT keeps it in the primary; NORM_IGNORESYMBOLS drops it.
    EXPECT_TRUE(sections(key(u"en-US", 0x1000, u"co-op", 5).second)[4].empty());
    EXPECT_EQ(key(u"en-US", 4, u"co-op", 5).second, key(u"en-US", 4, u"coop", 4).second);
    // SORT_DIGITSASNUMBERS: one unit per number with a tie byte 0xFE - leading
    // zeros (KEY rows for "1" / "01" in nls_sort_probe2 VKEY 8).
    const auto one = sections(key(u"en-US", 8, u"1", 1).second)[0];
    const auto zero_one = sections(key(u"en-US", 8, u"01", 2).second)[0];
    ASSERT_GE(one.size(), 2u);
    EXPECT_EQ(one[one.size() - 2], 0xfeu);
    EXPECT_EQ(zero_one[zero_one.size() - 2], 0xfdu);
    reset();
    EXPECT_EQ(call("CompareStringEx", {put_w(u"en-US"), 8, put_w(u"2"), ~0ull, put_w(u"10"), ~0ull, 0, 0, 0}), 1u);
    EXPECT_EQ(call("CompareStringEx", {put_w(u"en-US"), 0, put_w(u"2"), ~0ull, put_w(u"10"), ~0ull, 0, 0, 0}), 3u);
}

// ---------------------------------------------------------------------------
// Compare argument and flag rules
// ---------------------------------------------------------------------------

TEST_P(NlsSortTest, CompareArgumentRulesMatchWindows) {
    std::map<std::string, std::vector<std::string>> want;
    std::vector<std::vector<std::string>> flag_rows;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] != "CMPX") continue;
        if (l[1] == "flag") flag_rows.push_back(l);
        else want[l[1]] = l;
    }
    auto check = [&](const char* label, u32 r) {
        const auto& w = want.at(label);
        EXPECT_EQ(xs(r), w[2]) << label;
        EXPECT_EQ(xs(get_last_error()), w[3]) << label;
    };
    reset();
    const GuestAddr en = put_w(u"en-US");
    const GuestAddr ver = buf(32, 0);
    (void)memory_.write_u32(ver, 32);
    check("null1", call("CompareStringEx", {en, 0, 0, 1, put_w(u"a"), 1, 0, 0, 0}));
    check("cch-2", call("CompareStringEx", {en, 0, put_w(u"a"), static_cast<u64>(-2), put_w(u"a"), 1, 0, 0, 0}));
    check("both0", call("CompareStringEx", {en, 0, put_w(u"a"), 0, put_w(u""), 0, 0, 0, 0}));
    const GuestAddr nul1 = put_w(std::u16string(u"a\0b", 3)), nul2 = put_w(std::u16string(u"a\0c", 3));
    check("embedded_nul", call("CompareStringEx", {en, 0, nul1, 3, nul2, 3, 0, 0, 0}));
    check("version_nonnull", call("CompareStringEx", {en, 0, put_w(u"abc"), 3, put_w(u"abc"), 3, ver, 0, 0}));
    check("reserved_nonnull", call("CompareStringEx", {en, 0, put_w(u"abc"), 3, put_w(u"abc"), 3, 0, 1, 0}));
    check("sorthandle_1", call("CompareStringEx", {en, 0, put_w(u"abc"), 3, put_w(u"abc"), 3, 0, 0, 1}));
    check("loc_xx", call("CompareStringEx", {put_w(u"xx"), 0, put_w(u"abc"), 3, put_w(u"abd"), 3, 0, 0, 0}));
    for (const auto& l : flag_rows) {
        reset();
        const u32 r = call("CompareStringEx", {put_w(u"en-US"), hx(l[2]), put_w(u"abc"), 3, put_w(u"ABD"), 3, 0, 0, 0});
        EXPECT_EQ(xs(r), l[3]) << "flag " << l[2];
        EXPECT_EQ(xs(get_last_error()), l[4]) << "flag " << l[2];
    }
    // CompareStringW / CompareStringA flag matrix (nls_sort_probe2 CMPWBIT / CMPABIT).
    for (const auto& l : probe("nls_sort_probe2.expected")) {
        if (l[0] != "CMPWBIT" && l[0] != "CMPABIT") continue;
        reset();
        const bool w = l[0] == "CMPWBIT";
        const u32 r = w ? call("CompareStringW", {0x409, hx(l[1]), put_w(u"abc"), 3, put_w(u"ABD"), 3})
                        : call("CompareStringA", {0x409, hx(l[1]), put_a("abc"), 3, put_a("ABD"), 3});
        EXPECT_EQ(xs(r), l[2]) << l[0] << " " << l[1];
        EXPECT_EQ(xs(get_last_error()), l[3]) << l[0] << " " << l[1];
    }
}

TEST_P(NlsSortTest, LcidFormsMatchWindows) {
    // nls_sort_probe2 LCID rows: CompareStringW/A, LCMapStringW sort keys and
    // linguistic casing, FindNLSString over sort-qualified and default LCIDs.
    const NlsSort* any = nls_lcid_sort(0x409);
    ASSERT_NE(any, nullptr);
    for (const auto& l : probe("nls_sort_probe2.expected")) {
        if (l[0] != "LCID") continue;
        reset();
        const std::string& what = l[1];
        const u32 lcid = hx(l[2]);
        u32 r = 0;
        if (what == "cmpw_auml_z") r = call("CompareStringW", {lcid, 0, put_w(u"ä"), 1, put_w(u"z"), 1});
        else if (what == "cmpa_auml_z") {
            const GuestAddr a = put_a("\xe4"), z = put_a("z");
            r = call("CompareStringA", {lcid, 0, a, 1, z, 1});
            const u32 err = get_last_error();
            std::u16string conv;
            (void)run({a}, [&](Marshaler& m) {
                if (const auto loc = nls_resolve_lcid(lcid)) conv = nls_read_a(m, a, 1, nls_a_code_page(*loc, 0)).value_or(u"!");
            });
            set_last_error(err);
            EXPECT_EQ(xs(r), l[3]) << what << " " << l[2] << " converted " << hexw(conv);
            EXPECT_EQ(xs(get_last_error()), l[4]) << what << " " << l[2];
            continue;
        }
        else if (what == "keyw_auml" || what == "upperling_i") {
            const NlsSort* s = nls_lcid_sort(lcid);
            const bool k = what == "keyw_auml";
            const GuestAddr src = put_w(k ? u"ä" : u"i"), dst = buf(128);
            r = static_cast<u32>(run({lcid, k ? 0x400u : 0x1000200u, src, 1, dst, k ? 64u : 16u}, [&](Marshaler& m) {
                if (!s) {
                    set_last_error(0x57);
                    m.set_return(0);
                    return;
                }
                m.set_return(static_cast<u64>(lcmap_wide(m, *s, m.arg32(1), m.arg_ptr(2), static_cast<i32>(m.arg32(3)),
                                                         m.arg_ptr(4), static_cast<i32>(m.arg32(5)))));
            }));
            if (!k && r) {
                EXPECT_EQ(hexw(units(dst, r)), l[5]) << what << " " << l[2];
            }
            if (k && r) {
                // Same layout class as Windows: a key exists exactly when Windows has one.
                EXPECT_GT(r, 0u);
            }
            EXPECT_EQ(r != 0, hx(l[3]) != 0) << what << " " << l[2];
            EXPECT_EQ(xs(get_last_error()), l[4]) << what << " " << l[2];
            continue;
        } else if (what == "findnls") {
            const GuestAddr found = buf(4, 0xf9);
            (void)memory_.write_u32(found, 0xfffffff9u);
            r = call("FindNLSString", {lcid, 0x400002, put_w(u"xxäxx"), 5, put_w(u"ae"), 2, found});
            EXPECT_EQ(xs(static_cast<u32>(memory_.read_u32(found).value_or(0))), l[5]) << what << " " << l[2];
        } else if (what == "cmpa_m1") {
            r = call("CompareStringA", {0x409, 0, put_a("abc"), ~0ull, put_a("abd"), ~0ull});
        } else if (what == "cmpa_null") {
            r = call("CompareStringA", {0x409, 0, 0, 1, put_a("a"), 1});
        } else if (what == "cmpa_nul") {
            const GuestAddr a = put_a(std::string("a\0b", 3)), b = put_a(std::string("a\0c", 3));
            r = call("CompareStringA", {0x409, 0, a, 3, b, 3});
        } else if (what == "cmpw_m2") {
            r = call("CompareStringW", {0x409, 0, put_w(u"a"), static_cast<u64>(-2), put_w(u"a"), 1});
        } else if (what == "lcma_m1_size") {
            r = call("LCMapStringA", {0x409, 0x200, put_a("abc"), ~0ull, 0, 0});
        } else if (what == "lcma_key_m1_size") {
            r = call("LCMapStringA", {0x409, 0x400, put_a("abc"), ~0ull, 0, 0});
        } else if (what == "lcma_key_ahb") {
            r = call("LCMapStringA", {0x409, 0x400, put_a("a-b"), 3, buf(64), 64});
        } else if (what == "lcma_upper_short") {
            r = call("LCMapStringA", {0x409, 0x200, put_a("abc"), 3, buf(64), 2});
        } else {
            ADD_FAILURE() << "unknown LCID row " << what;
            continue;
        }
        EXPECT_EQ(xs(r), l[3]) << what << " " << l[2];
        EXPECT_EQ(xs(get_last_error()), l[4]) << what << " " << l[2];
    }
}

// ---------------------------------------------------------------------------
// LCMAP_SORTHANDLE
// ---------------------------------------------------------------------------

TEST_P(NlsSortTest, SortHandleRulesMatchWindows) {
    const std::string file = is64() ? "nls_sort_probe.expected" : "nls_sort_probe.x86.expected";
    const u32 ptr = is64() ? 8 : 4;
    std::map<std::string, u64> handles;
    for (const auto& l : probe(file)) {
        if (l[0] != "HANDLE" || l.size() < 3 || l[1] == "equal" || l[1] == "ptrsize") continue;
        const std::string& who = l[1];
        reset();
        const GuestAddr name = name_arg(who);
        const GuestAddr dst = buf(32);
        u32 r = 0;
        if (l[2] == "nullsrc") {
            const u32 cch = hx(l[3].substr(4));
            r = call("LCMapStringEx", {name, 0x20000000, 0, 0, cch ? dst : 0, cch, 0, 0, 0});
            const bool ok = hx(l[4]) != 0;
            EXPECT_EQ(r != 0, ok) << who << " " << l[3];
            EXPECT_EQ(xs(get_last_error()), l[5]) << who << " " << l[3];
            if (ok) {
                EXPECT_EQ(cch, ptr);
                const u64 h = ptr == 8 ? memory_.read_u64(dst).value_or(0) : memory_.read_u32(dst).value_or(0);
                EXPECT_EQ(h & 0xffffffffu, r) << "the handle is returned and written";
                EXPECT_EQ(bytes(dst + ptr, 8), std::vector<u8>(8, 0xcc)) << "only sizeof(LPARAM) bytes written";
                handles[who] = h;
            }
        } else if (l[2] == "src=x" || l[2] == "|ignorecase" || l[2] == "|lowercase") {
            const u32 flags = 0x20000000u | (l[2] == "|ignorecase" ? 1u : l[2] == "|lowercase" ? 0x100u : 0u);
            const GuestAddr src = l[2] == "src=x" ? put_w(u"x") : 0;
            r = call("LCMapStringEx", {name, flags, src, src ? 1u : 0u, dst, 8, 0, 0, 0});
            EXPECT_EQ(xs(r), l[4]) << who << " " << l[2];
            EXPECT_EQ(xs(get_last_error()), l[5]) << who << " " << l[2];
        } else if (l[2].rfind("repeat_same", 0) == 0) {
            u64 again = 0;
            const GuestAddr d2 = buf(8, 0);
            (void)call("LCMapStringEx", {name, 0x20000000, 0, 0, d2, ptr, 0, 0, 0});
            again = ptr == 8 ? memory_.read_u64(d2).value_or(0) : memory_.read_u32(d2).value_or(0);
            EXPECT_EQ(again, handles[who]) << who;
            // The invariant locale's handle is Windows' 0x4001; every other
            // handle is a name-cache token (gen << 16) | slot, slot 1..0x7f.
            if (who == "\"\"") EXPECT_EQ(again, 0x4001u);
            else {
                EXPECT_GE(again >> 16, 1u);
                EXPECT_GE(again & 0xffff, 1u);
                EXPECT_LE(again & 0xffff, 0x7fu);
            }
        }
    }
    ASSERT_EQ(handles.size(), 7u);
    // en-US and NULL (the user default en-US) are the same sort (HANDLE equal).
    EXPECT_EQ(handles["0065006e002d00550053"], handles["(null)"]);
    EXPECT_NE(handles["0065006e002d00550053"], handles["00730076002d00530045"]);

    // HCMP / HMAP / HFIND: a handle selects the sort only with a NULL locale;
    // with a locale it fails ERROR_INVALID_PARAMETER.
    for (const auto& l : probe(file)) {
        if (l[0] == "HCMP" && l[1].rfind("handle=", 0) == 0 && l[1] != "handle=0" && l.size() == 6) {
            const std::string who = l[1].substr(7), loc = l[2].substr(4);
            const u64 h = handles.at(who);
            const std::pair<const char16_t*, const char16_t*> pairs[3] = {{u"ä", u"z"}, {u"ä", u"ae"}, {u"I", u"ı"}};
            const u32 fl[3] = {0, 2, 0x10};
            for (int k = 0; k < 3; ++k) {
                reset();
                const GuestAddr n = name_arg(loc);
                const u32 r = call("CompareStringEx", {n, fl[k], put_w(pairs[k].first), std::char_traits<char16_t>::length(pairs[k].first),
                                                       put_w(pairs[k].second), std::char_traits<char16_t>::length(pairs[k].second), 0, 0, h});
                const std::string& field = l[3 + k];
                const std::string want = field.substr(field.find('=') + 1);
                const std::string key = "HCMP " + who + " " + loc + " " + std::to_string(k);
                const std::string got = xs(r) + "/" + xs(get_last_error());
                if (got == want) differences().matched(key);
                else EXPECT_TRUE(differences().allowed(key, want, got)) << key << " Windows " << want << " Vitreo " << got;
            }
        }
        if (l[0] == "HMAP") {
            const std::string who = l[1].substr(7);
            const u64 h = handles.at(who);
            reset();
            const bool null_loc = l[2].find("null") != std::string::npos;
            const GuestAddr n = null_loc ? 0 : put_w(u"en-US");
            const bool is_key = l[2].rfind("key", 0) == 0;
            const GuestAddr src = put_w(is_key ? u"ä" : u"i"), dst = buf(4096);
            const u32 r = call("LCMapStringEx", {n, is_key ? 0x400u : 0x1000200u, src, 1, dst, is_key ? 4096u : 16u, 0, 0, h});
            EXPECT_EQ(r != 0, hx(l[3]) != 0) << l[1] << " " << l[2];
            EXPECT_EQ(xs(get_last_error()), l[4]) << l[1] << " " << l[2];
            if (r && !is_key) {
                EXPECT_EQ(hexw(units(dst, r)), l[5]) << l[1] << " " << l[2];
            }
            if (r && is_key) {
                // The handle's sort: sv ä has its own letter (no diacritic),
                // phonebook ä is a + e, the others ä with a diacritic.
                const auto w = sections(unhex_bytes(l[5])), v = sections(bytes(dst, r));
                const std::string k = "HMAPDIA " + who;
                if (w[1].empty() == v[1].empty()) differences().matched(k);
                else EXPECT_TRUE(differences().allowed(k, hex_bytes(w[1]), hex_bytes(v[1]))) << k;
            }
        }
        if (l[0] == "HFIND") {
            const std::string who = l[1].substr(7);
            const u64 h = handles.at(who);
            reset();
            const bool null_loc = l[2] == "loc=null";
            const GuestAddr found = buf(4);
            (void)memory_.write_u32(found, 0xfffffff9u);
            const u32 r = call("FindNLSStringEx", {null_loc ? 0 : put_w(u"en-US"), null_loc ? 0x400002u : 0x400000u,
                                                   put_w(u"xxäxx"), 5, put_w(u"ae"), 2, found, 0, 0, h});
            const usize base = null_loc ? 4 : 3;
            const std::string got = xs(r) + "/" + xs(get_last_error()) + "/" + xs(memory_.read_u32(found).value_or(0));
            const std::string want = l[base] + "/" + l[base + 1] + "/" + l[base + 2];
            EXPECT_EQ(got, want) << l[1] << " " << l[2];
        }
        if (l[0] == "HCMP" && l[1] == "bogus_handle_nullloc") {
            const u32 v = hx(l[2]);
            reset();
            const u32 r = call("CompareStringEx", {0, 0, put_w(u"a"), 1, put_w(u"b"), 1, 0, 0, v});
            const std::string key = "HBOGUS " + l[2];
            const std::string got = xs(r) + "/" + xs(get_last_error()), want = l[3] + "/" + l[4];
            if (got == want) differences().matched(key);
            else EXPECT_TRUE(differences().allowed(key, want, got)) << key;
        }
        if (l[0] == "HCMP" && l[1] == "garbage_handle") {
            reset();
            EXPECT_EQ(call("CompareStringEx", {put_w(u"en-US"), 0, put_w(u"a"), 1, put_w(u"b"), 1, 0, 0, 0x12345678}), 0u);
            EXPECT_EQ(get_last_error(), 0x57u);
        }
    }
    // Every sort of every listed locale has a handle that selects it, and
    // LOCALE_NAME_SYSTEM_DEFAULT has none (nls_sort_probe2 SH).
    for (const auto& l : probe("nls_sort_probe2.expected")) {
        if (l[0] != "SH") continue;
        reset();
        const GuestAddr dst = buf(8, 0);
        const u32 r = call("LCMapStringEx", {name_arg(l[1]), 0x20000000, 0, 0, dst, ptr, 0, 0, 0});
        EXPECT_EQ(r != 0, hx(l[3]) != 0) << l[1];
        EXPECT_EQ(xs(get_last_error()), l[4]) << l[1];
        if (r) EXPECT_NE(nls_sort_from_handle(r), nullptr) << l[1];
    }
    for (const auto& l : probe("nls_sort_probe2.expected")) {
        if (l[0] != "SHBOGUS") continue;
        reset();
        const u32 r = call("CompareStringEx", {0, 0, put_w(u"ä"), 1, put_w(u"z"), 1, 0, 0, hx(l[1])});
        const std::string key = "HBOGUS " + l[1];
        const std::string got = xs(r != 0) + "/" + xs(get_last_error()), want = xs(hx(l[2]) != 0) + "/" + l[3];
        if (hx(l[2]) != 0 && r != 0) continue;  // a value both accept
        if (got == want) differences().matched(key);
        else EXPECT_TRUE(differences().allowed(key, want, got)) << key;
    }
    EXPECT_TRUE(differences().stale("HCMP").empty()) << differences().stale("HCMP").front();
}

// ---------------------------------------------------------------------------
// Mappings
// ---------------------------------------------------------------------------

TEST_P(NlsSortTest, MappingsMatchWindows) {
    std::map<u32, std::u16string> locs, strs;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] == "MAPLOC") locs[hx(l[1])] = unhex(l[2]);
        if (l[0] == "MAPSTR") strs[hx(l[1])] = unhex(l[2]);
    }
    usize checked = 0;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] != "MAP") continue;
        const u32 L = hx(l[1]), f = hx(l[2]), S = hx(l[3]);
        reset();
        const std::u16string& s = strs.at(S);
        const GuestAddr dst = buf(2048);
        const u32 r = call("LCMapStringEx", {put_w(locs.at(L)), f, put_w(s), s.size(), dst, 1024, 0, 0, 0});
        const std::string got = xs(r) + " " + xs(get_last_error()) + " " +
                                ((f & 0x40000) ? (r ? hex_bytes(bytes(dst, 8)) : "-") : hexw(units(dst, r)));
        const std::string want = l[4] + " " + l[5] + " " + l[6];
        const std::string key = "MAP " + xs(L) + " " + xs(f) + " " + xs(S);
        ++checked;
        if (got == want) differences().matched(key);
        else EXPECT_TRUE(differences().allowed(key, want, got)) << key << " Windows " << want << " Vitreo " << got;
    }
    EXPECT_GT(checked, 7000u);
    EXPECT_TRUE(differences().stale("MAP").empty()) << differences().stale("MAP").front();
}

TEST_P(NlsSortTest, MappingBufferRulesMatchWindows) {
    struct Case {
        const char* label;
        u32 flags;
        const char16_t* s;
        i32 n;
        i32 cch;
        int mode;  // 0 dest buffer, 1 NULL dest, 2 in place
    };
    const Case cases[] = {
        {"upper_cch0_size", 0x200, u"abc", 3, 0, 1},       {"upper_cch2_short", 0x200, u"abc", 3, 2, 0},
        {"upper_cch3_exact", 0x200, u"abc", 3, 3, 0},      {"upper_m1_cch3", 0x200, u"abc", -1, 3, 0},
        {"upper_m1_cch4", 0x200, u"abc", -1, 4, 0},        {"upper_src0", 0x200, u"abc", 0, 16, 0},
        {"upper_nullsrc", 0x200, nullptr, 3, 16, 0},       {"upper_nulldest_cch16", 0x200, u"abc", 3, 16, 1},
        {"upper_cch-1", 0x200, u"abc", 3, -1, 0},          {"upper_inplace", 0x200, nullptr, 3, 16, 2},
        {"sortkey_inplace", 0x400, nullptr, 3, 16, 2},     {"fullwidth_inplace", 0x800000, nullptr, 3, 16, 2},
        {"halfwidth_expand_size", 0x400000, u"パバ", 2, 0, 1},
        {"halfwidth_expand_cch2", 0x400000, u"パバ", 2, 2, 0},
        {"fullwidth_compose", 0x800000, u"ﾊﾟﾊﾞ", 4, 16, 0},
        {"upper_sharp_s", 0x200, u"ß", 1, 16, 0},     {"upper_ling_sharp_s", 0x1000200, u"ß", 1, 16, 0},
        {"title_ffi", 0x300, u"ﬃx", 2, 16, 0},       {"upper_ffi", 0x200, u"ﬃ", 1, 16, 0},
    };
    std::map<std::string, std::vector<std::string>> want;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] == "MAPERR") want[l[1]] = l;
    }
    for (const Case& c : cases) {
        reset();
        const GuestAddr name = put_w(u"en-US");
        GuestAddr src = 0, dst = 0;
        if (c.mode == 2) {
            src = dst = put_w(u"abc");
        } else {
            if (c.s) src = put_w(std::u16string(c.s, c.n < 0 ? std::char_traits<char16_t>::length(c.s) : static_cast<usize>(std::max(c.n, 3))));
            if (c.s && c.n > 0) src = put_w(std::u16string(c.s, static_cast<usize>(c.n)));
            if (c.mode == 0) dst = buf(128);
        }
        const u32 r = call("LCMapStringEx", {name, c.flags, src, static_cast<u64>(static_cast<i64>(c.n)), dst,
                                             static_cast<u64>(static_cast<i64>(c.cch)), 0, 0, 0});
        const auto& w = want.at(c.label);
        EXPECT_EQ(xs(r), w[2]) << c.label;
        EXPECT_EQ(xs(get_last_error()), w[3]) << c.label;
        std::string got;
        if (c.mode == 2) got = hexw(units(src, 3));
        else if (c.mode == 1) got = "null";
        else {
            const bool touched = memory_.read_u16(dst).value_or(0) != 0xcccc;
            got = r ? hexw(units(dst, r)) : (touched ? hexw(units(dst, 4)) : "-");
        }
        EXPECT_EQ(got, w[4]) << c.label;
    }
}

TEST_P(NlsSortTest, LcmapFlagMatrixMatchesWindows) {
    // nls_sort_probe2 MAPBIT (LCMapStringEx), LCMWBIT / LCMABIT (LCID forms),
    // nls_sort_probe3 HASHBIT (LCMAP_HASH with a 4-byte buffer).
    for (const auto& l : probe("nls_sort_probe2.expected")) {
        if (l[0] == "MAPBIT") {
            reset();
            const u32 f = hx(l[1]) | hx(l[2]);
            const u32 r = call("LCMapStringEx", {put_w(u"en-US"), f, put_w(u"aB"), 2, buf(4096), 2048, 0, 0, 0});
            EXPECT_EQ(xs(r), l[3]) << "MAPBIT " << l[1] << " " << l[2];
            EXPECT_EQ(xs(get_last_error()), l[4]) << "MAPBIT " << l[1] << " " << l[2];
        } else if (l[0] == "LCMWBIT") {
            reset();
            const NlsSort* s = nls_lcid_sort(0x409);
            const GuestAddr src = put_w(u"aB"), dst = buf(256);
            const u32 r = static_cast<u32>(run({0x409, 0x100u | hx(l[1]), src, 2, dst, 64}, [&](Marshaler& m) {
                m.set_return(static_cast<u64>(lcmap_wide(m, *s, m.arg32(1), m.arg_ptr(2), 2, m.arg_ptr(4), 64)));
            }));
            EXPECT_EQ(xs(r), l[2]) << "LCMWBIT " << l[1];
            EXPECT_EQ(xs(get_last_error()), l[3]) << "LCMWBIT " << l[1];
        } else if (l[0] == "LCMABIT") {
            reset();
            const u32 r = call("LCMapStringA", {0x409, 0x100u | hx(l[1]), put_a("aB"), 2, buf(64), 64});
            EXPECT_EQ(xs(r), l[2]) << "LCMABIT " << l[1];
            EXPECT_EQ(xs(get_last_error()), l[3]) << "LCMABIT " << l[1];
        }
    }
    for (const auto& l : probe("nls_sort_probe3.expected")) {
        if (l[0] != "HASHBIT") continue;
        reset();
        const GuestAddr dst = buf(16, 0);
        const u32 r = call("LCMapStringEx", {put_w(u"en-US"), 0x40000u | hx(l[1]), put_w(u"aB"), 2, dst, 4, 0, 0, 0});
        EXPECT_EQ(r != 0, hx(l[2]) != 0) << "HASHBIT " << l[1];
        EXPECT_EQ(xs(get_last_error()), l[3]) << "HASHBIT " << l[1];
        if (r) EXPECT_EQ(memory_.read_u32(dst).value_or(0), r) << "the hash is returned and written";
    }
}

TEST_P(NlsSortTest, HashFollowsSortKeyEquality) {
    // Windows' LCMAP_HASH: equal strings hash equal, the value is returned
    // and written to a buffer of exactly 4 bytes (HASH / HASHBUF / HASHCMP).
    const Probe1& p = probe1();
    auto hash = [&](const std::u16string& loc, u32 flags, const std::u16string& s, i32 n) -> std::pair<u32, u32> {
        reset();
        const GuestAddr dst = buf(16, 0);
        const u32 r = call("LCMapStringEx", {put_w(loc), 0x40000u | flags, put_w(s), static_cast<u64>(static_cast<i64>(n)), dst, 4, 0, 0, 0});
        return {r, get_last_error()};
    };
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] == "HASH") {
            const std::u16string& s = p.strs.at(hx(l[1]));
            const auto h = hash(u"en-US", 0, s, static_cast<i32>(s.size()));
            EXPECT_EQ(h.first != 0, hx(l[2]) != 0) << "HASH " << l[1];
            EXPECT_EQ(xs(h.second), l[3]) << "HASH " << l[1];
        } else if (l[0] == "HASHBUF") {
            reset();
            const u32 cch = hx(l[1].substr(4));
            const GuestAddr dst = buf(16);
            const u32 r = call("LCMapStringEx", {put_w(u"en-US"), 0x40000, put_w(u"abc"), 3, cch ? dst : 0, cch, 0, 0, 0});
            EXPECT_EQ(r != 0, hx(l[2]) != 0) << l[1];
            EXPECT_EQ(xs(get_last_error()), l[3]) << l[1];
            if (r) EXPECT_EQ(bytes(dst + 4, 8), std::vector<u8>(8, 0xcc));
        }
    }
    // Equal keys, equal hashes; a case difference changes the hash unless
    // NORM_IGNORECASE; the hash does not depend on the count form.
    const auto abc = hash(u"en-US", 0, u"abc", 3), abc_m1 = hash(u"en-US", 0, u"abc", -1);
    const auto ABC = hash(u"en-US", 0, u"ABC", 3), ABC_ic = hash(u"en-US", 1, u"ABC", 3), abc_ic = hash(u"en-US", 1, u"abc", 3);
    EXPECT_EQ(abc.first, abc_m1.first);
    EXPECT_NE(abc.first, ABC.first);
    EXPECT_EQ(ABC_ic.first, abc_ic.first);
    EXPECT_EQ(hash(u"en-US", 0, u"á", 2).first, hash(u"en-US", 0, u"á", 1).first);
    for (u32 a : p.pair) {
        for (u32 b : p.pair) {
            if (p.strs.at(a).empty() || p.strs.at(b).empty()) continue;
            const bool keys_equal = key(u"en-US", 0, p.strs.at(a), -1).second == key(u"en-US", 0, p.strs.at(b), -1).second;
            const bool hashes_equal = hash(u"en-US", 0, p.strs.at(a), -1).first == hash(u"en-US", 0, p.strs.at(b), -1).first;
            EXPECT_EQ(keys_equal, hashes_equal) << xs(a) << " " << xs(b);
        }
    }
}

// ---------------------------------------------------------------------------
// FindNLSStringEx
// ---------------------------------------------------------------------------

TEST_P(NlsSortTest, FindNlsStringExMatchesWindows) {
    std::map<u32, std::u16string> src, val;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] == "FINDSRC") src[hx(l[1])] = unhex(l[2]);
        if (l[0] == "FINDVAL") val[hx(l[1])] = unhex(l[2]);
    }
    const char16_t* locs[3] = {u"en-US", u"de-DE_phoneb", u"tr-TR"};
    // Rows absent from the file for a FIND_ flag other than FIND_FROMSTART
    // are plain not-found results (the probe folds them).
    std::set<std::string> listed;
    usize checked = 0;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] != "FIND") continue;
        listed.insert(l[1] + " " + l[2] + " " + l[3] + " " + l[4]);
    }
    const u32 ff[] = {0x400000, 0x800000, 0x100000, 0x200000, 0x400001, 0x800001, 0x100001, 0x200001, 0x400002,
                      0x400004, 0x400010, 0x430000, 0x8400001, 0};
    std::map<std::string, std::vector<std::string>> rows;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] == "FIND") rows[l[1] + " " + l[2] + " " + l[3] + " " + l[4]] = l;
    }
    for (u32 L = 0; L < 3; ++L) {
        for (u32 fi = 0; fi < std::size(ff); ++fi) {
            for (const auto& [si, s] : src) {
                for (const auto& [vi, v] : val) {
                    const std::string k = xs(L) + " " + xs(ff[fi]) + " " + xs(si) + " " + xs(vi);
                    std::string want = "ffffffff 0 fffffff9";
                    if (auto it = rows.find(k); it != rows.end()) want = it->second[5] + " " + it->second[6] + " " + it->second[7];
                    else if (fi == 0) continue;
                    reset();
                    const GuestAddr found = buf(4);
                    (void)memory_.write_u32(found, 0xfffffff9u);
                    const u32 r = call("FindNLSStringEx", {put_w(locs[L]), ff[fi], put_w(s), ~0ull, put_w(v), ~0ull, found, 0, 0, 0});
                    const std::string got = xs(r) + " " + xs(get_last_error()) + " " + xs(memory_.read_u32(found).value_or(0));
                    const std::string key = "FIND " + k;
                    ++checked;
                    if (got == want) differences().matched(key);
                    else EXPECT_TRUE(differences().allowed(key, want, got)) << key << " Windows " << want << " Vitreo " << got;
                }
            }
        }
    }
    EXPECT_GT(checked, 1400u);
    EXPECT_TRUE(differences().stale("FIND").empty()) << differences().stale("FIND").front();
}

TEST_P(NlsSortTest, FindNlsStringArgumentRulesMatchWindows) {
    struct Case {
        const char* label;
        u32 flags;
        const char16_t* s;
        i32 sn;
        const char16_t* v;
        i32 vn;
        bool null_found;
    };
    const Case cases[] = {
        {"two_find_flags", 0xc00000, u"abc", 3, u"b", 1, false},
        {"startswith|endswith", 0x300000, u"abc", 3, u"b", 1, false},
        {"null_src", 0x400000, nullptr, 3, u"b", 1, false},
        {"null_val", 0x400000, u"abc", 3, nullptr, 1, false},
        {"src_cch0", 0x400000, u"abc", 0, u"b", 1, false},
        {"val_cch0", 0x400000, u"abc", 3, u"b", 0, false},
        {"both_cch0", 0x400000, u"abc", 0, u"b", 0, false},
        {"src_cch-2", 0x400000, u"abc", -2, u"b", 1, false},
        {"null_found", 0x400000, u"abc", 3, u"b", 1, true},
        {"sortstringsort", 0x401000, u"abc", 3, u"b", 1, false},
        {"digitsasnumbers", 0x400008, u"a10", 3, u"10", 2, false},
        {"flag_80000000", 0x80400000, u"abc", 3, u"b", 1, false},
        {"flag_usecpacp", 0x40400000, u"abc", 3, u"b", 1, false},
        {"flag_nouo", 0x80400000, u"abc", 3, u"b", 1, false},
        {"flag_lcmap_lower", 0x400100, u"abc", 3, u"b", 1, false},
        {"val_longer", 0x400000, u"ab", 2, u"abc", 3, false},
        {"ignorable_only_val", 0x400000, u"abc", 3, u"́", 1, false},
        {"ignorable_val_ignsym", 0x400004, u"abc", 3, u"-", 1, false},
        {"fromend_ignorable_tail", 0x800000, u"ab-", 3, u"b", 1, false},
        {"endswith_ignorable_tail", 0x200000, u"ab́", 3, u"b", 1, false},
        {"endswith_ignsym_tail", 0x200004, u"ab-", 3, u"b", 1, false},
    };
    std::map<std::string, std::vector<std::string>> want;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] == "FINDERR") want[l[1]] = l;
    }
    for (const Case& c : cases) {
        reset();
        const GuestAddr s = c.s ? put_w(c.s) : 0, v = c.v ? put_w(c.v) : 0;
        const GuestAddr found = buf(4);
        (void)memory_.write_u32(found, 0xfffffff9u);
        const u32 r = call("FindNLSStringEx", {put_w(u"en-US"), c.flags, s, static_cast<u64>(static_cast<i64>(c.sn)), v,
                                               static_cast<u64>(static_cast<i64>(c.vn)), c.null_found ? 0 : found, 0, 0, 0});
        const auto& w = want.at(c.label);
        EXPECT_EQ(xs(r), w[2]) << c.label;
        EXPECT_EQ(xs(get_last_error()), w[3]) << c.label;
        EXPECT_EQ(xs(memory_.read_u32(found).value_or(0)), w[4]) << c.label;
    }
    reset();
    const GuestAddr found = buf(4);
    EXPECT_EQ(call("FindNLSStringEx", {put_w(u"en-US"), 0x400000, put_w(u"abc"), 3, put_w(u"b"), 1, found, 0, 1, 0}), 1u);
    EXPECT_EQ(call("FindNLSStringEx", {put_w(u"xx"), 0x400000, put_w(u"abc"), 3, put_w(u"b"), 1, found, 0, 0, 0}), 1u);
    EXPECT_EQ(call("FindNLSString", {0x409, 0x400000, put_w(u"abc"), 3, put_w(u"b"), 1, found}), 1u);
    // nls_sort_probe2 FINDBIT (with FIND_FROMSTART) and FINDBIT0 (alone).
    for (const auto& l : probe("nls_sort_probe2.expected")) {
        if (l[0] != "FINDBIT" && l[0] != "FINDBIT0") continue;
        reset();
        const u32 f = hx(l[1]) | (l[0] == "FINDBIT" ? 0x400000u : 0u);
        const u32 r = call("FindNLSStringEx", {put_w(u"en-US"), f, put_w(u"abc"), 3, put_w(u"b"), 1, buf(4), 0, 0, 0});
        EXPECT_EQ(xs(r), l[2]) << l[0] << " " << l[1];
        EXPECT_EQ(xs(get_last_error()), l[3]) << l[0] << " " << l[1];
    }
}

// ---------------------------------------------------------------------------
// IsNLSDefinedString and NLSVERSIONINFO
// ---------------------------------------------------------------------------

TEST_P(NlsSortTest, IsNlsDefinedStringMatchesWindows) {
    struct Case {
        const char* label;
        std::u16string s;
        i32 n;
    };
    const Case cases[] = {
        {"a", u"a", 1}, {"abc_m1", u"abc", -1}, {"U+0378", u"͸", 1}, {"lone_D800", u"\xd800", 1},
        {"lone_DC00", u"\xdc00", 1}, {"pair_D835DC9C", u"\xd835\xdc9c", 2}, {"reversed_pair", u"\xdc9c\xd835", 2},
        {"U+E000", u"", 1}, {"U+F8FF", u"", 1}, {"U+FFFF", u"￿", 1}, {"U+FFFE", u"￾", 1},
        {"U+FDD0", u"﷐", 1}, {"U+0000", std::u16string(1, u'\0'), 1}, {"U+0301", u"́", 1},
        {"U+2160", u"Ⅰ", 1}, {"U+0009", u"\t", 1}, {"U+001F", u"\x1f", 1}, {"U+00AD", u"­", 1},
        {"U+200B", u"​", 1}, {"U+FEFF", u"﻿", 1}, {"U+1F600", u"\xd83d\xde00", 2},
        {"U+E0001", u"\xdb40\xdc01", 2}, {"U+10FFFF", u"\xdbff\xdfff", 2}, {"U+F0000_pua", u"\xdb80\xdc00", 2},
        {"U+0870", u"ࡰ", 1}, {"U+1E900", u"\xd83a\xdd00", 2}, {"U+31350", u"\xd884\xdf50", 2},
        {"U+2FFFF", u"\xd87f\xdfff", 2}, {"U+9FFF", u"鿿", 1}, {"U+A7CB", u"Ɤ", 1}, {"empty_0", u"", 0},
        {"empty_m1", u"", -1}, {"a_lone_tail", u"a\xd800", 2}, {"cch_-2", u"a", -2},
    };
    std::map<std::string, std::vector<std::string>> want;
    for (const auto& l : probe("nls_sort_probe.expected")) {
        if (l[0] == "DEF") want[l[1] + (l[1] == "flags" ? " " + l[2] : "")] = l;
    }
    for (const Case& c : cases) {
        reset();
        const u32 r = call("IsNLSDefinedString", {1, 0, 0, put_w(c.s), static_cast<u64>(static_cast<i64>(c.n))});
        const auto& w = want.at(c.label);
        EXPECT_EQ(xs(r), w[3]) << c.label;
        EXPECT_EQ(xs(get_last_error()), w[4]) << c.label;
    }
    reset();
    const GuestAddr ver = buf(32, 0);
    (void)memory_.write_u32(ver, 32);
    (void)memory_.write_u32(ver + 4, 0x60502);
    (void)memory_.write_u32(ver + 8, 0x60502);
    EXPECT_EQ(call("IsNLSDefinedString", {1, 0, ver, put_w(u"a"), 1}), 1u);
    (void)memory_.write_u32(ver + 4, 0x10000);
    (void)memory_.write_u32(ver + 8, 0x10000);
    EXPECT_EQ(call("IsNLSDefinedString", {1, 0, ver, put_w(u"a"), 1}), 0u);
    EXPECT_EQ(get_last_error(), 0x57u);
    (void)memory_.write_u32(ver, 4);
    EXPECT_EQ(call("IsNLSDefinedString", {1, 0, ver, put_w(u"a"), 1}), 0u);
    EXPECT_EQ(get_last_error(), 0x7au);
    for (u32 f : {1u, 0x80000000u}) {
        EXPECT_EQ(call("IsNLSDefinedString", {1, f, 0, put_w(u"a"), 1}), 0u);
        EXPECT_EQ(get_last_error(), 0x3ecu);
    }
    EXPECT_EQ(call("IsNLSDefinedString", {0, 0, 0, put_w(u"a"), 1}), 0u);
    EXPECT_EQ(get_last_error(), 0x3ecu);
    EXPECT_EQ(call("IsNLSDefinedString", {2, 0, 0, put_w(u"a"), 1}), 0u);
    EXPECT_EQ(get_last_error(), 0x3ecu);
    EXPECT_EQ(call("IsNLSDefinedString", {1, 0, 0, 0, 1}), 0u);
    EXPECT_EQ(get_last_error(), 0x57u);
    // Every dwFlags bit is refused (DEFBIT); one code point per Unicode
    // version and per CJK block edge (DEFCP).
    for (const auto& l : probe("nls_sort_probe2.expected")) {
        if (l[0] != "DEFBIT" || hx(l[1]) == 0) continue;
        EXPECT_EQ(call("IsNLSDefinedString", {1, hx(l[1]), 0, put_w(u"a"), 1}), hx(l[2])) << l[1];
        EXPECT_EQ(xs(get_last_error()), l[3]) << l[1];
    }
    for (const auto& l : probe("nls_sort_probe3.expected")) {
        if (l[0] != "DEFCP") continue;
        u32 cp = hx(l[1]);
        std::u16string s;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            s = {static_cast<char16_t>(0xd800 + (cp >> 10)), static_cast<char16_t>(0xdc00 + (cp & 0x3ff))};
        } else {
            s = std::u16string(1, static_cast<char16_t>(cp));
        }
        reset();
        EXPECT_EQ(call("IsNLSDefinedString", {1, 0, 0, put_w(s), s.size()}), hx(l[2])) << "U+" << l[1];
    }
}

TEST_P(NlsSortTest, VersionInfoRulesMatchWindows) {
    // nls_sort_probe2 VER: dwNLSVersionInfoSize must be a structure size
    // (else ERROR_INSUFFICIENT_BUFFER); dwNLSVersion 0 or current (else 57).
    for (const auto& l : probe("nls_sort_probe2.expected")) {
        if (l[0] != "VER") continue;
        reset();
        const u32 size = hx(l[2]), version = hx(l[3]);
        const GuestAddr ver = buf(0x110, 0);
        (void)memory_.write_u32(ver, size);
        (void)memory_.write_u32(ver + 4, version == 0xcccc ? 0x60502 : version);
        (void)memory_.write_u32(ver + 8, version == 0xcccc ? 0x60502 : version);
        (void)memory_.write_u32(ver + 12, 0x409);
        (void)memory_.write_u32(ver + 16, 1);
        const std::string& api = l[1];
        u32 r = 0;
        if (api == "cmp") r = call("CompareStringEx", {put_w(u"en-US"), 0, put_w(u"a"), 1, put_w(u"b"), 1, ver, 0, 0});
        else if (api == "key") r = call("LCMapStringEx", {put_w(u"en-US"), 0x400, put_w(u"a"), 1, buf(64), 64, ver, 0, 0});
        else if (api == "upper") r = call("LCMapStringEx", {put_w(u"en-US"), 0x200, put_w(u"a"), 1, buf(64), 64, ver, 0, 0});
        else if (api == "find") r = call("FindNLSStringEx", {put_w(u"en-US"), 0x400000, put_w(u"abc"), 3, put_w(u"b"), 1, buf(4), ver, 0, 0});
        else if (api == "def") r = call("IsNLSDefinedString", {1, 0, ver, put_w(u"a"), 1});
        EXPECT_EQ(r != 0 && r != 0xffffffffu, hx(l[4]) != 0 && hx(l[4]) != 0xffffffffu) << api << " " << l[2] << " " << l[3];
        EXPECT_EQ(xs(get_last_error()), l[5]) << api << " " << l[2] << " " << l[3];
    }
}

// ---------------------------------------------------------------------------
// lstrcmp / lstrcmpi
// ---------------------------------------------------------------------------

TEST_P(NlsSortTest, LstrcmpIsLinguisticAndMatchesWindows) {
    const char* const apairs[][2] = {{"a", "B"}, {"A", "b"}, {"a", "A"}, {"co-op", "coop"}, {"", "a"},
                                     {"\xe4", "z"}, {"abc", "abc"}, {"_", "a"}, {"Z", "a"}, {"\xdf", "ss"}};
    for (const auto& l : probe("nls_sort_probe2.expected")) {
        if (l[0] != "LSTR") continue;
        const std::string& api = l[1];
        const bool ansi = api.back() == 'A', ic = api.find('i') != std::string::npos;
        reset();
        GuestAddr a = 0, b = 0;
        if (l[2] == "null" || l[3] == "null" || l[2] == "a" || l[3] == "a") {
            a = l[2] == "null" ? 0 : (ansi ? put_a("a") : put_w(u"a"));
            b = l[3] == "null" ? 0 : (ansi ? put_a("a") : put_w(u"a"));
        } else if (ansi) {
            a = put_a(apairs[hx(l[2])][0]);
            b = put_a(apairs[hx(l[2])][1]);
        } else {
            a = put_w(unhex(l[2]));
            b = put_w(unhex(l[3]));
        }
        const u32 r = static_cast<u32>(run({a, b}, [&](Marshaler& m) {
            m.set_return(static_cast<u64>(static_cast<u32>(nls_lstrcmp(m, ansi, ic))));
        }, 0x1234));
        const std::string key = "LSTR " + api + " " + l[2] + " " + l[3];
        const std::string got = xs(r) + " " + xs(get_last_error()), want = l[4] + " " + l[5];
        if (got == want) differences().matched(key);
        else EXPECT_TRUE(differences().allowed(key, want, got)) << key << " Windows " << want << " Vitreo " << got;
    }
    EXPECT_TRUE(differences().stale("LSTR").empty()) << differences().stale("LSTR").front();
}
