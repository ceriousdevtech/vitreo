// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_crt_stdio_stream_open.cpp
/// @brief FILE-object buffer cells, fopen failures and modes, and _filelength64

#include "crt_stdio_test_fixture.hpp"
#include "winapi/msvcrt/io/crt_stdio_buffer.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"

#include <map>
#include <thread>

TEST_F(CrtStdioTest, UcrtVfsStreamsExposeMappedBufferCells) {
    constexpr GuestAddr stack = 0x10000;
    constexpr GuestAddr path = 0x10200;
    constexpr GuestAddr mode = 0x10300;
    constexpr GuestAddr base_out = 0x10400;
    constexpr GuestAddr pointer_out = 0x10404;
    constexpr GuestAddr count_out = 0x10408;

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        stack, 0x10000, MemoryProtection::ReadWrite).is_ok());
    CrtDataBlock crt_data;
    ASSERT_TRUE(crt_data.initialize(memory));
    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive(
        'C', std::make_unique<capsule::HostFileSystem>(
                 ::getenv("TMPDIR") ? ::getenv("TMPDIR") : "/tmp")).is_ok());
    CrtMemoryManager memory_manager(memory);
    DllExports exports =
        create_crt_stdio_thunks(
            mgr, vfs, memory_manager, crt_data,
            crt_stdio_buffer::Layout::UcrtOpaque32);

    const auto find_export = [&exports](std::string_view name) {
        return std::find_if(
            exports.entries.begin(), exports.entries.end(),
            [name](const ExportEntry& candidate) {
                return candidate.name == name;
            });
    };
    const auto fsopen = find_export("_fsopen");
    const auto pointers = find_export("_get_stream_buffer_pointers");
    const auto close = find_export("fclose");
    ASSERT_NE(fsopen, exports.entries.end());
    ASSERT_NE(pointers, exports.entries.end());
    ASSERT_NE(close, exports.entries.end());

    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack;
    Marshaler marshaler{memory};
    marshaler.attach_cpu(cpu);
    ASSERT_TRUE(marshaler.write_ansi_string(
        path, "C:\\vitreo_stdio_test_stream_cells").is_ok());
    ASSERT_TRUE(marshaler.write_ansi_string(mode, "wb").is_ok());
    ASSERT_TRUE(memory.write_u32(stack + 4, path).is_ok());
    ASSERT_TRUE(memory.write_u32(stack + 8, mode).is_ok());
    ASSERT_TRUE(memory.write_u32(stack + 12, 0x40).is_ok());
    fsopen->handler(marshaler);
    const GuestAddr stream = cpu.gpr.rax;
    ASSERT_NE(stream, 0u);

    ASSERT_TRUE(memory.write_u32(stack + 4, static_cast<u32>(stream)).is_ok());
    ASSERT_TRUE(memory.write_u32(stack + 8, base_out).is_ok());
    ASSERT_TRUE(memory.write_u32(stack + 12, pointer_out).is_ok());
    ASSERT_TRUE(memory.write_u32(stack + 16, count_out).is_ok());
    pointers->handler(marshaler);
    EXPECT_EQ(cpu.gpr.rax, 0u);
    EXPECT_EQ(memory.read_u32(base_out).value(),
              stream + CrtDataBlock::ACRT_BASE_OFFSET);
    EXPECT_EQ(memory.read_u32(pointer_out).value(),
              stream + CrtDataBlock::ACRT_PTR_OFFSET);
    EXPECT_EQ(memory.read_u32(count_out).value(),
              stream + CrtDataBlock::ACRT_COUNT_OFFSET);
    const u32 base = memory.read_u32(
        stream + CrtDataBlock::ACRT_BASE_OFFSET).value_or(0);
    EXPECT_NE(base, 0u);
    EXPECT_EQ(memory.read_u32(
                  stream + CrtDataBlock::ACRT_PTR_OFFSET).value_or(0), base);
    EXPECT_EQ(memory.read_u32(
                  stream + CrtDataBlock::ACRT_COUNT_OFFSET).value_or(1), 0u);
    ASSERT_TRUE(memory.write_u32(stack + 4, static_cast<u32>(stream)).is_ok());
    close->handler(marshaler);
    EXPECT_EQ(cpu.gpr.rax, 0u);
}

