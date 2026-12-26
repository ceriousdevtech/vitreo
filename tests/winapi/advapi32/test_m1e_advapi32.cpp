/// @file test_m1e_advapi32.cpp
/// @brief API-completion slice E, advapi32.dll, both ABIs: RegSetValueA/W and
///        the SCM database lock family against winoracle
///        (tests/winapi/advapi32/oracle/m1e_advapi32_probe.c,
///        tests/oracle_data/m1e_advapi32_probe{32,64}.expected), and the
///        shutdown family against Microsoft Learn (never probed).
///
/// Not compared: the qlsw/qlsa owner string while locked (the account name
/// differs: Vitreo's guest account vs winoracle's) -- its length enters the
/// reported size, which is checked with Vitreo's name; RegSetValueW with a
/// read-only parent handle (needs handle-access tracking in the registry).

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "capsule/registry/registry.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/advapi32/registry/registry.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/advapi32/services/scm.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

using Row = std::vector<std::string>;
std::vector<Row> load(int bits) {
    std::vector<Row> rows;
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/m1e_advapi32_probe" + std::to_string(bits) + ".expected");
    EXPECT_TRUE(in.good());
    for (std::string line; std::getline(in, line);) {
        Row r;
        std::stringstream ss(line);
        for (std::string f; std::getline(ss, f, '\t');) r.push_back(f);
        if (!r.empty()) rows.push_back(r);
    }
    return rows;
}
const Row& find(const std::vector<Row>& rows, const std::string& tag, const std::string& key) {
    for (const auto& r : rows) if (r.size() > 1 && r[0] == tag && r[1] == key) return r;
    static const Row none;
    ADD_FAILURE() << tag << " " << key;
    return none;
}
u64 hx(const std::string& s) { return std::stoull(s, nullptr, 16); }

constexpr GuestAddr kStack = 0x1F000;
constexpr GuestAddr kStr = 0x20000;
constexpr GuestAddr kData = 0x21000;
constexpr GuestAddr kCell = 0x22000;
constexpr GuestAddr kBuf = 0x23000;

struct Harness {
    std::filesystem::path root;
    GuestMemory memory;
    capsule::Registry registry;
    capsule::Vfs vfs;
    HandleTable handles;
    RegistryThunks reg{registry, handles};
    ScmManager scm{registry, vfs};
    DllExports exports;
    cpu::CpuState cpu;
    Marshaler m{memory};
    bool x64;
    explicit Harness(bool is64) : x64(is64) {
        root = std::filesystem::temp_directory_path() / ("vitreo_m1e_adv_" + std::to_string(::getpid()) +
                                                        (is64 ? "_64" : "_32"));
        std::filesystem::create_directories(root);
        scm.set_capsule(root.string(), "test");
        EXPECT_TRUE(memory.map_region(0x10000, 0x20000, MemoryProtection::ReadWrite).is_ok());
        for (auto& e : create_advapi32_registry_thunks(reg).entries) exports.entries.push_back(std::move(e));
        for (auto& e : create_advapi32_scm_thunks(scm).entries) exports.entries.push_back(std::move(e));
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(kStack);
        m.attach_cpu(cpu);
    }
    ~Harness() { std::error_code ec; std::filesystem::remove_all(root, ec); }
    bool has(const std::string& n) const {
        for (const auto& e : exports.entries) if (e.name == n) return true;
        return false;
    }
    u64 call(const char* name, std::initializer_list<u64> args) {
        usize i = 0;
        for (u64 a : args) {
            if (x64) {
                switch (i) {
                    case 0: cpu.gpr.rcx = a; break;
                    case 1: cpu.gpr.rdx = a; break;
                    case 2: cpu.gpr.r8 = a; break;
                    case 3: cpu.gpr.r9 = a; break;
                    default: EXPECT_TRUE(memory.write_u64(kStack + 8 * (i + 1), a).is_ok());
                }
            } else {
                EXPECT_TRUE(memory.write_u32(kStack + 4 + 4 * i, static_cast<u32>(a)).is_ok());
            }
            ++i;
        }
        const ExportEntry* found = nullptr;
        for (const auto& e : exports.entries) if (e.name == name) found = &e;
        EXPECT_NE(found, nullptr) << name;
        if (found) found->handler(m);
        return static_cast<u32>(cpu.gpr.rax);
    }
    u64 hkcu() const { return x64 ? 0xFFFFFFFF80000001ull : 0x80000001ull; }
    void put_w(GuestAddr at, const std::u16string& s) {
        for (usize i = 0; i <= s.size(); ++i) (void)memory.write_u16(at + 2 * i, i < s.size() ? s[i] : 0);
    }
    void put_a(GuestAddr at, const std::string& s) {
        for (usize i = 0; i <= s.size(); ++i) (void)memory.write_u8(at + i, i < s.size() ? static_cast<u8>(s[i]) : 0);
    }
    /// The probe's "<status> <type> <size> <hex bytes>" for the default value.
    std::string read_default(const std::u16string& sub) {
        put_w(kStr, sub);
        if (call("RegOpenKeyExW", {hkcu(), kStr, 0, 0x20019, kCell}) != 0) return "nokey";
        const u64 key = x64 ? memory.read_u64(kCell).value() : memory.read_u32(kCell).value();
        (void)memory.write_u32(kCell + 8, 0xDEAD);
        (void)memory.write_u32(kCell + 12, 256);
        const u64 r = call("RegQueryValueExW", {key, 0, 0, kCell + 8, kBuf, kCell + 12});
        std::ostringstream o;
        o << std::hex << r << "\t" << memory.read_u32(kCell + 8).value() << "\t" << memory.read_u32(kCell + 12).value() << "\t";
        const u32 size = memory.read_u32(kCell + 12).value();
        char b[4];
        for (u32 i = 0; r == 0 && i < size && i < 64; ++i) {
            std::snprintf(b, sizeof b, "%02x", memory.read_u8(kBuf + i).value());
            o << b;
        }
        call("RegCloseKey", {key});
        return o.str();
    }
};

