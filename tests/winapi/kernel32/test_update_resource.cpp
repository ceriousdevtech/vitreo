/// @file test_update_resource.cpp
/// @brief BeginUpdateResource / UpdateResource / EndUpdateResource: the
///        Windows probe tools/oracle_probe/update_resource_probe.c runs
///        unchanged against Vitreo (update_resource_probe_replay.cpp) and its
///        transcript -- every return value, last error and the full bytes of
///        every file written -- must equal Windows 11's
///        (tests/oracle_data/update_resource_probe{32,64}.expected).

#include "../wine_staples_test_support.hpp"

#include <capsule/vfs/host_filesystem.hpp>
#include <capsule/vfs/vfs.hpp>
#include <winapi/kernel32/kernel32_ext.hpp>
#include <winapi/kernel32/memory/global_local.hpp>
#include <winapi/system/ntdll/heap/heap.hpp>
#include <winapi/system/ntdll/io/file.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/vm/memory.hpp>

#include <filesystem>
#include <memory>
#include <unordered_map>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::wine_staples_test;

void run_update_resource_probe();

namespace {

/// The probe's world: a VFS drive C: on a temporary host directory, the
/// kernel32 export table, and the probe's output stream.
struct ReplayWorld {
    GuestCall g;
    HandleTable handles;
    std::unique_ptr<VirtualMemoryManager> vmm;
    std::unique_ptr<HeapManager> heap;
    std::unique_ptr<GlobalLocalManager> local;
    capsule::Vfs vfs;
    std::unique_ptr<FileManager> files;
    std::unique_ptr<Kernel32ExtManager> k32;
    DllExports exports;
    std::string root;
    std::string transcript;
    std::unordered_map<uintptr_t, capsule::FileHandle> open;
    uintptr_t next_handle = 0x100;
    static constexpr uintptr_t kOut = 0x50;

    ExportEntry& e(const char* name) {
        ExportEntry* p = find_export(exports, name);
        EXPECT_NE(p, nullptr) << name;
        return *p;
    }
};

ReplayWorld* g_world = nullptr;

std::string narrow(const uint16_t* w) {
    std::string s;
    for (; *w; ++w) s.push_back(static_cast<char>(*w));
    return s;
}

u64 guest_wide(const uint16_t* w) {
    if (w == nullptr) return 0;
    std::u16string s;
    for (; *w; ++w) s.push_back(static_cast<char16_t>(*w));
    return g_world->g.wstr(s);
}

u64 guest_res_wide(const uint16_t* p) {
    const auto v = reinterpret_cast<uintptr_t>(p);
    return v <= 0xFFFF ? v : guest_wide(p);
}

u64 guest_res_ansi(const char* p) {
    const auto v = reinterpret_cast<uintptr_t>(p);
    return v <= 0xFFFF ? v : g_world->g.str(p);
}

u64 guest_data(const void* data, uint32_t cb) {
    if (data == nullptr) return 0;
    const GuestAddr at = g_world->g.alloc(cb + 1);
    if (cb) (void)g_world->g.memory.write_bytes(at, static_cast<const u8*>(data), cb);
    return at;
}

}  // namespace

// ---- the shim the replayed probe calls (update_resource_shim/windows.h) ----

using DWORD = uint32_t;
using BOOL = int;

void* urshim_CreateFileW(const wchar_t* name16, DWORD access, DWORD share, void*, DWORD disp, DWORD, void*) {
    const auto* name = reinterpret_cast<const uint16_t*>(name16);
    const std::string path = narrow(name);
    if (path == "OUT") return reinterpret_cast<void*>(ReplayWorld::kOut);
    capsule::AccessMode am = capsule::AccessMode::None;
    if (access & 0x80000000u) am = am | capsule::AccessMode::Read;
    if (access & 0x40000000u) am = am | capsule::AccessMode::Write;
    capsule::ShareMode sm = capsule::ShareMode::None;
    if (share & 1) sm = sm | capsule::ShareMode::Read;
    if (share & 2) sm = sm | capsule::ShareMode::Write;
    const auto cd = disp == 2 ? capsule::CreationDisposition::CreateAlways : capsule::CreationDisposition::OpenExisting;
    auto h = g_world->vfs.open(path, am, sm, cd);
    if (h.is_err()) {
        set_last_error(vfs_error_to_win32(h.error()));
        return reinterpret_cast<void*>(~uintptr_t{0});
    }
    const uintptr_t id = g_world->next_handle++;
    g_world->open[id] = h.value();
    return reinterpret_cast<void*>(id);
}

