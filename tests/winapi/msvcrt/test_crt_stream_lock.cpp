// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_crt_stream_lock.cpp
/// @brief _lock_file: one lock per FILE, and which calls wait for it.
///
/// Expected waits: tools/oracle_probe/crt_lock_file_probe.expected (Windows
/// 11, UCRT; the x86 and x64 results are the same).

#include "crt_stdio_test_fixture.hpp"
#include "winapi/msvcrt/io/crt_stdio_buffer.hpp"

#include <chrono>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using Arguments = std::vector<u64>;

/// A CRT with its own guest memory; calls may come from any host thread.
class LockCrt {
public:
    LockCrt(CrtStdioManager& mgr, crt_stdio_buffer::Layout family, bool x64)
        : m_x64(x64), m_memory_manager(prepared()),
          m_exports(create_crt_stdio_thunks(mgr, m_vfs, m_memory_manager, m_crt_data, family)) {}

    u64 call(std::string_view name, const Arguments& arguments) {
        const auto entry = std::find_if(m_exports.entries.begin(), m_exports.entries.end(),
                                        [name](const ExportEntry& e) { return e.name == name; });
        if (entry == m_exports.entries.end()) {
            ADD_FAILURE() << name << " is not exported";
            return ~u64{0};
        }
        // A stack per thread.
        thread_local const u32 lane = m_lanes++;
        const GuestAddr stack = kStacks + (lane % 32) * 0x1000 + 0x800;
        cpu::CpuState cpu;
        if (m_x64) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = stack;
        for (usize i = 0; i < arguments.size(); ++i) {
            if (!m_x64) {
                (void)m_memory.write_u32(stack + 4 + 4 * i, static_cast<u32>(arguments[i]));
            } else if (i < 4) {
                (i == 0 ? cpu.gpr.rcx : i == 1 ? cpu.gpr.rdx : i == 2 ? cpu.gpr.r8 : cpu.gpr.r9) =
                    arguments[i];
            } else {
                (void)m_memory.write_u64(stack + 8 + 8 * i, arguments[i]);
            }
        }
        Marshaler marshaler{m_memory};
        marshaler.attach_cpu(cpu);
        entry->handler(marshaler);
        return m_x64 ? cpu.gpr.rax : cpu.gpr.rax & 0xFFFFFFFFu;
    }

    [[nodiscard]] bool exported(std::string_view name) const {
        return std::any_of(m_exports.entries.begin(), m_exports.entries.end(),
                           [name](const ExportEntry& e) { return e.name == name; });
    }

    GuestAddr text(GuestAddr at, std::string_view value) {
        for (usize i = 0; i <= value.size(); ++i) {
            (void)m_memory.write_u8(at + i, i < value.size() ? static_cast<u8>(value[i]) : 0);
        }
        return at;
    }

    GuestAddr open(std::string_view name, std::string_view mode) {
        return call("fopen", {text(kText, path(name)), text(kText + 0x100, mode)});
    }

    /// Per process: ctest runs the tests side by side.
    std::string path(std::string_view name) {
        const std::string file = "vitreo_stream_lock_" + std::to_string(::getpid()) + "_" +
                                 std::string(name);
        m_files.push_back(directory() / file);
        return "C:\\" + file;
    }

    ~LockCrt() {
        std::error_code ignored;
        for (const auto& file : m_files) std::filesystem::remove(file, ignored);
    }

    GuestMemory& memory() { return m_memory; }

    static constexpr GuestAddr kText = 0x10000, kData = 0x11000, kStacks = 0x20000;

private:
    GuestMemory& prepared() {
        EXPECT_TRUE(m_memory.map_region(kText, 0x40000, MemoryProtection::ReadWrite).is_ok());
        EXPECT_TRUE(m_crt_data.initialize(m_memory));
        EXPECT_TRUE(m_vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(
            directory().string())).is_ok());
        return m_memory;
    }
    static std::filesystem::path directory() {
        const char* set = ::getenv("TMPDIR");
        return set ? set : "/tmp";
    }

    static inline std::atomic<u32> m_lanes{0};
    std::vector<std::filesystem::path> m_files;
    bool m_x64;
    GuestMemory m_memory;
    CrtDataBlock m_crt_data;
    capsule::Vfs m_vfs;
    CrtMemoryManager m_memory_manager;
    DllExports m_exports;
};

