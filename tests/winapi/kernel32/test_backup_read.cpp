/// @file test_backup_read.cpp
/// @brief BackupRead / BackupSeek against Windows 11. The cases of
///        tools/oracle_probe/backup_read_probe.c that do not involve a named
///        data stream (the capsule VFS has none) run here and print the
///        probe's own lines, which must equal Windows'
///        (tests/oracle_data/backup_read_probe{32,64}.expected).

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
#include <fstream>
#include <memory>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::wine_staples_test;

namespace {

constexpr u32 GENERIC_READ = 0x80000000u, GENERIC_WRITE = 0x40000000u;
constexpr u32 FILE_READ_ATTRIBUTES = 0x80u;
constexpr u32 OPEN_EXISTING = 3, FILE_FLAG_BACKUP_SEMANTICS = 0x02000000u;

std::string hex(u64 v, int digits) {
    static const char* d = "0123456789abcdef";
    std::string s(static_cast<usize>(digits), '0');
    for (int i = digits - 1; i >= 0; --i, v >>= 4) s[static_cast<usize>(i)] = d[v & 15];
    return s;
}

class BackupReadTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        g.setup(GetParam());
        vmm = std::make_unique<VirtualMemoryManager>(g.memory);
        heap = std::make_unique<HeapManager>(*vmm, g.memory, handles);
        local = std::make_unique<GlobalLocalManager>(*heap);
        local->set_guest_64bit(GetParam());
        char tmpl[] = "/tmp/vitreo_backup_XXXXXX";
        const char* d = ::mkdtemp(tmpl);
        ASSERT_NE(d, nullptr);
        root = d;
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root)).is_ok());
        files = std::make_unique<FileManager>(vfs, handles, g.memory);
        handles.set_close_callback([this](Handle h, HandleType type, void* object) {
            return files->on_handle_close(h, type, object);
        });
        k32 = std::make_unique<Kernel32ExtManager>(g.memory, vfs);
        k32->set_file_manager(files.get());
        k32->set_global_local_manager(local.get());
        exports = create_kernel32_ext_thunks(*k32);
        read = find_export(exports, "BackupRead");
        seek = find_export(exports, "BackupSeek");
        ASSERT_NE(read, nullptr);
        ASSERT_NE(seek, nullptr);
        std::filesystem::create_directory(root + "/dir");
        write_host("plain.bin", "abc");
        write_host("empty.bin", "");
        write_host("ten.bin", "0123456789");
        std::string big;
        for (int i = 0; i < 5000; ++i) big.push_back(static_cast<char>('a' + i % 26));
        write_host("big.bin", big);
        buf = g.alloc(65536);
        got = g.alloc(8);
        ctx = g.alloc(8);
        lo = g.alloc(4);
        hi = g.alloc(4);
        std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/backup_read_probe" +
                         (GetParam() ? "64" : "32") + ".expected");
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            expected.push_back(line);
        }
        ASSERT_GT(expected.size(), 10u);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    void write_host(const std::string& name, const std::string& data) {
        std::ofstream f(root + "/" + name, std::ios::binary);
        f << data;
    }
    Handle open(const std::string& name, u32 access, u32 flags = 0) {
        return files->create_file("C:\\" + name, access, 3, OPEN_EXISTING, flags);
    }
    u64 backup_read(Handle h, u32 n, bool abort, bool security) {
        return g.call(*read, {h, buf, n, got, abort ? 1u : 0u, security ? 1u : 0u, ctx});
    }

    /// The probe's walk(): read everything with one large buffer, then
    /// describe each stream header.
    void walk(const std::string& tag, Handle h, bool security) {
        g.put_ptr(ctx, 0);
        u32 total = 0;
        for (int calls = 1; calls <= 8; ++calls) {
            (void)g.memory.write_u32(got, 0xCCCCCCCC);
            const u64 r = g.call(*read, {h, buf + total, 65536 - total, got, 0, security ? 1u : 0u, ctx});
            const u32 e = get_last_error();
            const u32 n = g.u32_at(got);
            emit(tag + " call=" + hex(static_cast<u64>(calls), 2) + " ret=" + hex(r, 8) + " err=" + hex(e, 8) +
                 " got=" + hex(n, 8) + " ctx_nonzero=" + hex(g.ptr_at(ctx) != 0, 1));
            if (!r || n == 0) break;
            total += n;
        }
        u32 off = 0;
        while (off + 20 <= total) {
            const u32 id = g.u32_at(buf + off), attr = g.u32_at(buf + off + 4);
            const u64 size = g.memory.read_u64(buf + off + 8).value();
            const u32 ns = g.u32_at(buf + off + 16);
            std::string l = tag + " stream off=" + hex(off, 4) + " id=" + hex(id, 8) + " attr=" + hex(attr, 8) +
                            " size=" + hex(size, 8) + " namesize=" + hex(ns, 8);
            const u32 at = off + 20 + ns;
            if (id == 1) {
                l += " hex=";
                for (u32 i = 0; i < size && i < 32; ++i) l += hex(g.memory.read_u8(buf + at + i).value(), 2);
            }
            if (id == 3) {
                l += " sd_rev=" + hex(g.memory.read_u8(buf + at).value(), 2);
                l += " sd_ctrl=" + hex(g.memory.read_u16(buf + at + 2).value(), 4);
            }
            emit(l);
            off = at + static_cast<u32>(size);
            emit(tag + " next end=" + hex(off, 4));
        }
        emit(tag + " total=" + hex(total, 8));
        const auto pos = files->set_file_pointer64(h, 0, 1 /*FILE_CURRENT*/);
        emit(tag + " file_pointer=" + hex(pos.value_or(~0ull), 8));
        (void)g.memory.write_u32(got, 0xCCCCCCCC);
        const u64 r = g.call(*read, {h, 0, 0, got, 1, 0, ctx});
        emit(tag + " abort ret=" + hex(r, 8) + " err=" + hex(get_last_error(), 8) + " got=" + hex(g.u32_at(got), 8) +
             " ctx_after=" + hex(g.ptr_at(ctx) != 0, 1));
    }

    void chunked(const std::string& tag, Handle h, u32 chunk) {
        g.put_ptr(ctx, 0);
        for (int calls = 1; calls < 40; ++calls) {
            (void)g.memory.write_u32(got, 0xCCCCCCCC);
            const u64 r = backup_read(h, chunk, false, false);
            const u32 e = get_last_error();
            const u32 n = g.u32_at(got);
            std::string l = tag + " chunk=" + hex(chunk, 4) + " call=" + hex(static_cast<u64>(calls), 2) +
                            " ret=" + hex(r, 8) + " err=" + hex(e, 8) + " got=" + hex(n, 8);
            if (r && n != 0xCCCCCCCC) {
                l += " hex=";
                for (u32 i = 0; i < n && i < 64; ++i) l += hex(g.memory.read_u8(buf + i).value(), 2);
            }
            emit(l);
            if (!r || n == 0) break;
        }
        (void)backup_read(h, 0, true, false);
    }

    void seek_line(const std::string& name, Handle h, u32 l, u32 hgh) {
        (void)g.memory.write_u32(lo, 0xCCCCCCCC);
        (void)g.memory.write_u32(hi, 0xCCCCCCCC);
        const u64 r = g.call(*seek, {h, l, hgh, lo, hi, ctx});
        emit(name + " ret=" + hex(r, 8) + " err=" + hex(get_last_error(), 8) + " lo=" + hex(g.u32_at(lo), 8) +
             " hi=" + hex(g.u32_at(hi), 8));
    }
    void read_line(const std::string& name, Handle h, u32 n) {
        (void)g.memory.write_u32(got, 0xCCCCCCCC);
        const u64 r = backup_read(h, n, false, false);
        const u32 e = get_last_error();
        const u32 c = g.u32_at(got);
        std::string l = name + " ret=" + hex(r, 8) + " err=" + hex(e, 8) + " got=" + hex(c, 8);
        if (r && c != 0xCCCCCCCC) {
            l += " hex=";
            for (u32 i = 0; i < c && i < 64; ++i) l += hex(g.memory.read_u8(buf + i).value(), 2);
        }
        emit(l);
    }

    /// The line must appear in Windows' transcript.
    void emit(const std::string& line) {
        EXPECT_NE(std::find(expected.begin(), expected.end(), line), expected.end())
            << "not in Windows' transcript: " << line;
        ++emitted;
    }

    GuestCall g;
    HandleTable handles;
    std::unique_ptr<VirtualMemoryManager> vmm;
    std::unique_ptr<HeapManager> heap;
    std::unique_ptr<GlobalLocalManager> local;
    capsule::Vfs vfs;
    std::unique_ptr<FileManager> files;
    std::unique_ptr<Kernel32ExtManager> k32;
    DllExports exports;
    ExportEntry* read = nullptr;
    ExportEntry* seek = nullptr;
    std::string root;
    std::vector<std::string> expected;
    GuestAddr buf = 0, got = 0, ctx = 0, lo = 0, hi = 0;
    usize emitted = 0;
};