// A FILE object comes from crt_malloc, which recycles freed guest blocks. The
// x64 MSVC STL filebuf reads the ptr/base cells from _get_stream_buffer_pointers
// as 8-byte pointers and memcpy's into *ptr whenever the count cell is
// positive, so stale bytes from the block's previous occupant became a wild
// write into Ark's .text. Poison a same-sized block, free it, and open.
TEST_F(CrtStdioTest, UcrtVfsStreamCellsStartZeroOnRecycledBlock) {
    constexpr GuestAddr stack = 0x10000;
    constexpr GuestAddr path = 0x10200;
    constexpr GuestAddr mode = 0x10300;

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        stack, 0x10000, MemoryProtection::ReadWrite).is_ok());
    CrtDataBlock crt_data;
    ASSERT_TRUE(crt_data.initialize(memory));
    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive(
        'C', std::make_unique<capsule::HostFileSystem>(
                 ::getenv("TMPDIR") ? ::getenv("TMPDIR") : "/tmp")).is_ok());
    CrtMemoryManager memory_manager(memory);
    DllExports exports =
        create_crt_stdio_thunks(
            mgr, vfs, memory_manager, crt_data,
            crt_stdio_buffer::Layout::UcrtOpaque32);
    const auto find_export = [&exports](std::string_view name) {
        return std::find_if(
            exports.entries.begin(), exports.entries.end(),
            [name](const ExportEntry& candidate) {
                return candidate.name == name;
            });
    };
    const auto fopen_entry = find_export("fopen");
    const auto close = find_export("fclose");
    ASSERT_NE(fopen_entry, exports.entries.end());
    ASSERT_NE(close, exports.entries.end());

    // Poison a block of the FILE object's size class and free it so the next
    // stream allocation recycles it (reuse is the default).
    const GuestAddr poisoned =
        memory_manager.crt_malloc(crt_stdio_buffer::kStreamObjectBytes);
    ASSERT_NE(poisoned, 0u);
    for (u64 off = 0; off < crt_stdio_buffer::kStreamObjectBytes; off += 8) {
        ASSERT_TRUE(memory.write_u64(poisoned + off,
                                     0x6d61472f6d61472fULL).is_ok());
    }
    memory_manager.crt_free(poisoned);

    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack;
    Marshaler marshaler{memory};
    marshaler.attach_cpu(cpu);
    ASSERT_TRUE(marshaler.write_ansi_string(
        path, "C:\\vitreo_stdio_test_recycled_cells").is_ok());
    ASSERT_TRUE(marshaler.write_ansi_string(mode, "wb").is_ok());
    ASSERT_TRUE(memory.write_u32(stack + 4, path).is_ok());
    ASSERT_TRUE(memory.write_u32(stack + 8, mode).is_ok());
    fopen_entry->handler(marshaler);
    const GuestAddr stream = cpu.gpr.rax;
    ASSERT_NE(stream, 0u);
    EXPECT_EQ(stream, poisoned) << "expected the freed block to be recycled";

    const u64 ptr = memory.read_u64(
        stream + CrtDataBlock::ACRT_PTR_OFFSET).value_or(~0ULL);
    const u64 base = memory.read_u64(
        stream + CrtDataBlock::ACRT_BASE_OFFSET).value_or(~0ULL);
    EXPECT_EQ(ptr >> 32, 0u) << "stale high dword in the 8-byte ptr cell";
    EXPECT_EQ(base >> 32, 0u) << "stale high dword in the 8-byte base cell";
    EXPECT_EQ(ptr, base);
    EXPECT_EQ(memory.read_u32(
                  stream + CrtDataBlock::ACRT_COUNT_OFFSET).value_or(1), 0u);
    // Every other cell (lock, magic, pushback, eof) must be clean too, apart
    // from the fields the open itself sets.
    for (u64 off = 0x18; off < 0x20; off += 4) {
        EXPECT_EQ(memory.read_u32(stream + off).value_or(1), 0u) << off;
    }

    ASSERT_TRUE(memory.write_u32(stack + 4, static_cast<u32>(stream)).is_ok());
    close->handler(marshaler);
    EXPECT_EQ(cpu.gpr.rax, 0u);
}