BOOL urshim_WriteFile(void* h, const void* data, DWORD n, DWORD* written, void*) {
    const auto id = reinterpret_cast<uintptr_t>(h);
    if (id == ReplayWorld::kOut) {
        g_world->transcript.append(static_cast<const char*>(data), n);
        if (written) *written = n;
        return 1;
    }
    auto it = g_world->open.find(id);
    if (it == g_world->open.end()) return 0;
    auto w = g_world->vfs.write(it->second, std::span<const u8>(static_cast<const u8*>(data), n));
    if (written) *written = w.is_ok() ? static_cast<DWORD>(w.value()) : 0;
    return w.is_ok();
}

BOOL urshim_ReadFile(void* h, void* data, DWORD n, DWORD* got, void*) {
    auto it = g_world->open.find(reinterpret_cast<uintptr_t>(h));
    if (it == g_world->open.end()) return 0;
    DWORD total = 0;
    while (total < n) {
        auto r = g_world->vfs.read(it->second, std::span<u8>(static_cast<u8*>(data) + total, n - total));
        if (r.is_err() || r.value() == 0) break;
        total += static_cast<DWORD>(r.value());
    }
    if (got) *got = total;
    return 1;
}

BOOL urshim_CloseHandle(void* h) {
    const auto id = reinterpret_cast<uintptr_t>(h);
    if (id == ReplayWorld::kOut) return 1;
    auto it = g_world->open.find(id);
    if (it == g_world->open.end()) return 0;
    (void)g_world->vfs.close(it->second);
    g_world->open.erase(it);
    return 1;
}

BOOL urshim_SetFileAttributesW(const wchar_t* name, DWORD attrs) {
    return g_world->vfs.set_attributes(narrow(reinterpret_cast<const uint16_t*>(name)), attrs).is_ok();
}

BOOL urshim_CreateDirectoryW(const wchar_t* name, void*) {
    (void)g_world->vfs.create_dir(narrow(reinterpret_cast<const uint16_t*>(name)));
    return 1;
}

DWORD urshim_GetTempPathW(DWORD n, wchar_t* buf) {
    static const uint16_t kTemp[] = {'C', ':', '\\', 0};
    auto* out = reinterpret_cast<uint16_t*>(buf);
    for (DWORD i = 0; i < 4 && i < n; ++i) out[i] = kTemp[i];
    return 3;
}

void urshim_SetLastError(DWORD e) { set_last_error(e); }
DWORD urshim_GetLastError() { return get_last_error(); }

wchar_t* urshim_GetCommandLineW() {
    static uint16_t cmd[] = {'p', ' ', 'O', 'U', 'T', 0};
    return reinterpret_cast<wchar_t*>(cmd);
}

void* urshim_BeginUpdateResourceW(const wchar_t* name, BOOL del) {
    g_world->g.cursor = GuestCall::kData;
    const u64 r = g_world->g.call(g_world->e("BeginUpdateResourceW"),
                                  {guest_wide(reinterpret_cast<const uint16_t*>(name)), static_cast<u64>(del)});
    return reinterpret_cast<void*>(static_cast<uintptr_t>(r));
}

void* urshim_BeginUpdateResourceA(const char* name, BOOL del) {
    g_world->g.cursor = GuestCall::kData;
    const u64 r = g_world->g.call(g_world->e("BeginUpdateResourceA"),
                                  {name ? g_world->g.str(name) : 0, static_cast<u64>(del)});
    return reinterpret_cast<void*>(static_cast<uintptr_t>(r));
}

BOOL urshim_UpdateResourceW(void* h, const wchar_t* type, const wchar_t* name, uint16_t lang, const void* data, DWORD cb) {
    g_world->g.cursor = GuestCall::kData;
    const u64 t = guest_res_wide(reinterpret_cast<const uint16_t*>(type));
    const u64 n = guest_res_wide(reinterpret_cast<const uint16_t*>(name));
    const u64 d = guest_data(data, cb);
    return static_cast<BOOL>(g_world->g.call(g_world->e("UpdateResourceW"),
                                             {reinterpret_cast<uintptr_t>(h), t, n, lang, d, cb}));
}