TEST_P(BackupReadTest, StreamsMatchWindows) {
    EXPECT_EQ(read->stdcall_bytes, 28);
    EXPECT_EQ(seek->stdcall_bytes, 24);
    Handle h = open("plain.bin", GENERIC_READ);
    walk("plain_nosec", h, false);
    (void)handles.close(h);
    h = open("empty.bin", GENERIC_READ);
    walk("empty_nosec", h, false);
    (void)handles.close(h);
    h = open("dir", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_NE(h, 0u);
    walk("dir_nosec", h, false);
    (void)handles.close(h);
    h = open("big.bin", GENERIC_READ);
    walk("big_nosec", h, false);
    (void)handles.close(h);
    h = open("plain.bin", GENERIC_READ);
    ASSERT_TRUE(files->set_file_pointer64(h, 2, 0).has_value());
    walk("plain_pointer2", h, false);
    (void)handles.close(h);
    for (u32 chunk : {1u, 7u, 19u, 20u, 21u, 24u, 25u, 4096u}) {
        h = open("plain.bin", GENERIC_READ);
        chunked("plain", h, chunk);
        (void)handles.close(h);
    }
    h = open("empty.bin", GENERIC_READ);
    chunked("empty", h, 7);
    (void)handles.close(h);
    h = open("big.bin", GENERIC_READ);
    chunked("big", h, 1000);
    (void)handles.close(h);
    EXPECT_GT(emitted, 60u);
}

TEST_P(BackupReadTest, SecurityStreamPrecedesData) {
    // The descriptor's bytes are the capsule's, not winoracle's; the stream
    // order, ids and attributes are Windows' (plain_sec, empty_sec, dir_sec).
    for (const char* name : {"plain.bin", "empty.bin", "dir"}) {
        const Handle h = open(name, GENERIC_READ, std::string(name) == "dir" ? FILE_FLAG_BACKUP_SEMANTICS : 0);
        g.put_ptr(ctx, 0);
        ASSERT_EQ(backup_read(h, 65536, false, true), 1u) << name;
        const u32 n = g.u32_at(got);
        ASSERT_GE(n, 20u);
        EXPECT_EQ(g.u32_at(buf), 3u);      // BACKUP_SECURITY_DATA
        EXPECT_EQ(g.u32_at(buf + 4), 2u);  // STREAM_CONTAINS_SECURITY
        const u32 sd = g.u32_at(buf + 8);
        EXPECT_EQ(g.memory.read_u8(buf + 20).value(), 1u);  // SECURITY_DESCRIPTOR revision
        EXPECT_NE(g.memory.read_u16(buf + 22).value() & 0x8000u, 0u);  // self-relative
        if (std::string(name) == "plain.bin") {
            ASSERT_EQ(n, 20 + sd + 23);
            EXPECT_EQ(g.u32_at(buf + 20 + sd), 1u);  // BACKUP_DATA follows
        } else {
            EXPECT_EQ(n, 20 + sd);
        }
        EXPECT_EQ(backup_read(h, 65536, false, true), 1u);
        EXPECT_EQ(g.u32_at(got), 0u);
        (void)backup_read(h, 0, true, false);
        (void)handles.close(h);
    }
}

TEST_P(BackupReadTest, SeekMatchesWindows) {
    Handle h = open("ten.bin", GENERIC_READ);
    g.put_ptr(ctx, 0);
    seek_line("seek_before_any_read", h, 4, 0);
    read_line("read_hdr20", h, 20);
    seek_line("seek_in_data_3", h, 3, 0);
    read_line("read_after_seek_2", h, 2);
    seek_line("seek_past_end_100", h, 100, 0);
    (void)backup_read(h, 0, true, false);
    (void)handles.close(h);
    h = open("ten.bin", GENERIC_READ);
    g.put_ptr(ctx, 0);
    read_line("read_hdr10", h, 10);
    seek_line("seek_mid_header", h, 2, 0);
    (void)backup_read(h, 0, true, false);
    (void)handles.close(h);
    h = open("ten.bin", GENERIC_READ);
    g.put_ptr(ctx, 0);
    read_line("read_hdr20b", h, 20);
    seek_line("seek_exact_rest_10", h, 10, 0);
    seek_line("seek_zero", h, 0, 0);
    (void)backup_read(h, 0, true, false);
    (void)handles.close(h);
    h = open("plain.bin", GENERIC_READ);
    g.put_ptr(ctx, 0);
    seek_line("seek_null_ctx_value", h, 1, 0);
    (void)handles.close(h);
}

TEST_P(BackupReadTest, ErrorsMatchWindows) {
    auto line = [&](const std::string& name, Handle h, u32 n, bool fresh_ctx = true) {
        if (fresh_ctx) g.put_ptr(ctx, 0);
        (void)g.memory.write_u32(got, 0xCCCCCCCC);
        const u64 r = backup_read(h, n, false, false);
        std::string l = name + " ret=" + hex(r, 8) + " err=" + hex(get_last_error(), 8) + " got=" + hex(g.u32_at(got), 8);
        if (fresh_ctx) l += " ctx=" + hex(g.ptr_at(ctx) != 0, 1);
        emit(l);
    };
    line("null_handle", 0, 64);
    line("invalid_handle", static_cast<Handle>(~0u), 64);
    const Handle attr = open("plain.bin", FILE_READ_ATTRIBUTES);
    line("attr_only_handle", attr, 64);
    (void)backup_read(attr, 0, true, false);
    (void)handles.close(attr);
    const Handle wr = open("plain.bin", GENERIC_WRITE);
    line("write_only_handle", wr, 64);
    (void)backup_read(wr, 0, true, false);
    (void)handles.close(wr);
    const Handle h = open("plain.bin", GENERIC_READ);
    line("size0", h, 0);
    line("after_size0", h, 64, /*fresh_ctx=*/false);
    (void)backup_read(h, 0, true, false);
    g.put_ptr(ctx, 0);
    (void)g.memory.write_u32(got, 0xCCCCCCCC);
    const u64 r = backup_read(h, 0, true, false);
    emit("abort_null_ctx ret=" + hex(r, 8) + " err=" + hex(get_last_error(), 8) + " got=" + hex(g.u32_at(got), 8));
    (void)handles.close(h);
}

INSTANTIATE_TEST_SUITE_P(Bitness, BackupReadTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