// A legacy msvcrt stream past the 20-entry _iob is a VC CRT _FILEX: FILE then
// its stream lock. mingw-w64 binaries link their own _lock_file (msvcrt.dll
// exports none) and EnterCriticalSection that lock themselves, so it must be
// a live, free CRITICAL_SECTION even when the stream object recycles a dirty
// heap block. Expected contents: tests/oracle_data/crt_filex_lock_probe{32,64}
// .expected ("heap" rows: DebugInfo -1, LockCount -1, RecursionCount 0,
// OwningThread 0, LockSemaphore 0, SpinCount 0xfa0). VLC's config save hung
// in EnterCriticalSection on a zeroed lock whose tail overlapped the next block.
TEST_F(CrtStdioTest, LegacyStreamsCarryAFreeFilexLockBothBitnesses) {
    for (const bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        constexpr GuestAddr stack = 0x10000, path = 0x10200, mode = 0x10300;
        GuestMemory memory;
        ASSERT_TRUE(memory.map_region(stack, 0x10000, MemoryProtection::ReadWrite).is_ok());
        CrtDataBlock crt_data;
        ASSERT_TRUE(crt_data.initialize(memory));
        capsule::Vfs vfs;
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(
            ::getenv("TMPDIR") ? ::getenv("TMPDIR") : "/tmp")).is_ok());
        CrtMemoryManager memory_manager(memory);
        DllExports exports = create_crt_stdio_thunks(
            mgr, vfs, memory_manager, crt_data, crt_stdio_buffer::Layout::LegacyIobuf32);
        const auto find_export = [&exports](std::string_view name) {
            return std::find_if(exports.entries.begin(), exports.entries.end(),
                                [name](const ExportEntry& e) { return e.name == name; });
        };
        const auto fopen_entry = find_export("fopen");
        const auto fdopen_entry = find_export("_fdopen");
        const auto open_entry = find_export("_open");
        const auto close = find_export("fclose");
        ASSERT_NE(fopen_entry, exports.entries.end());
        ASSERT_NE(fdopen_entry, exports.entries.end());
        ASSERT_NE(open_entry, exports.entries.end());
        ASSERT_NE(close, exports.entries.end());

        // A dirty block of the stream object's size class, recycled by the open.
        const GuestAddr poisoned = memory_manager.crt_malloc(crt_stdio_buffer::kStreamObjectBytes);
        ASSERT_NE(poisoned, 0u);
        for (u64 off = 0; off < crt_stdio_buffer::kStreamObjectBytes; off += 8) {
            ASSERT_TRUE(memory.write_u64(poisoned + off, 0x00000000009a0c80ULL).is_ok());
        }
        memory_manager.crt_free(poisoned);

        cpu::CpuState cpu;
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = stack;
        Marshaler marshaler{memory};
        marshaler.attach_cpu(cpu);
        const auto set_args = [&](u64 a0, u64 a1) {
            if (x64) {
                cpu.gpr.rcx = a0;
                cpu.gpr.rdx = a1;
            } else {
                ASSERT_TRUE(memory.write_u32(stack + 4, static_cast<u32>(a0)).is_ok());
                ASSERT_TRUE(memory.write_u32(stack + 8, static_cast<u32>(a1)).is_ok());
            }
        };
        ASSERT_TRUE(marshaler.write_ansi_string(path, "C:\\vitreo_stdio_test_filex_lock").is_ok());
        ASSERT_TRUE(marshaler.write_ansi_string(mode, "wb").is_ok());
        set_args(path, mode);
        fopen_entry->handler(marshaler);
        const GuestAddr binary_stream = cpu.gpr.rax;
        ASSERT_NE(binary_stream, 0u);
        EXPECT_EQ(binary_stream, poisoned) << "expected the dirty block to be recycled";

        // _fdopen (how VLC's vlc_fopen opens its config) builds the same object.
        // A second descriptor on the same file from _open(_O_RDWR); the unit
        // harness has no kernel-handle wiring for _dup.
        constexpr u64 kORdWr = 0x0002;
        set_args(path, kORdWr);
        open_entry->handler(marshaler);
        const u64 fd = cpu.gpr.rax;
        ASSERT_NE(static_cast<i32>(fd), -1);
        ASSERT_TRUE(marshaler.write_ansi_string(mode, "r+t").is_ok());
        set_args(fd, mode);
        fdopen_entry->handler(marshaler);
        const GuestAddr text_stream = cpu.gpr.rax;
        ASSERT_NE(text_stream, 0u);

        const CsLayout& cs = x64 ? cs_layout_64 : cs_layout_32;
        const GuestAddr file_bytes = x64 ? 0x30 : 0x20;  // .expected sizeof_file
        ASSERT_EQ(cs.size, x64 ? 0x28u : 0x18u);          // .expected sizeof_cs
        const u64 no_debug = x64 ? ~u64{0} : u64{0xFFFFFFFFu};
        CriticalSectionManager sections(memory);
        sections.note_bitness(x64);
        for (const GuestAddr stream : {binary_stream, text_stream}) {
            const GuestAddr lock = stream + file_bytes;
            const auto ptr_at = [&](u32 off) {
                return x64 ? memory.read_u64(lock + off).value_or(1)
                           : u64{memory.read_u32(lock + off).value_or(1)};
            };
            EXPECT_EQ(ptr_at(cs.off_debug_info), no_debug);
            EXPECT_EQ(memory.read_u32(lock + cs.off_lock_count).value_or(0), 0xFFFFFFFFu);
            EXPECT_EQ(memory.read_u32(lock + cs.off_recursion_count).value_or(1), 0u);
            EXPECT_EQ(ptr_at(cs.off_owning_thread), 0u);
            EXPECT_EQ(ptr_at(cs.off_lock_semaphore), 0u);
            EXPECT_EQ(ptr_at(cs.off_spin_count), 0xFA0u);
            // What mingw-w64's _lock_file / _unlock_file do with it.
            EXPECT_TRUE(sections.try_enter(lock)) << "stream lock is not free";
            EXPECT_EQ(memory.read_u32(lock + cs.off_lock_count).value_or(0), 0xFFFFFFFEu);
            sections.leave(lock);
            EXPECT_EQ(memory.read_u32(lock + cs.off_lock_count).value_or(0), 0xFFFFFFFFu);
            set_args(stream, 0);
            close->handler(marshaler);
            EXPECT_EQ(cpu.gpr.rax, 0u);
        }
    }
}