/// Waits for work that only a deadlock can keep from finishing.
void expect_finished(std::future<void>& work, const std::string& what) {
    if (work.wait_for(20s) == std::future_status::ready) return;
    std::cerr << what << " never returned" << std::endl;
    std::abort();  // its thread cannot be joined
}

/// Whether @p call, made on another thread, waits while this one owns @p stream.
bool waits_for_owner(LockCrt& crt, GuestAddr stream, const std::string& label,
                     const std::function<void()>& call) {
    crt.call("_lock_file", {stream});
    crt.call("_lock_file", {stream});  // the owner nests
    auto other = std::async(std::launch::async, call);
    bool waited = other.wait_for(20ms) == std::future_status::timeout;
    crt.call("_unlock_file", {stream});
    // Still owned; a call that merely started late is done by now.
    waited = waited && other.wait_for(20ms) == std::future_status::timeout;
    crt.call("_unlock_file", {stream});
    expect_finished(other, label);
    return waited;
}

}  // namespace

// The owner's _unlock_file, its own calls and calls on other streams go ahead
// while a second thread waits in _lock_file. The CRT's table lock was held
// across that wait, so two threads that log could stop the whole process.
TEST_F(CrtStdioTest, AWaitForOneStreamHoldsUpNothingElse) {
    using Layout = crt_stdio_buffer::Layout;
    for (const Layout family : {Layout::UcrtOpaque32, Layout::LegacyIobuf32}) {
        for (const bool x64 : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "ucrt " << (family == Layout::UcrtOpaque32)
                                              << " x64 " << x64);
            LockCrt crt(mgr, family, x64);
            const GuestAddr stream = crt.open("a", "w+b"), other = crt.open("b", "w+b");
            ASSERT_NE(stream, 0u);
            ASSERT_NE(other, 0u);
            const GuestAddr data = crt.text(LockCrt::kData, "xy");

            std::promise<void> owned, waiting;
            std::atomic<bool> released{false}, got_it{false};
            auto owner = std::async(std::launch::async, [&] {
                crt.call("_lock_file", {stream});
                owned.set_value();
                waiting.get_future().wait();
                std::this_thread::sleep_for(20ms);  // into the wait
                EXPECT_EQ(crt.call("fwrite", {data, 1, 2, stream}), 2u);
                EXPECT_EQ(crt.call("fwrite", {data, 1, 2, other}), 2u);
                crt.call("_lock_file", {other});
                crt.call("_unlock_file", {other});
                EXPECT_FALSE(got_it);
                released = true;
                crt.call("_unlock_file", {stream});
            });
            owned.get_future().wait();
            auto waiter = std::async(std::launch::async, [&] {
                waiting.set_value();
                crt.call("_lock_file", {stream});
                got_it = true;
                EXPECT_TRUE(released);
                crt.call("_unlock_file", {stream});
            });
            expect_finished(owner, "the owner");
            expect_finished(waiter, "the waiter");
            // Nothing to undo: a stream nobody owns.
            crt.call("_unlock_file", {stream});
            EXPECT_EQ(crt.call("fclose", {stream}), 0u);
            EXPECT_EQ(crt.call("fclose", {other}), 0u);
        }
    }
}

