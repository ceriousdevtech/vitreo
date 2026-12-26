// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_storage_lockbytes_moniker.cpp
/// @brief StgCreateDocfileOnILockBytes / StgOpenStorageOnILockBytes over a
///        guest ILockBytes, and MkParseDisplayName, driven through their
///        exported thunks on both bitnesses. Expected values:
///        tests/oracle_data/ole_moniker_storage_date_probe{32,64}.expected
///        (tools/oracle_probe/ole_moniker_storage_date_probe.c, Windows 11).

#include "com_test_common.hpp"

#include <winapi/com/ole32/storage.hpp>

#include <map>
#include <regex>
#include <set>

namespace {

constexpr GuestAddr kData = 0x00100000;
constexpr GuestAddr kStack = 0x00200000;
constexpr u32 STGM_READ = 0, STGM_READWRITE = 2, STGM_SHARE_DENY_WRITE = 0x20, STGM_SHARE_EXCLUSIVE = 0x10,
              STGM_CREATE = 0x1000, STGM_TRANSACTED = 0x10000;

std::vector<std::string> expected_lines(int bits) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/ole_moniker_storage_date_probe" +
                     std::to_string(bits) + ".expected");
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) lines.push_back(line);
    return lines;
}

std::u16string unquote(const std::string& quoted) {
    std::u16string out;
    for (usize i = 1; i + 1 < quoted.size(); ++i) {
        if (quoted[i] == '\\' && i + 1 < quoted.size() && quoted[i + 1] == 'u') {
            out.push_back(static_cast<char16_t>(std::stoul(quoted.substr(i + 2, 4), nullptr, 16)));
            i += 5;
        } else {
            out.push_back(static_cast<unsigned char>(quoted[i]));
        }
    }
    return out;
}