// msvcrt _lock/_unlock: one recursive lock per number, owned by the caller.
// mingw-w64's _lock_file takes _lock(16 + i) for _iob[i] (_STREAM_LOCKS = 16).
TEST_F(CrtStdioTest, CrtLockNumbersAreRecursiveAndExcludeOtherThreads) {
    GuestMemory memory;
    constexpr GuestAddr stack = 0x10000;
    ASSERT_TRUE(memory.map_region(stack, 0x10000, MemoryProtection::ReadWrite).is_ok());
    CrtMemoryManager memory_manager(memory);
    DllExports exports = create_crt_memory_thunks(memory_manager);
    const auto find_export = [&exports](std::string_view name) {
        return std::find_if(exports.entries.begin(), exports.entries.end(),
                            [name](const ExportEntry& e) { return e.name == name; });
    };
    const auto lock = find_export("_lock");
    const auto unlock = find_export("_unlock");
    ASSERT_NE(lock, exports.entries.end());
    ASSERT_NE(unlock, exports.entries.end());
    const auto call = [&](const ExportEntry& entry, i32 number) {
        cpu::CpuState cpu;
        cpu.init_long_mode();
        cpu.gpr.rsp = stack + 0x8000;
        cpu.gpr.rcx = static_cast<u32>(number);
        Marshaler m{memory};
        m.attach_cpu(cpu);
        entry.handler(m);
    };
    constexpr i32 kStdoutStreamLock = 16 + 1;
    call(*lock, kStdoutStreamLock);
    call(*lock, kStdoutStreamLock);  // recursive for the owner
    std::atomic<bool> other_entered{false};
    std::thread other([&] {
        call(*lock, kStdoutStreamLock);
        other_entered.store(true);
        call(*unlock, kStdoutStreamLock);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(other_entered.load()) << "_lock did not exclude another thread";
    call(*unlock, kStdoutStreamLock);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_FALSE(other_entered.load()) << "one _unlock released a twice-taken lock";
    call(*unlock, kStdoutStreamLock);
    other.join();
    EXPECT_TRUE(other_entered.load());
    // A different number is a different lock.
    call(*lock, kStdoutStreamLock);
    std::thread([&] { call(*lock, 16 + 2); call(*unlock, 16 + 2); }).join();
    call(*unlock, kStdoutStreamLock);
}

TEST_F(CrtStdioTest, FailedFopenReportsGuestErrnoForMissingFileAndDirectory) {
    constexpr GuestAddr stack = 0x10000, path = 0x10200, mode = 0x10600;
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(stack, 0x10000, MemoryProtection::ReadWrite).is_ok());
    CrtDataBlock crt_data;
    ASSERT_TRUE(crt_data.initialize(memory));
    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(
        ::getenv("TMPDIR") ? ::getenv("TMPDIR") : "/tmp")).is_ok());
    CrtMemoryManager memory_manager(memory);
    auto exports = create_crt_stdio_thunks(mgr, vfs, memory_manager, crt_data);
    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.gpr.rsp = stack;
    Marshaler m{memory};
    m.attach_cpu(cpu);
    for (const char* name : {"fopen", "_wfopen"}) {
        auto entry = std::find_if(exports.entries.begin(), exports.entries.end(),
            [name](const ExportEntry& e) { return e.name == name; });
        ASSERT_NE(entry, exports.entries.end());
        for (const char* suffix : {"missing", "missing/child"}) {
            const std::string filename = "C:\\vitreo_absent_" +
                std::to_string(::getpid()) + "_" + suffix;
            if (name[0] == '_') {
                ASSERT_TRUE(m.write_wide_string(path, filename).is_ok());
                ASSERT_TRUE(m.write_wide_string(mode, "rb").is_ok());
            } else {
                ASSERT_TRUE(m.write_ansi_string(path, filename).is_ok());
                ASSERT_TRUE(m.write_ansi_string(mode, "rb").is_ok());
            }
            ASSERT_TRUE(memory.write_u32(stack + 4, path).is_ok());
            ASSERT_TRUE(memory.write_u32(stack + 8, mode).is_ok());
            ASSERT_TRUE(memory.write_u32(memory_manager.errno_addr(), 0x1234).is_ok());
            entry->handler(m);
            EXPECT_EQ(cpu.gpr.rax, 0u);
            EXPECT_EQ(memory.read_u32(memory_manager.errno_addr()).value(), 2u);
        }
    }
}