TEST_F(CrtStdioTest, CallsWaitForAnotherThreadsStreamAsOnWindows) {
    using Layout = crt_stdio_buffer::Layout;
    for (const Layout family : {Layout::UcrtOpaque32, Layout::LegacyIobuf32}) {
        for (const bool x64 : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "ucrt " << (family == Layout::UcrtOpaque32)
                                              << " x64 " << x64);
            LockCrt crt(mgr, family, x64);
            const GuestAddr f = crt.open("f", "w+b"), g = crt.open("g", "w+b");
            ASSERT_NE(f, 0u);
            ASSERT_NE(g, 0u);
            const GuestAddr data = crt.text(LockCrt::kData, "0123456789abcdef");
            const GuestAddr out = LockCrt::kData + 0x100;
            const GuestAddr path = crt.text(LockCrt::kText + 0x200, crt.path("f"));
            const GuestAddr mode = crt.text(LockCrt::kText + 0x300, "w+b");
            ASSERT_EQ(crt.call("fwrite", {data, 1, 16, f}), 16u);
            crt.call("rewind", {f});

            struct Row { const char* api; Arguments arguments; bool waits; };
            const Row rows[] = {
                {"fread", {out, 1, 1, f}, true},
                {"fread", {out, 1, 0, f}, false},
                {"fread", {out, 0, 1, f}, false},
                {"fgetc", {f}, true},
                {"getc", {f}, true},
                {"fgetwc", {f}, true},
                {"fgets", {out, 4, f}, true},
                {"ungetc", {'a', f}, true},
                {"ungetwc", {'a', f}, true},
                {"fseek", {f, 0, 0}, true},
                {"_fseeki64", {f, 0, 0, 0}, true},
                {"ftell", {f}, true},
                {"_ftelli64", {f}, true},
                {"fgetpos", {f, out}, true},
                {"fsetpos", {f, out}, true},
                {"rewind", {f}, true},
                {"fwrite", {data, 1, 1, f}, true},
                {"fwrite", {data, 1, 0, f}, false},
                {"fputc", {'a', f}, true},
                {"fputwc", {'a', f}, true},
                {"fputs", {data, f}, true},
                {"feof", {f}, false},
                {"ferror", {f}, false},
                {"clearerr", {f}, true},
                {"_fileno", {f}, false},
                {"setvbuf", {f, 0, 0, 512}, true},
                {"setbuf", {f, 0}, true},
                {"_getc_nolock", {f}, false},
                {"_fflush_nolock", {f}, false},
                {"_get_stream_buffer_pointers", {f, out, out + 8, out + 16}, false},
                {"fwrite", {data, 1, 1, g}, false},
                {"_lock_file", {g}, false},
                {"fopen", {path, mode}, false},
                {"freopen", {path, mode, f}, true},
                {"fclose", {f}, true},
            };
            for (const Row& row : rows) {
                if (!crt.exported(row.api)) continue;  // not in this CRT's table
                const std::string label = row.api;
                EXPECT_EQ(waits_for_owner(crt, f, label, [&] {
                              crt.call(row.api, row.arguments);
                              if (label == "_lock_file") crt.call("_unlock_file", row.arguments);
                          }), row.waits)
                    << label;
            }
            EXPECT_EQ(crt.call("fclose", {g}), 0u);
        }
    }
}

// A flush waits only for a stream with something to flush or commit.
TEST_F(CrtStdioTest, FlushesWaitForAnotherThreadsWrittenStream) {
    LockCrt crt(mgr, crt_stdio_buffer::Layout::UcrtOpaque32, false);
    const auto all_wait = [&](GuestAddr stream, const char* api, const Arguments& arguments) {
        return waits_for_owner(crt, stream, api, [&] { crt.call(api, arguments); });
    };
    const auto check = [&](GuestAddr stream, bool waits, const char* state) {
        EXPECT_EQ(all_wait(stream, "fflush", {stream}), waits) << state;
    };

    const GuestAddr update = crt.open("h", "w+b");
    ASSERT_NE(update, 0u);
    crt.call("fputc", {'x', update});
    check(update, true, "update stream, written");
    crt.call("fputc", {'x', update});
    EXPECT_TRUE(all_wait(update, "fflush", {0}));
    crt.call("fputc", {'x', update});
    EXPECT_TRUE(all_wait(update, "_flushall", {}));
    check(update, false, "update stream, flushed");
    EXPECT_FALSE(all_wait(update, "_flushall", {}));
    crt.call("fputc", {'x', update});
    crt.call("rewind", {update});
    check(update, false, "update stream, rewound");
    crt.call("fgetc", {update});
    check(update, false, "update stream, read");
    EXPECT_FALSE(all_wait(update, "_flushall", {}));
    EXPECT_EQ(crt.call("fclose", {update}), 0u);

    const GuestAddr output = crt.open("h", "wb");
    ASSERT_NE(output, 0u);
    check(output, false, "output stream, new");
    crt.call("fputc", {'x', output});
    check(output, true, "output stream, written");
    check(output, true, "output stream, flushed");
    EXPECT_TRUE(all_wait(output, "_flushall", {}));
    EXPECT_EQ(crt.call("setvbuf", {output, 0, 4, 0}), 0u);  // _IONBF
    crt.call("fputc", {'x', output});
    check(output, false, "output stream, unbuffered");
    EXPECT_EQ(crt.call("fclose", {output}), 0u);

    const GuestAddr commit = crt.open("h", "wbc");
    ASSERT_NE(commit, 0u);
    check(commit, true, "commit stream, new");
    EXPECT_TRUE(all_wait(commit, "_flushall", {}));
    EXPECT_EQ(crt.call("fclose", {commit}), 0u);

    // Learn fopen: c, n, N, S, R, T and D are modes too.
    for (const char* mode : {"wbn", "wcn", "wbR", "wbS", "wbT", "wbN", "wbcn, ccs=UTF-8"}) {
        const GuestAddr stream = crt.open("h", mode);
        EXPECT_NE(stream, 0u) << mode;
        if (stream != 0) EXPECT_EQ(crt.call("fclose", {stream}), 0u);
    }
}