class StorageMonikerTest : public ::testing::TestWithParam<int> {
protected:
    void SetUp() override {
        ASSERT_TRUE(memory_.map_region(kData, 0x80000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(kStack, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(ComCoreManager::COM_SCRATCH_BASE, ComCoreManager::COM_SCRATCH_SIZE,
                                       MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(OLE_STORAGE_SCRATCH_BASE, OLE_STORAGE_SCRATCH_SIZE,
                                       MemoryProtection::ReadWrite).is_ok());
        root_ = std::filesystem::temp_directory_path() /
                ("vitreo_mkparse_" + std::to_string(::getpid()) + "_" + std::to_string(GetParam()));
        std::filesystem::create_directories(root_ / "Windows" / "System32");
        std::ofstream(root_ / "Windows" / "win.ini") << "[fonts]\n";
        ASSERT_TRUE(vfs_.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root_.string())).is_ok());
        auto ole = create_com_core_thunks(mgr_);
        for (auto& e : create_storage_thunks(storage_).entries) ole.entries.push_back(std::move(e));
        ASSERT_TRUE(registry_.register_dll("ole32.dll", std::move(ole)).is_ok());
        ASSERT_TRUE(registry_.register_dll("probe.dll", probe_exports()).is_ok());
        mgr_.set_thunk_registry(&registry_);
        mgr_.set_registry(&reg_);
        mgr_.set_vfs(&vfs_);
        mgr_.set_guest_call([this](GuestAddr fn, const u64* args, usize n, bool) { return invoke(fn, args, n); });
        storage_.set_thunk_registry(&registry_);
        storage_.set_vfs(&vfs_);
        storage_.set_com_core(&mgr_);
        for (const char* name : {"LB_QueryInterface", "LB_AddRef", "LB_Release", "LB_ReadAt", "LB_WriteAt",
                                 "LB_Flush", "LB_SetSize", "LB_LockRegion", "LB_UnlockRegion", "LB_Stat"}) {
            lb_vtbl_.push_back(registry_.get_thunk_address("probe.dll", name).value());
        }
        (void)mgr_.co_initialize();
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }
    bool x64() const { return GetParam() == 64; }
    u32 ps() const { return x64() ? 8u : 4u; }

    u64 invoke(GuestAddr fn, const u64* args, usize n) {
        auto handler = registry_.resolve_handler(fn);
        if (handler.is_err()) {
            ADD_FAILURE() << "guest call to an unknown address 0x" << std::hex << fn;
            return 0;
        }
        cpu::CpuState c;
        if (x64()) c.init_long_mode(); else c.init_protected_mode();
        const GuestAddr sp = kStack + 0xF000 - depth_ * 0x400;
        ++depth_;
        c.set_sp(sp);
        if (!x64()) {
            (void)memory_.write_u32(sp, 0xDEADBEEF);
            for (usize i = 0; i < n; ++i) (void)memory_.write_u32(sp + 4 + 4 * i, static_cast<u32>(args[i]));
        } else {
            u64* regs[4] = {&c.gpr.rcx, &c.gpr.rdx, &c.gpr.r8, &c.gpr.r9};
            for (usize i = 0; i < n; ++i) {
                if (i < 4) *regs[i] = args[i];
                else (void)memory_.write_u64(sp + 0x28 + 8 * (i - 4), args[i]);
            }
        }
        Marshaler m(memory_);
        m.attach_cpu(c);
        (*handler.value())(m);
        --depth_;
        return x64() ? c.gpr.rax : (c.gpr.rax & 0xFFFFFFFFu);
    }
    u32 ole(const char* name, std::initializer_list<u64> args) {
        std::vector<u64> v(args);
        return static_cast<u32>(invoke(registry_.get_thunk_address("ole32.dll", name).value(), v.data(), v.size()));
    }
    u32 method(GuestAddr obj, u32 slot, std::initializer_list<u64> rest) {
        std::vector<u64> v{obj};
        v.insert(v.end(), rest);
        return static_cast<u32>(invoke(ptr(ptr(obj) + slot * ps()), v.data(), v.size()));
    }
    GuestAddr ptr(GuestAddr at) { return x64() ? memory_.read_u64(at).value_or(0) : memory_.read_u32(at).value_or(0); }
    void set_ptr(GuestAddr at, u64 v) {
        if (x64()) (void)memory_.write_u64(at, v); else (void)memory_.write_u32(at, static_cast<u32>(v));
    }
    GuestAddr wstr(GuestAddr at, const std::u16string& s) {
        for (usize i = 0; i <= s.size(); ++i) (void)memory_.write_u16(at + 2 * i, i < s.size() ? s[i] : 0);
        return at;
    }
    std::u16string read_w(GuestAddr p) {
        std::u16string s;
        for (;; p += 2) {
            const u16 c = memory_.read_u16(p).value_or(0);
            if (c == 0) break;
            s.push_back(static_cast<char16_t>(c));
        }
        return s;
    }

    // --- A guest ILockBytes over bytes_ (probe.dll). The offset is one
    // argument on x64 and two (low, high) on x86.
    GuestAddr new_lockbytes() {
        const GuestAddr obj = kData + 0x70000;
        set_ptr(obj, obj + 0x10);
        for (usize i = 0; i < lb_vtbl_.size(); ++i) set_ptr(obj + 0x10 + i * ps(), lb_vtbl_[i]);
        refs_ = 1;
        return obj;
    }
    DllExports probe_exports() {
        DllExports e;
        auto add = [&](const char* name, std::function<u64(Marshaler&)> f) {
            e.entries.push_back({name, 0, [f](Marshaler& m) { m.set_return(f(m)); }, 0});
        };
        const auto offset_args = [this](Marshaler& m, u64& offset) {
            if (x64()) { offset = m.arg(1); return 2u; }
            offset = (m.arg(1) & 0xFFFFFFFFu) | (m.arg(2) << 32);
            return 3u;
        };
        add("LB_QueryInterface", [](Marshaler& m) -> u64 { (void)m.write_ptr(m.arg_ptr(2), 0); return 0x80004002u; });
        add("LB_AddRef", [this](Marshaler&) -> u64 { return ++refs_; });
        add("LB_Release", [this](Marshaler&) -> u64 { return --refs_; });
        add("LB_ReadAt", [this, offset_args](Marshaler& m) -> u64 {
            u64 off = 0;
            const u32 i = offset_args(m, off);
            const GuestAddr pv = m.arg_ptr(i);
            const u32 cb = m.arg32(i + 1);
            const GuestAddr got = m.arg_ptr(i + 2);
            u32 n = off >= bytes_.size() ? 0 : static_cast<u32>(std::min<u64>(cb, bytes_.size() - off));
            if (n) (void)memory_.write_bytes(pv, bytes_.data() + off, n);
            if (got) (void)memory_.write_u32(got, n);
            return 0;
        });
        add("LB_WriteAt", [this, offset_args](Marshaler& m) -> u64 {
            u64 off = 0;
            const u32 i = offset_args(m, off);
            const GuestAddr pv = m.arg_ptr(i);
            const u32 cb = m.arg32(i + 1);
            const GuestAddr done = m.arg_ptr(i + 2);
            if (bytes_.size() < off + cb) bytes_.resize(off + cb);
            (void)memory_.read_bytes(pv, bytes_.data() + off, cb);
            if (done) (void)memory_.write_u32(done, cb);
            ++writes_;
            return 0;
        });
        add("LB_Flush", [](Marshaler&) -> u64 { return 0; });
        add("LB_SetSize", [this, offset_args](Marshaler& m) -> u64 {
            u64 size = 0;
            (void)offset_args(m, size);
            bytes_.resize(size);
            return 0;
        });
        add("LB_LockRegion", [](Marshaler&) -> u64 { return 0x80030001u; });
        add("LB_UnlockRegion", [](Marshaler&) -> u64 { return 0x80030001u; });
        add("LB_Stat", [this](Marshaler& m) -> u64 {
            const GuestAddr st = m.arg_ptr(1);
            std::vector<u8> zero(x64() ? 80 : 72, 0);
            (void)memory_.write_bytes(st, zero.data(), zero.size());
            (void)memory_.write_u64(st + (x64() ? 16 : 8), bytes_.size());
            return 0;
        });
        return e;
    }

    u32 create(GuestAddr lkb, u32 mode, u32 reserved, GuestAddr out) {
        return ole("StgCreateDocfileOnILockBytes", {lkb, mode, reserved, out});
    }
    u32 open(GuestAddr lkb, u32 mode, GuestAddr snb, u32 reserved, GuestAddr out) {
        return ole("StgOpenStorageOnILockBytes", {lkb, 0, mode, snb, reserved, out});
    }
    /// IStorage::CreateStream + IStream::Write + Release.
    void write_stream(GuestAddr stg, const std::u16string& name, const std::string& text) {
        const GuestAddr n = wstr(kData + 0x100, name), out = kData + 0x180;
        ASSERT_EQ(method(stg, 3, {n, STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, 0, out}), 0u);
        const GuestAddr s = ptr(out);
        (void)memory_.write_bytes(kData + 0x200, reinterpret_cast<const u8*>(text.data()), text.size());
        EXPECT_EQ(method(s, 4, {kData + 0x200, text.size(), kData + 0x190}), 0u);
        (void)method(s, 2, {});
    }
    /// IStorage::OpenStream + Read: the stream's text, or nullopt with @p hr.
    std::optional<std::string> read_stream(GuestAddr stg, const std::u16string& name, u32* hr = nullptr) {
        const GuestAddr n = wstr(kData + 0x100, name), out = kData + 0x180;
        const u32 r = method(stg, 4, {n, 0, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, out});
        if (hr) *hr = r;
        if (r != 0) return std::nullopt;
        const GuestAddr s = ptr(out);
        (void)memory_.write_u32(kData + 0x190, 0);
        (void)method(s, 3, {kData + 0x200, 64, kData + 0x190});
        const u32 got = memory_.read_u32(kData + 0x190).value_or(0);
        std::string text(got, '\0');
        (void)memory_.read_bytes(kData + 0x200, reinterpret_cast<u8*>(text.data()), got);
        (void)method(s, 2, {});
        return text;
    }

    GuestMemory memory_;
    HandleTable handles_;
    VirtualMemoryManager vmm_{memory_};
    HeapManager heap_manager_{vmm_, memory_, handles_};
    ComTaskMemoryManager task_memory_{heap_manager_};
    ComCoreManager mgr_{task_memory_};
    StorageManager storage_;
    ThunkRegistry registry_{0x70000000};
    capsule::Registry reg_;
    capsule::Vfs vfs_;
    std::filesystem::path root_;
    u32 depth_{0};
    std::vector<GuestAddr> lb_vtbl_;
    std::vector<u8> bytes_;
    u32 refs_{0};
    u32 writes_{0};
};

TEST_P(StorageMonikerTest, RootModeMatrixMatchesWindows) {
    const std::regex row(R"(^mode 0x([0-9a-f]+) create=0x([0-9a-f]+) open=0x([0-9a-f]+))");
    usize checked = 0;
    for (const auto& line : expected_lines(GetParam())) {
        std::smatch mt;
        if (!std::regex_search(line, mt, row)) continue;
        const u32 mode = static_cast<u32>(std::stoul(mt[1], nullptr, 16));
        EXPECT_EQ(StorageManager::validate_root_mode(mode | STGM_CREATE, true), std::stoul(mt[2], nullptr, 16)) << line;
        EXPECT_EQ(StorageManager::validate_root_mode(mode, false), std::stoul(mt[3], nullptr, 16)) << line;
        ++checked;
    }
    EXPECT_EQ(checked, 150u);
}

TEST_P(StorageMonikerTest, CreateOpenRoundTripThroughLockBytes) {
    const GuestAddr lkb = new_lockbytes(), out = kData + 0x40;
    set_ptr(out, 0xdeadbeef);
    // open empty / create without STGM_CREATE: STG_E_FILEALREADYEXISTS, out NULL.
    EXPECT_EQ(open(lkb, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, 0, out), 0x80030050u);
    EXPECT_EQ(ptr(out), 0u);
    EXPECT_EQ(create(lkb, STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, out), 0x80030050u);
    ASSERT_EQ(create(lkb, STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, out), 0u);
    const GuestAddr stg = ptr(out);
    EXPECT_FALSE(bytes_.empty());  // an empty compound file at once
    EXPECT_EQ(refs_, 2u);
    write_stream(stg, u"S1", "abc");
    EXPECT_EQ(method(stg, 9, {0}), 0u);  // Commit
    EXPECT_EQ(method(stg, 2, {}), 0u);   // Release
    EXPECT_EQ(refs_, 1u);
    EXPECT_EQ(create(lkb, STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, out), 0x80030050u);

    for (const u32 mode : {STGM_READ | STGM_SHARE_EXCLUSIVE, STGM_READ | STGM_SHARE_DENY_WRITE,
                           STGM_TRANSACTED | STGM_READWRITE | STGM_SHARE_DENY_WRITE}) {
        ASSERT_EQ(open(lkb, mode, 0, 0, out), 0u) << mode;
        EXPECT_EQ(read_stream(ptr(out), u"S1"), std::optional<std::string>("abc"));
        (void)method(ptr(out), 2, {});
    }
    // Direct mode: written back on the final Release ("after-rw-release").
    ASSERT_EQ(open(lkb, STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, 0, out), 0u);
    write_stream(ptr(out), u"S2", "second");
    (void)method(ptr(out), 2, {});
    ASSERT_EQ(open(lkb, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, 0, out), 0u);
    EXPECT_EQ(read_stream(ptr(out), u"S2"), std::optional<std::string>("second"));
    (void)method(ptr(out), 2, {});
    // Transacted without Commit: discarded ("after-transacted-release").
    ASSERT_EQ(open(lkb, STGM_TRANSACTED | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, 0, out), 0u);
    write_stream(ptr(out), u"S3", "lost");
    (void)method(ptr(out), 2, {});
    ASSERT_EQ(open(lkb, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, 0, out), 0u);
    u32 hr = 0;
    EXPECT_EQ(read_stream(ptr(out), u"S3", &hr), std::nullopt);
    EXPECT_EQ(hr, 0x80030002u);  // STG_E_FILENOTFOUND
    (void)method(ptr(out), 2, {});
    EXPECT_EQ(refs_, 1u);
}

TEST_P(StorageMonikerTest, ArgumentErrorsMatchWindows) {
    const GuestAddr lkb = new_lockbytes(), out = kData + 0x40, snb = kData + 0x60;
    ASSERT_EQ(create(lkb, STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, out), 0u);
    (void)method(ptr(out), 2, {});
    // open reserved / snb-direct / snb-transacted / badflags / null-lockbytes / null-out
    set_ptr(out, 0xdeadbeef);
    EXPECT_EQ(open(lkb, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, 1, out), 0x80030057u);
    EXPECT_EQ(ptr(out), 0u);
    set_ptr(snb, kData + 0x100);
    EXPECT_EQ(open(lkb, STGM_READ | STGM_SHARE_EXCLUSIVE, snb, 0, out), 0x80030005u);
    EXPECT_EQ(open(lkb, STGM_TRANSACTED | STGM_READ | STGM_SHARE_DENY_WRITE, snb, 0, out), 0x80030005u);
    EXPECT_EQ(open(lkb, 0xFFFFFFFFu, 0, 0, out), 0x800300FFu);
    EXPECT_EQ(open(lkb, STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, 0, out), 0x800300FFu);
    EXPECT_EQ(open(lkb, STGM_READ, 0, 0, out), 0x800300FFu);
    EXPECT_EQ(open(0, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, 0, out), 0x80030009u);
    EXPECT_EQ(open(lkb, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, 0, 0), 0x80030009u);
    // create null-lockbytes / null-out / reserved / badflags / rw-noshare
    EXPECT_EQ(create(0, STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, out), 0x80030009u);
    EXPECT_EQ(create(lkb, STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, 0), 0x80030009u);
    EXPECT_EQ(create(lkb, STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 1, out), 0x80030057u);
    EXPECT_EQ(create(lkb, 0xFFFFFFFFu, 0, out), 0x800300FFu);
    EXPECT_EQ(create(lkb, STGM_CREATE | STGM_READWRITE, 0, out), 0x800300FFu);
    // junk and truncated arrays: STG_E_FILEALREADYEXISTS.
    bytes_.assign(1024, 'x');
    EXPECT_EQ(open(lkb, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, 0, out), 0x80030050u);
    EXPECT_EQ(create(lkb, STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, out), 0x80030050u);
    ASSERT_EQ(create(lkb, STGM_CREATE | STGM_READWRITE | STGM_SHARE_EXCLUSIVE, 0, out), 0u);
    (void)method(ptr(out), 2, {});
    ASSERT_EQ(open(lkb, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, 0, out), 0u);
    (void)method(ptr(out), 2, {});
    bytes_.resize(100);
    EXPECT_EQ(open(lkb, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, 0, out), 0x80030050u);
}

TEST_P(StorageMonikerTest, MkParseDisplayNameMatchesWindows) {
    // Rows that depend on what the Windows machine has registered (shell32's
    // Shell.Application class object) are not portable to the capsule.
    const std::set<std::u16string> skip{u"@Shell.Application",
                                        u"clsid:13709620-C279-11CE-A49E-0800095B6B7F:!item"};
    const std::regex parse_row(R"(^parse (".*") hr=0x([0-9a-f]+) eaten=(\d+) mk=(\w+))");
    const std::regex moniker_row(R"(^  moniker sys_hr=0x([0-9a-f]+) kind=(\w+) name_hr=0x[0-9a-f]+ name=(".*") class=(".*"))");
    const auto lines = expected_lines(GetParam());
    usize checked = 0;
    const GuestAddr bc = kData + 0x7F000;  // any non-NULL IBindCtx*: the parse does not call it
    for (usize i = 0; i < lines.size(); ++i) {
        std::smatch mt;
        if (!std::regex_search(lines[i], mt, parse_row)) continue;
        const std::u16string text = unquote(mt[1]);
        if (skip.contains(text)) continue;
        const GuestAddr name = wstr(kData + 0x1000, text), eaten = kData + 0x40, out = kData + 0x48;
        (void)memory_.write_u32(eaten, 0xdeadbeef);
        set_ptr(out, 0xdeadbeef);
        const u32 hr = ole("MkParseDisplayName", {bc, name, eaten, out});
        EXPECT_EQ(hr, std::stoul(mt[2], nullptr, 16)) << lines[i];
        const std::string mk = mt[4];
        if (mk == "untouched") {
            EXPECT_EQ(memory_.read_u32(eaten).value_or(0), 0xdeadbeefu) << lines[i];
            EXPECT_EQ(ptr(out), 0xdeadbeefu) << lines[i];
        } else {
            EXPECT_EQ(memory_.read_u32(eaten).value_or(0), std::stoul(mt[3])) << lines[i];
            EXPECT_EQ(ptr(out) != 0, mk == "set") << lines[i];
        }
        std::smatch mm;
        if (mk == "set" && i + 1 < lines.size() && std::regex_search(lines[i + 1], mm, moniker_row) && ptr(out) != 0) {
            const GuestAddr moniker = ptr(out);
            const GuestAddr kind = kData + 0x50, shown = kData + 0x58, cls = kData + 0x60;
            EXPECT_EQ(method(moniker, 22, {kind}), std::stoul(mm[1], nullptr, 16)) << lines[i];
            const std::map<std::string, u32> kinds{{"file", 2}, {"class", 7}, {"composite", 1}, {"nonsystem", 0}};
            EXPECT_EQ(memory_.read_u32(kind).value_or(99), kinds.at(mm[2])) << lines[i];
            ASSERT_EQ(method(moniker, 20, {bc, 0, shown}), 0u) << lines[i];
            EXPECT_EQ(read_w(ptr(shown)), unquote(mm[3])) << lines[i];
            ASSERT_EQ(method(moniker, 3, {cls}), 0u) << lines[i];
            Guid id{};
            (void)memory_.read_bytes(cls, reinterpret_cast<Byte*>(&id), sizeof id);
            char text_id[64];
            std::snprintf(text_id, sizeof text_id, "\"{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}\"", id.data1,
                          id.data2, id.data3, id.data4[0], id.data4[1], id.data4[2], id.data4[3], id.data4[4],
                          id.data4[5], id.data4[6], id.data4[7]);
            EXPECT_EQ(std::string(text_id), std::string(mm[4])) << lines[i];
            (void)method(moniker, 2, {});
        } else if (mk == "set" && ptr(out) != 0) {
            (void)method(ptr(out), 2, {});
        }
        ++checked;
    }
    EXPECT_GE(checked, 45u);
    // parse-nullbc / -nullname / -nulleaten / -nullout: E_INVALIDARG, outputs untouched.
    const GuestAddr name = wstr(kData + 0x1000, u"C:\\Windows\\win.ini"), eaten = kData + 0x40, out = kData + 0x48;
    for (const auto& args : std::vector<std::array<u64, 4>>{{0, name, eaten, out}, {bc, 0, eaten, out},
                                                            {bc, name, 0, out}, {bc, name, eaten, 0}}) {
        (void)memory_.write_u32(eaten, 0xdeadbeef);
        set_ptr(out, 0xdeadbeef);
        EXPECT_EQ(ole("MkParseDisplayName", {args[0], args[1], args[2], args[3]}), 0x80070057u);
        EXPECT_EQ(memory_.read_u32(eaten).value_or(0), 0xdeadbeefu);
        EXPECT_EQ(ptr(out), 0xdeadbeefu);
    }
}

INSTANTIATE_TEST_SUITE_P(Bitness, StorageMonikerTest, ::testing::Values(32, 64),
                         [](const auto& info) { return info.param == 32 ? "x86" : "x64"; });

} // namespace