class M1eAdvapi32Test : public ::testing::TestWithParam<int> {
protected:
    bool x64() const { return GetParam() == 64; }
};

TEST_P(M1eAdvapi32Test, PresenceOfImplementedNames) {
    const auto rows = load(GetParam());
    Harness hn(x64());
    // Registered in this slice; the rest (IsTextUnicode, I_ScPnPGetServiceName,
    // Perf*) remain open (see the program doc).
    for (const char* n : {"LockServiceDatabase", "UnlockServiceDatabase", "QueryServiceLockStatusW",
                          "QueryServiceLockStatusA", "RegSetValueW", "RegSetValueA",
                          "InitiateSystemShutdownA", "InitiateSystemShutdownW", "InitiateSystemShutdownExA",
                          "InitiateSystemShutdownExW", "AbortSystemShutdownA", "AbortSystemShutdownW",
                          "InitiateShutdownA", "InitiateShutdownW"}) {
        EXPECT_EQ(find(rows, "p", n)[2], "1") << n;
        EXPECT_TRUE(hn.has(n)) << n;
    }
}

TEST_P(M1eAdvapi32Test, RegSetValue) {
    const auto rows = load(GetParam());
    Harness hn(x64());
    hn.put_w(kStr, u"Software\\VitreoM1eProbe");
    ASSERT_EQ(hn.call("RegCreateKeyExW", {hn.hkcu(), kStr, 0, 0, 0, 0xF003F, 0, kCell, 0}), 0u);
    const u64 base = x64() ? hn.memory.read_u64(kCell).value() : hn.memory.read_u32(kCell).value();
    struct C { const char* key; const char16_t* sub; u32 type; const char16_t* data; u32 cb; };
    const C cases[] = {
        {"basic", u"k1", 1, u"hello", 12}, {"cb_ignored_small", u"k2", 1, u"hello", 2},
        {"cb_ignored_large", u"k3", 1, u"hi", 200}, {"cb_zero", u"k4", 1, u"zero", 0},
        {"empty_data", u"k5", 1, u"", 0}, {"null_sub", nullptr, 1, u"root", 10},
        {"empty_sub", u"", 1, u"root2", 12}, {"nested", u"a\\b\\c", 1, u"deep", 10},
        {"type_expand", u"k6", 2, u"x", 4}, {"type_dword", u"k7", 4, u"x", 4},
        {"type_binary", u"k8", 3, u"x", 4}, {"type_none", u"k9", 0, u"x", 4},
        {"null_data", u"k10", 1, nullptr, 0}, {"null_data_cb", u"k11", 1, nullptr, 8}};
    for (const C& c : cases) {
        if (c.sub) hn.put_w(kStr, c.sub);
        if (c.data) hn.put_w(kData, c.data);
        set_last_error(0x5A5A);
        EXPECT_EQ(hn.call("RegSetValueW", {base, c.sub ? kStr : 0, c.type, c.data ? kData : 0, c.cb}),
                  hx(find(rows, "regsetw", c.key)[2])) << c.key;
        EXPECT_EQ(get_last_error(), 0x5A5Au) << c.key;
        const Row& want = find(rows, "regsetw_read", c.key);
        std::string w;
        for (usize i = 2; i < want.size(); ++i) w += (i > 2 ? "\t" : "") + want[i];
        std::u16string full = u"Software\\VitreoM1eProbe";
        if (c.sub && *c.sub) full += std::u16string(u"\\") + c.sub;
        EXPECT_EQ(hn.read_default(full), w) << c.key;
    }
    hn.put_w(kStr, u"k");
    hn.put_w(kData, u"x");
    EXPECT_EQ(hn.call("RegSetValueW", {0, kStr, 1, kData, 4}), hx(find(rows, "regsetw", "null_hkey")[2]));
    struct A { const char* key; const char* sub; u32 type; const char* data; u32 cb; };
    const A acases[] = {{"basic", "a1", 1, "hello", 6}, {"cb_ignored", "a2", 1, "hello", 1},
                        {"acp", "a3", 1, "\xe9t\xe9", 0}, {"null_sub", nullptr, 1, "rootA", 6},
                        {"type_dword", "a4", 4, "x", 4}, {"null_data", "a5", 1, nullptr, 0}};
    for (const A& c : acases) {
        if (c.sub) hn.put_a(kStr, c.sub);
        if (c.data) hn.put_a(kData, c.data);
        EXPECT_EQ(hn.call("RegSetValueA", {base, c.sub ? kStr : 0, c.type, c.data ? kData : 0, c.cb}),
                  hx(find(rows, "regseta", c.key)[2])) << c.key;
        const Row& want = find(rows, "regseta_read", c.key);
        std::string w;
        for (usize i = 2; i < want.size(); ++i) w += (i > 2 ? "\t" : "") + want[i];
        std::u16string full = u"Software\\VitreoM1eProbe";
        if (c.sub) { full += u"\\"; for (const char* p = c.sub; *p; ++p) full.push_back(static_cast<char16_t>(*p)); }
        EXPECT_EQ(hn.read_default(full), w) << c.key;
    }
}