BOOL urshim_UpdateResourceA(void* h, const char* type, const char* name, uint16_t lang, const void* data, DWORD cb) {
    g_world->g.cursor = GuestCall::kData;
    const u64 t = guest_res_ansi(type);
    const u64 n = guest_res_ansi(name);
    const u64 d = guest_data(data, cb);
    return static_cast<BOOL>(g_world->g.call(g_world->e("UpdateResourceA"),
                                             {reinterpret_cast<uintptr_t>(h), t, n, lang, d, cb}));
}

BOOL urshim_EndUpdateResourceW(void* h, BOOL discard) {
    return static_cast<BOOL>(g_world->g.call(g_world->e("EndUpdateResourceW"),
                                             {reinterpret_cast<uintptr_t>(h), static_cast<u64>(discard)}));
}

BOOL urshim_EndUpdateResourceA(void* h, BOOL discard) {
    return static_cast<BOOL>(g_world->g.call(g_world->e("EndUpdateResourceA"),
                                             {reinterpret_cast<uintptr_t>(h), static_cast<u64>(discard)}));
}

namespace {

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : text) {
        if (c == '\n') {
            if (!cur.empty() && cur.back() == '\r') cur.pop_back();
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

class UpdateResourceReplay : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        w = std::make_unique<ReplayWorld>();
        w->g.setup(GetParam());
        w->vmm = std::make_unique<VirtualMemoryManager>(w->g.memory);
        w->heap = std::make_unique<HeapManager>(*w->vmm, w->g.memory, w->handles);
        w->local = std::make_unique<GlobalLocalManager>(*w->heap);
        w->local->set_guest_64bit(GetParam());
        char tmpl[] = "/tmp/vitreo_updres_XXXXXX";
        const char* d = ::mkdtemp(tmpl);
        ASSERT_NE(d, nullptr);
        w->root = d;
        ASSERT_TRUE(w->vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(w->root)).is_ok());
        w->files = std::make_unique<FileManager>(w->vfs, w->handles, w->g.memory);
        w->k32 = std::make_unique<Kernel32ExtManager>(w->g.memory, w->vfs);
        w->k32->set_file_manager(w->files.get());
        w->k32->set_global_local_manager(w->local.get());
        w->exports = create_kernel32_ext_thunks(*w->k32);
        g_world = w.get();
    }
    void TearDown() override {
        g_world = nullptr;
        std::error_code ec;
        std::filesystem::remove_all(w->root, ec);
    }
    std::unique_ptr<ReplayWorld> w;
};

TEST_P(UpdateResourceReplay, TranscriptMatchesWindows) {
    const bool x64 = GetParam();
    EXPECT_EQ(w->e("BeginUpdateResourceW").stdcall_bytes, 8);
    EXPECT_EQ(w->e("BeginUpdateResourceA").stdcall_bytes, 8);
    EXPECT_EQ(w->e("UpdateResourceW").stdcall_bytes, 24);
    EXPECT_EQ(w->e("UpdateResourceA").stdcall_bytes, 24);
    EXPECT_EQ(w->e("EndUpdateResourceW").stdcall_bytes, 8);
    EXPECT_EQ(w->e("EndUpdateResourceA").stdcall_bytes, 8);
    run_update_resource_probe();
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/update_resource_probe" + (x64 ? "64" : "32") +
                     ".expected", std::ios::binary);
    ASSERT_TRUE(in.good());
    const std::string expected_text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::string> expected = lines_of(expected_text);
    std::vector<std::string> got = lines_of(w->transcript);
    ASSERT_FALSE(expected.empty());
    ASSERT_FALSE(got.empty());
    // The banner names the probe build's bitness; the replay is built once.
    expected.erase(expected.begin());
    got.erase(got.begin());
    if (x64) {
        // x64 Windows faults on a bogus update handle, so its probe skips
        // those two calls; x86 Windows (and Vitreo, both bitnesses) checks it.
        std::erase_if(got, [](const std::string& l) {
            return l.rfind("update bogus", 0) == 0 || l.rfind("end_update bogus", 0) == 0;
        });
    }
    const usize n = std::min(expected.size(), got.size());
    usize mismatches = 0;
    for (usize i = 0; i < n && mismatches < 20; ++i) {
        if (expected[i] != got[i]) {
            ADD_FAILURE() << "line " << i + 2 << "\n  windows: " << expected[i] << "\n  vitreo:  " << got[i];
            ++mismatches;
        }
    }
    EXPECT_EQ(got.size(), expected.size());
}

INSTANTIATE_TEST_SUITE_P(Bitness, UpdateResourceReplay, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