TEST_F(CrtStdioTest, Filelength64PreservesOffsetAndValidatesDescriptorsBothAbis) {
    // On Windows: length 0x100000003, errno preserved, offset 7;
    // closed fd returns -1, errno EBADF (9), invalid handler called once.
    const auto host_path = tmp_path("length64");
    { std::ofstream f(host_path); }
    std::filesystem::resize_file(host_path, 0x100000003ull);
    for (bool x64 : {false, true}) {
        GuestMemory memory;
        ASSERT_TRUE(memory.map_region(0x10000, 0x10000, MemoryProtection::ReadWrite).is_ok());
        CrtDataBlock data;
        ASSERT_TRUE(data.initialize(memory));
        capsule::Vfs vfs;
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(
            std::filesystem::path(host_path).parent_path())).is_ok());
        CrtMemoryManager mm(memory);
        auto exports = create_crt_stdio_thunks(mgr, vfs, mm, data);
        cpu::CpuState cpu;
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = 0x18000;
        Marshaler m(memory);m.attach_cpu(cpu);
        const auto call = [&](const char* name, std::initializer_list<u64> args) {
            auto e = std::find_if(exports.entries.begin(), exports.entries.end(),
                [name](const ExportEntry& entry) { return entry.name == name; });
            EXPECT_NE(e, exports.entries.end());
            if (e == exports.entries.end()) return u64{0};
            usize i = 0;
            for (u64 a : args) {
                if (x64) {
                    if (i == 0) cpu.gpr.rcx = a;
                    if (i == 1) cpu.gpr.rdx = a;
                    if (i == 2) cpu.gpr.r8 = a;
                    if (i == 3) cpu.gpr.r9 = a;
                } else (void)memory.write_u32(0x18004 + i * 4, static_cast<u32>(a));
                ++i;
            }
            e->handler(m);
            return cpu.gpr.rax;
        };
        ASSERT_TRUE(m.write_ansi_string(0x11000, "C:\\" + std::filesystem::path(host_path).filename().string()).is_ok());
        const auto fd = call("_open", {0x11000, 0, 0});
        ASSERT_NE(static_cast<u32>(fd), ~u32{0});
        EXPECT_EQ(call("_lseek", {fd, 7, 0}), 7u);
        mm.set_errno(0x1234);
        call("_filelengthi64", {fd});
        const u64 length = x64 ? cpu.gpr.rax : (cpu.gpr.rax & 0xffffffffu) | (cpu.gpr.rdx << 32);
        EXPECT_EQ(length, 0x100000003ull);
        EXPECT_EQ(mm.get_errno(), 0x1234u);
        EXPECT_EQ(call("_lseek", {fd, 0, 1}), 7u);
        call("_close", {fd});
        unsigned invalid_calls = 0;
        mm.exchange_invalid_parameter_handler(0x12000);
        mm.set_guest_caller([&](GuestAddr, const u64*, usize) -> u64 { ++invalid_calls; return 0; });
        call("_filelengthi64", {fd});
        EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), ~u32{0});
        if (!x64) EXPECT_EQ(static_cast<u32>(cpu.gpr.rdx), ~u32{0});
        EXPECT_EQ(mm.get_errno(), 9u);
        EXPECT_EQ(invalid_calls, 1u);
    }
    std::filesystem::remove(host_path);
}