TEST_P(M1eAdvapi32Test, ServiceDatabaseLock) {
    const auto rows = load(GetParam());
    Harness hn(x64());
    struct Acc { const char* key; u32 access; };
    for (const Acc& a : {Acc{"all", 0xF003F}, Acc{"lock", 0x8}, Acc{"connect", 0x1}, Acc{"query_lock", 0x10},
                         Acc{"enumerate", 0x4}}) {
        const u64 scm = hn.call("OpenSCManagerW", {0, 0, a.access});
        ASSERT_NE(scm, 0u);
        set_last_error(0x5A5A);
        const u64 lock = hn.call("LockServiceDatabase", {scm});
        const Row& lr = find(rows, "scmlock", a.key);
        EXPECT_EQ(lock != 0 ? "1" : "0", lr[2]) << a.key;
        EXPECT_EQ(get_last_error(), hx(lr[3])) << a.key;
        const u32 owner_len = lock ? static_cast<u32>(SecurityStubs::user_name().size()) + 2 : 0;
        const bool query = (a.access & 0x10) != 0;
        // Size query.
        (void)hn.memory.write_u32(kCell, 0xDEAD);
        set_last_error(0x5A5A);
        const u64 ok = hn.call("QueryServiceLockStatusW", {scm, 0, 0, kCell});
        const Row& sr = find(rows, "qlsw_size", a.key);
        EXPECT_EQ(ok, hx(sr[2])) << a.key;
        EXPECT_EQ(get_last_error(), hx(sr[3])) << a.key;
        const u32 need = hn.memory.read_u32(kCell).value();
        if (!query) EXPECT_EQ(need, hx(sr[4])) << a.key;
        else EXPECT_EQ(need, 26u + 2 * owner_len + (x64() ? 12u : 0u)) << a.key;
        for (bool wide : {true, false}) {
            const Row& qr = find(rows, wide ? "qlsw" : "qlsa", a.key);
            (void)hn.memory.write_u32(kCell, 0xDEAD);
            set_last_error(0x5A5A);
            const u64 q = hn.call(wide ? "QueryServiceLockStatusW" : "QueryServiceLockStatusA", {scm, kBuf, 512, kCell});
            EXPECT_EQ(q, hx(qr[2])) << a.key;
            EXPECT_EQ(get_last_error(), hx(qr[3])) << a.key;
            if (!q) continue;
            EXPECT_EQ(hn.memory.read_u32(kCell).value(), 26u + 2 * owner_len) << a.key;
            EXPECT_EQ(hn.memory.read_u32(kBuf).value(), hx(qr[5])) << a.key;           // fIsLocked
            const u64 text = x64() ? hn.memory.read_u64(kBuf + 8).value() : hn.memory.read_u32(kBuf + 4).value();
            EXPECT_EQ(text - kBuf, std::stoull(qr[7])) << a.key;                         // owner offset (decimal)
            if (!lock) EXPECT_EQ(qr[8], "\"\"") << a.key;
        }
        if (lock) {
            set_last_error(0x5A5A);
            EXPECT_EQ(hn.call("LockServiceDatabase", {scm}), 0u);
            EXPECT_EQ(get_last_error(), hx(find(rows, "scmlock", std::string(a.key) + "_second")[3]));
            set_last_error(0x5A5A);
            EXPECT_EQ(hn.call("UnlockServiceDatabase", {lock}), hx(find(rows, "scmunlock", a.key)[2]));
            EXPECT_EQ(get_last_error(), hx(find(rows, "scmunlock", a.key)[3]));
            EXPECT_EQ(hn.call("UnlockServiceDatabase", {lock}), 0u);
            EXPECT_EQ(get_last_error(), hx(find(rows, "scmunlock", std::string(a.key) + "_again")[3]));
        }
        hn.call("CloseServiceHandle", {scm});
    }
    set_last_error(0x5A5A);
    EXPECT_EQ(hn.call("LockServiceDatabase", {0}), 0u);
    EXPECT_EQ(get_last_error(), hx(find(rows, "scmlock", "null")[3]));
    EXPECT_EQ(hn.call("UnlockServiceDatabase", {0x1234}), 0u);
    EXPECT_EQ(get_last_error(), hx(find(rows, "scmunlock", "bogus")[3]));
    EXPECT_EQ(hn.call("QueryServiceLockStatusW", {0, 0, 0, kCell}), 0u);
    EXPECT_EQ(get_last_error(), hx(find(rows, "qlsw", "null")[3]));
    const u64 scm = hn.call("OpenSCManagerW", {0, 0, 0x10});
    EXPECT_EQ(hn.call("QueryServiceLockStatusW", {scm, kBuf, 8, kCell}), 0u);
    EXPECT_EQ(get_last_error(), hx(find(rows, "qlsw", "small")[3]));
    EXPECT_EQ(hn.memory.read_u32(kCell).value(), hx(find(rows, "qlsw", "small")[4]));
    EXPECT_EQ(hn.call("QueryServiceLockStatusW", {scm, 0, 0, 0}), 0u);
    EXPECT_EQ(get_last_error(), hx(find(rows, "qlsw", "nullneed")[3]));
}

// Learn only (never called on winoracle): every form refuses; the host is
// never shut down.
TEST_P(M1eAdvapi32Test, ShutdownFamilyRefuses) {
    Harness hn(x64());
    for (const char* n : {"InitiateSystemShutdownA", "InitiateSystemShutdownW", "InitiateSystemShutdownExA",
                          "InitiateSystemShutdownExW", "AbortSystemShutdownA", "AbortSystemShutdownW"}) {
        set_last_error(0x5A5A);
        EXPECT_EQ(hn.call(n, {0, 0, 0, 1, 1, 0}), 0u) << n;
        EXPECT_EQ(get_last_error(), error_codes::ERROR_PRIVILEGE_NOT_HELD) << n;
    }
    for (const char* n : {"InitiateShutdownA", "InitiateShutdownW"}) {
        EXPECT_EQ(hn.call(n, {0, 0, 0, 0x4, 0}), error_codes::ERROR_ACCESS_DENIED) << n;
    }
}

INSTANTIATE_TEST_SUITE_P(BothAbis, M1eAdvapi32Test, ::testing::Values(32, 64),
                         [](const auto& info) { return "x" + std::to_string(info.param); });

}  // namespace