// freopen closes the old file before it opens the new one, and the stream then
// has the new mode's access: here its own file, for writing and in text mode.
TEST_F(CrtStdioTest, FreopenReopensItsOwnFileForWriting) {
    using namespace crt_stdio_buffer;
    LockCrt crt(mgr, Layout::UcrtOpaque32, false);
    const GuestAddr stream = crt.open("r", "wb");
    ASSERT_NE(stream, 0u);
    const GuestAddr data = crt.text(LockCrt::kData, "a\nb");
    EXPECT_EQ(crt.call("fwrite", {data, 1, 3, stream}), 3u);
    const GuestAddr path = crt.text(LockCrt::kText + 0x200, crt.path("r"));
    const auto reopen = [&](std::string_view mode) {
        EXPECT_EQ(crt.call("freopen", {path, crt.text(LockCrt::kText + 0x300, mode), stream}),
                  stream) << mode;
    };
    reopen("w+");
    EXPECT_EQ(crt.memory().read_u32(stream + kMagic).value_or(1), 0u);  // text: no guest buffer
    EXPECT_EQ(crt.call("fwrite", {data, 1, 3, stream}), 3u);
    reopen("rb");
    EXPECT_EQ(crt.memory().read_u32(stream + kMagic).value_or(0), kMagicValue);
    const GuestAddr out = LockCrt::kData + 0x100;
    EXPECT_EQ(crt.call("fread", {out, 1, 16, stream}), 4u);  // a CR LF b
    EXPECT_EQ(crt.memory().read_u32(out).value_or(0), 0x620A0D61u);
    EXPECT_EQ(crt.call("fwrite", {data, 1, 3, stream}), 0u);
    EXPECT_EQ(crt.call("fclose", {stream}), 0u);
}

// The guest's own fgetc and ungetc take the host's path while a thread owns
// the stream: the marker they check is away until its last _unlock_file, also
// when the owner reopens the stream meanwhile.
TEST_F(CrtStdioTest, AnOwnedStreamIsOffTheGuestCharacterPath) {
    using namespace crt_stdio_buffer;
    for (const Layout family : {Layout::UcrtOpaque32, Layout::LegacyIobuf32}) {
        LockCrt crt(mgr, family, false);
        const GuestAddr stream = crt.open("m", "w+b");
        ASSERT_NE(stream, 0u);
        const auto marker = [&](GuestAddr file) {
            return crt.memory().read_u32(file + kMagic).value_or(1);
        };
        EXPECT_EQ(marker(stream), kMagicValue);
        crt.call("_lock_file", {stream});
        crt.call("_lock_file", {stream});
        EXPECT_EQ(marker(stream), 0u);
        const GuestAddr path = crt.text(LockCrt::kText + 0x200, crt.path("m"));
        const GuestAddr mode = crt.text(LockCrt::kText + 0x300, "w+b");
        const GuestAddr reopened = crt.call("freopen", {path, mode, stream});
        EXPECT_EQ(reopened, stream);
        EXPECT_EQ(marker(stream), 0u);
        crt.call("_unlock_file", {stream});
        EXPECT_EQ(marker(stream), 0u);
        crt.call("_unlock_file", {stream});
        EXPECT_EQ(marker(stream), kMagicValue);
        EXPECT_EQ(crt.call("fclose", {stream}), 0u);
    }
}