// crt_ucrt_io_probe.expected fopen_a "abcde":
// every write on an "a"/"a+" stream lands at EOF even after fseek(0,SEEK_SET).
TEST_F(CrtStdioTest, FopenAppendSeeksToEofBeforeEveryWrite) {
    const auto host_dir = ::getenv("TMPDIR") ? ::getenv("TMPDIR") : "/tmp";
    const std::string leaf =
        "vitreo_fopen_a_" + std::to_string(static_cast<long long>(::getpid())) +
        ".txt";
    const std::filesystem::path host_path =
        std::filesystem::path(host_dir) / leaf;
    {
        std::ofstream out(host_path, std::ios::binary);
        out << "abc";
    }

    constexpr GuestAddr kStack = 0x10000;
    constexpr GuestAddr kPath = 0x10200;
    constexpr GuestAddr kMode = 0x10600;
    constexpr GuestAddr kBuf = 0x10800;
    GuestMemory memory;
    ASSERT_TRUE(
        memory.map_region(kStack, 0x10000, MemoryProtection::ReadWrite).is_ok());
    CrtDataBlock crt_data;
    ASSERT_TRUE(crt_data.initialize(memory));
    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive(
                      'C',
                      std::make_unique<capsule::HostFileSystem>(host_dir))
                    .is_ok());
    CrtMemoryManager memory_manager(memory);
    auto exports = create_crt_stdio_thunks(
        mgr, vfs, memory_manager, crt_data,
        crt_stdio_buffer::Layout::UcrtOpaque32);
    const auto find_export = [&exports](std::string_view name) {
        return std::find_if(
            exports.entries.begin(), exports.entries.end(),
            [name](const ExportEntry& e) { return e.name == name; });
    };
    auto* fopen_e = &*find_export("fopen");
    auto* fwrite_e = &*find_export("fwrite");
    auto* fseek_e = &*find_export("fseek");
    auto* fclose_e = &*find_export("fclose");
    ASSERT_NE(find_export("fopen"), exports.entries.end());
    ASSERT_NE(find_export("fwrite"), exports.entries.end());
    ASSERT_NE(find_export("fseek"), exports.entries.end());
    ASSERT_NE(find_export("fclose"), exports.entries.end());

    cpu::CpuState cpu;
    cpu.init_long_mode();
    cpu.gpr.rsp = kStack + 0x800;
    Marshaler m{memory};
    m.attach_cpu(cpu);

    const std::string guest_path = "C:\\" + leaf;
    ASSERT_TRUE(m.write_ansi_string(kPath, guest_path).is_ok());
    ASSERT_TRUE(m.write_ansi_string(kMode, "a").is_ok());
    ASSERT_TRUE(m.write_ansi_string(kBuf, "d").is_ok());
    cpu.gpr.rcx = kPath;
    cpu.gpr.rdx = kMode;
    fopen_e->handler(m);
    const GuestAddr stream = cpu.gpr.rax;
    ASSERT_NE(stream, 0u);

    // fwrite("d")
    cpu.gpr.rcx = kBuf;
    cpu.gpr.rdx = 1;
    cpu.gpr.r8 = 1;
    cpu.gpr.r9 = stream;
    fwrite_e->handler(m);
    EXPECT_EQ(cpu.gpr.rax, 1u);

    // fseek(f, 0, SEEK_SET) then fwrite("e") must still append.
    cpu.gpr.rcx = stream;
    cpu.gpr.rdx = 0;
    cpu.gpr.r8 = 0;
    fseek_e->handler(m);
    ASSERT_TRUE(m.write_ansi_string(kBuf, "e").is_ok());
    cpu.gpr.rcx = kBuf;
    cpu.gpr.rdx = 1;
    cpu.gpr.r8 = 1;
    cpu.gpr.r9 = stream;
    fwrite_e->handler(m);
    EXPECT_EQ(cpu.gpr.rax, 1u);

    cpu.gpr.rcx = stream;
    fclose_e->handler(m);

    std::ifstream in(host_path, std::ios::binary);
    std::string body((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    EXPECT_EQ(body, "abcde");
    std::filesystem::remove(host_path);
}

// msvcrt: a text stream _fdopen'd over a descriptor _open created with
// _O_CREAT|_O_WRONLY|_O_TRUNC takes writes; fflush succeeds, ferror stays 0
// and the file holds the text with LF -> CR LF (Learn: _fdopen, fflush,
// ferror; _O_TEXT translation). VLC saves vlcrc exactly this way and asks its
// first-run privacy question again whenever ferror reports a failure.
TEST_F(CrtStdioTest, FdopenTextStreamOverCreatedFileWritesAndFlushesBothBitnesses) {
    const auto host_path = tmp_path("fdopen_wt");
    std::filesystem::remove(host_path);
    for (bool x64 : {false, true}) {
        SCOPED_TRACE(x64 ? "x64" : "x86");
        GuestMemory memory;
        ASSERT_TRUE(memory.map_region(0x10000, 0x10000, MemoryProtection::ReadWrite).is_ok());
        CrtDataBlock data;
        ASSERT_TRUE(data.initialize(memory));
        capsule::Vfs vfs;
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(
            std::filesystem::path(host_path).parent_path())).is_ok());
        CrtMemoryManager mm(memory);
        auto exports = create_crt_stdio_thunks(mgr, vfs, mm, data);
        cpu::CpuState cpu;
        if (x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = 0x18000;
        Marshaler m(memory); m.attach_cpu(cpu);
        const auto call = [&](const char* name, std::initializer_list<u64> args) {
            auto e = std::find_if(exports.entries.begin(), exports.entries.end(),
                [name](const ExportEntry& entry) { return entry.name == name; });
            EXPECT_NE(e, exports.entries.end()) << name;
            if (e == exports.entries.end()) return u64{0};
            usize i = 0;
            for (u64 a : args) {
                if (x64) {
                    if (i == 0) cpu.gpr.rcx = a;
                    if (i == 1) cpu.gpr.rdx = a;
                    if (i == 2) cpu.gpr.r8 = a;
                    if (i == 3) cpu.gpr.r9 = a;
                } else (void)memory.write_u32(0x18004 + i * 4, static_cast<u32>(a));
                ++i;
            }
            e->handler(m);
            return x64 ? cpu.gpr.rax : (cpu.gpr.rax & 0xffffffffu);
        };
        std::filesystem::remove(host_path);
        ASSERT_TRUE(m.write_ansi_string(0x11000, "C:\\" + std::filesystem::path(host_path).filename().string()).is_ok());
        ASSERT_TRUE(m.write_ansi_string(0x11400, "wt").is_ok());
        ASSERT_TRUE(m.write_ansi_string(0x11500, "[core]\n").is_ok());
        constexpr u64 kCreateWriteTrunc = 0x0100 | 0x0001 | 0x0200;  // _O_CREAT|_O_WRONLY|_O_TRUNC
        constexpr u64 kReadWritePerm = 0x0100 | 0x0080;              // _S_IREAD|_S_IWRITE
        const u64 fd = call("_open", {0x11000, kCreateWriteTrunc, kReadWritePerm});
        ASSERT_NE(static_cast<u32>(fd), ~u32{0});
        const u64 stream = call("_fdopen", {fd, 0x11400});
        ASSERT_NE(stream, 0u);
        EXPECT_NE(static_cast<u32>(call("fputs", {0x11500, stream})), ~u32{0});
        // fwrite("x=1\n") (6 bytes incl. two spaces): the write path that
        // checks the stream's access.
        ASSERT_TRUE(m.write_ansi_string(0x11600, "x = 1\n").is_ok());
        EXPECT_EQ(static_cast<u32>(call("fwrite", {0x11600, 1, 6, stream})), 6u);
        EXPECT_EQ(static_cast<u32>(call("ferror", {stream})), 0u);
        EXPECT_EQ(static_cast<u32>(call("fflush", {stream})), 0u);
        EXPECT_EQ(static_cast<u32>(call("ferror", {stream})), 0u);
        EXPECT_EQ(static_cast<u32>(call("fclose", {stream})), 0u);
        std::ifstream in(host_path, std::ios::binary);
        const std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(body, "[core]\r\nx = 1\r\n");
    }
    std::filesystem::remove(host_path);
}

// A 64-bit process's heap lies above 4 GB, so a FILE* and its buffer are
// 64-bit pointers there: every stream call takes them whole, and the x64
// struct _iobuf keeps _ptr at 0, _cnt at 8, _base at 16, _flag at 24 and _file
// at 28 (msvcrt.dll). fopen used to fail with ENOMEM for such a heap, and the
// Sentry crash reporter of a game recursed on the failure until its stack ended.
TEST_F(CrtStdioTest, StreamsOfAHeapAboveFourGigabytes) {
    using crt_stdio_buffer::Layout;
    const std::string host_path = tmp_path("high_heap");
    for (const Layout family : {Layout::LegacyIobuf32, Layout::UcrtOpaque32}) {
        SCOPED_TRACE(family == Layout::UcrtOpaque32 ? "ucrt" : "msvcrt");
        constexpr GuestAddr stack = 0x10000, data = 0x14000;
        constexpr GuestAddr heap = 0x1'2000'0000ull;
        constexpr u64 heap_bytes = 0x200000;
        GuestMemory memory;
        ASSERT_TRUE(memory.map_region(stack, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(heap, heap_bytes, MemoryProtection::ReadWrite).is_ok());
        CrtDataBlock crt_data;
        ASSERT_TRUE(crt_data.initialize(memory));
        capsule::Vfs vfs;
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(
            ::getenv("TMPDIR") ? ::getenv("TMPDIR") : "/tmp")).is_ok());
        CrtMemoryManager memory_manager(memory);
        std::map<u64, u64> blocks;
        u64 next = heap + 0x10;
        CrtMemoryManager::Win32HeapOps ops;
        ops.alloc = [&](u64 size, u32) -> u64 {
            const u64 at = next;
            next += (size + 31) & ~u64{15};
            if (next > heap + heap_bytes) return 0;
            blocks[at] = size;
            return at;
        };
        ops.free = [&](u64 at) { return blocks.erase(at) != 0; };
        ops.size = [&](u64 at) { return blocks.contains(at) ? blocks[at] : ~u64{0}; };
        memory_manager.set_win32_heap_ops(std::move(ops));
        DllExports exports = create_crt_stdio_thunks(mgr, vfs, memory_manager, crt_data, family);

        cpu::CpuState cpu;
        cpu.init_long_mode();
        cpu.gpr.rsp = stack + 0x1000;
        Marshaler m{memory};
        m.attach_cpu(cpu);
        const auto call = [&](std::string_view name, std::initializer_list<u64> args) -> u64 {
            const auto e = std::find_if(exports.entries.begin(), exports.entries.end(),
                                        [name](const ExportEntry& x) { return x.name == name; });
            if (e == exports.entries.end()) {
                ADD_FAILURE() << "no export " << name;
                return 0;
            }
            u64* const regs[4] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
            usize i = 0;
            for (const u64 a : args) *regs[i++] = a;
            e->handler(m);
            return cpu.gpr.rax;
        };
        const auto call32 = [&](std::string_view name, std::initializer_list<u64> args) {
            return static_cast<i32>(static_cast<u32>(call(name, args)));
        };
        constexpr GuestAddr path = data, wb = data + 0x200, rb = data + 0x210, text = data + 0x220,
                            out = data + 0x400, wpath = data + 0x600, wmode = data + 0x800;
        const std::string guest_path = "C:\\" + std::filesystem::path(host_path).filename().string();
        ASSERT_TRUE(m.write_ansi_string(path, guest_path).is_ok());
        ASSERT_TRUE(m.write_ansi_string(wb, "wb").is_ok());
        ASSERT_TRUE(m.write_ansi_string(rb, "rb").is_ok());
        ASSERT_TRUE(m.write_ansi_string(text, "one\ntwo\n").is_ok());
        ASSERT_TRUE(m.write_wide_string(wpath, guest_path).is_ok());
        ASSERT_TRUE(m.write_wide_string(wmode, "rt").is_ok());

        const u64 writer = call("fopen", {path, wb});
        ASSERT_GE(writer, heap);
        EXPECT_EQ(call("fwrite", {text, 1, 8, writer}), 8u);
        EXPECT_EQ(call32("fputc", {'!', writer}), '!');
        EXPECT_EQ(call32("fflush", {writer}), 0);
        EXPECT_EQ(call32("ftell", {writer}), 9);
        EXPECT_GE(call32("_fileno", {writer}), 3);
        EXPECT_EQ(call32("ferror", {writer}), 0);
        EXPECT_EQ(call32("fclose", {writer}), 0);
        EXPECT_EQ(std::filesystem::file_size(host_path), 9u);

        const u64 reader = call("fopen", {path, rb});
        ASSERT_GE(reader, heap);
        EXPECT_EQ(call32("fgetc", {reader}), 'o');
        // The first character fills the guest-visible buffer.
        const auto cells = crt_stdio_buffer::cells(crt_stdio_buffer::layout_for(family, true));
        const u64 base = memory.read_u64(reader + cells.base).value_or(0);
        EXPECT_GE(base, heap);
        EXPECT_EQ(memory.read_u64(reader + cells.ptr).value_or(0), base + 1);
        EXPECT_EQ(memory.read_u32(reader + cells.count).value_or(0), 8u);
        if (family == Layout::LegacyIobuf32) {
            EXPECT_EQ(cells.count, 8u);
            EXPECT_EQ(cells.base, 16u);
            EXPECT_EQ(memory.read_u32(reader + 28).value_or(0),
                      static_cast<u32>(call32("_fileno", {reader})));
        }
        EXPECT_EQ(call32("ungetc", {'O', reader}), 'O');
        EXPECT_EQ(memory.read_u64(reader + cells.ptr).value_or(0), base);
        EXPECT_EQ(call("fread", {out, 1, 4, reader}), 4u);
        EXPECT_EQ(m.read_ansi_string(out).value_or("").substr(0, 4), "One\n");
        EXPECT_EQ(call32("ftell", {reader}), 4);
        EXPECT_EQ(call("fgets", {out, 100, reader}), out);
        EXPECT_EQ(m.read_ansi_string(out).value_or(""), "two\n");
        EXPECT_EQ(call32("fgetc", {reader}), '!');
        EXPECT_EQ(call32("fgetc", {reader}), -1);
        EXPECT_NE(call32("feof", {reader}), 0);
        if (family == Layout::LegacyIobuf32) {
            EXPECT_NE(memory.read_u32(reader + 24).value_or(0) & 0x10u, 0u);  // _IOEOF
        }
        EXPECT_EQ(call32("fseek", {reader, 4, 0}), 0);
        EXPECT_EQ(call32("feof", {reader}), 0);
        EXPECT_EQ(call32("fgetc", {reader}), 't');
        // freopen keeps the FILE*.
        EXPECT_EQ(call("freopen", {path, rb, reader}), reader);
        EXPECT_EQ(call32("fgetc", {reader}), 'o');
        EXPECT_EQ(call32("fclose", {reader}), 0);

        const u64 wide = call("_wfopen", {wpath, wmode});
        ASSERT_GE(wide, heap);
        EXPECT_EQ(call32("fgetc", {wide}), 'o');
        EXPECT_EQ(call32("fclose", {wide}), 0);

        // FILE** receives all 8 bytes.
        ASSERT_TRUE(memory.write_u64(out, 0).is_ok());
        EXPECT_EQ(call32("fopen_s", {out, path, rb}), 0);
        const u64 secure = memory.read_u64(out).value_or(0);
        ASSERT_GE(secure, heap);
        EXPECT_EQ(call32("fclose", {secure}), 0);

        const u64 fd = call("_open", {path, 0x8000});  // _O_BINARY | _O_RDONLY
        ASSERT_NE(static_cast<i32>(fd), -1);
        const u64 wrapped = call("_fdopen", {fd, rb});
        ASSERT_GE(wrapped, heap);
        EXPECT_EQ(call32("_fileno", {wrapped}), static_cast<i32>(fd));
        EXPECT_EQ(call32("fgetc", {wrapped}), 'o');
        EXPECT_EQ(call32("fclose", {wrapped}), 0);
    }
    std::filesystem::remove(host_path);
}
