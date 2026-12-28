// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_rtl_create_user_thread.cpp
/// @brief RtlCreateUserThread against what rtl_create_user_thread_probe
///        printed on Windows (x86 and x64).

#include "../advapi32/advapi_thunk_harness.hpp"

#include "ipc/hwnd_registry.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <map>
#include <string>
#include <unistd.h>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kOut = advapi_test::kData;
constexpr GuestAddr kDescriptor = advapi_test::kData + 0x100;
constexpr GuestAddr kStart = 0x401000;

class RtlCreateUserThread : public advapi_test::AdvapiThunkHarness {
protected:
    ThreadManager threads{handles};
    NtdllExtManager ntdll;
    ipc::ProcessObject self, other;
    std::map<std::string, std::string> want;
    u32 ran{0};

    void SetUp() override {
        AdvapiThunkHarness::SetUp();
        ntdll.set_handle_table(&handles);
        ntdll.set_thread_manager(&threads);
        threads.set_default_stack(0x200000, 0x1000);
        threads.set_run_callback([this](u32, GuestAddr start, GuestAddr parameter, u64, u64, usize) {
            EXPECT_EQ(start, kStart);
            EXPECT_EQ(parameter, 0x42u);
            ++ran;
        });
        exports = make_ntdll_ext_exports(ntdll);
        self.pid = ::getpid();
        other.pid = ::getppid();
        for (const auto& line :
             advapi_test::read_expected(expected_file("rtl_create_user_thread_probe").c_str())) {
            const usize colon = line.find(": ");
            if (colon != std::string::npos) want[line.substr(0, colon)] = line.substr(colon + 2);
        }
        ASSERT_GT(want.size(), 20u);
    }

    u64 current_process() const { return is64 ? ~u64{0} : u64{0xFFFFFFFF}; }

    /// One call of the probe's; the row must start as Windows' does.
    void one(const char* tag, u64 process, GuestAddr descriptor, u32 suspended, u32 zero, u64 reserve,
             u64 commit, GuestAddr start, int outs) {
        const u32 ptr = is64 ? 8 : 4;
        write_ptr(kOut, 0x7777);
        write_ptr(kOut + 8, 0x5555);
        write_ptr(kOut + 8 + ptr, 0x6666);
        ran = 0;
        set_last_error(0xDEAD);
        const u32 status = static_cast<u32>(
            call("RtlCreateUserThread", {process, descriptor, suspended, zero, reserve, commit, start, 0x42,
                                         (outs & 1) != 0 ? kOut : 0, (outs & 2) != 0 ? kOut + 8 : 0}));
        const u64 handle = read_ptr(kOut), pid = read_ptr(kOut + 8), tid = read_ptr(kOut + 8 + ptr);
        char text[160];
        std::snprintf(text, sizeof text, "status=%08x gle=%x handle=%s", status, get_last_error(),
                      (outs & 1) == 0 ? "none" : handle == 0x7777 ? "kept" : "set");
        std::string line = text;
        if ((outs & 2) != 0) {
            line += pid == ipc::guest_process_id() ? " pid=self" : pid == 0x5555 ? " pid=kept" : " pid=other";
            line += tid == 0x6666 ? " tid=kept" : " tid=set";
        }
        const auto expected = want.find(tag);
        ASSERT_NE(expected, want.end()) << tag;
        EXPECT_EQ(line, expected->second.substr(0, line.size())) << tag;
        if (static_cast<i32>(status) < 0 || (outs & 1) == 0) return;

        const GuestThread* thread = threads.get_thread_by_handle(static_cast<Handle>(handle));
        ASSERT_NE(thread, nullptr) << tag;
        EXPECT_EQ(handles.get_type(static_cast<Handle>(handle)), HandleType::Thread) << tag;
        if (const auto size = advapi_test::field(expected->second, "reserve")) {
            EXPECT_EQ(thread->stack_size, *size) << tag;
        }
        if (const auto previous = advapi_test::field(expected->second, "previous")) {
            EXPECT_EQ(thread->suspend_count, *previous) << tag;
            EXPECT_EQ(ran, *previous == 0 ? 1u : 0u) << tag;
        }
        if ((outs & 2) != 0) EXPECT_EQ(thread->thread_id, tid) << tag;
    }
};

TEST_P(RtlCreateUserThread, AnswersWhatWindowsAnswers) {
    const u64 me = current_process();
    one("plain", me, 0, 0, 0, 0, 0, kStart, 3);
    EXPECT_EQ(ran, 1u);
    one("suspended", me, 0, 1, 0, 0, 0, kStart, 3);
    one("suspended-ff", me, 0, 0xFF, 0, 0, 0, kStart, 3);
    one("suspended-02", me, 0, 2, 0, 0, 0, kStart, 3);
    one("suspended-03", me, 0, 3, 0, 0, 0, kStart, 3);
    one("suspended-80", me, 0, 0x80, 0, 0, 0, kStart, 3);
    one("no-outputs", me, 0, 0, 0, 0, 0, kStart, 0);
    EXPECT_EQ(ran, 1u);
    one("handle-only", me, 0, 0, 0, 0, 0, kStart, 1);
    one("id-only", me, 0, 0, 0, 0, 0, kStart, 2);
    one("reserve-64k", me, 0, 0, 0, 0x10000, 0, kStart, 3);
    one("reserve-1", me, 0, 0, 0, 1, 0, kStart, 3);
    one("reserve-2m", me, 0, 0, 0, 0x200000, 0, kStart, 3);
    one("reserve-300000", me, 0, 0, 0, 0x300000, 0, kStart, 3);
    one("commit-2m", me, 0, 0, 0, 0, 0x200000, kStart, 3);
    one("commit-over-reserve", me, 0, 0, 0, 0x10000, 0x40000, kStart, 3);
    one("zero-bits-22", me, 0, 0, 22, 0, 0, kStart, 3);
    EXPECT_EQ(ran, 0u);
    one("start-null-suspended", me, 0, 1, 0, 0, 0, 0, 3);
    one("process-null", 0, 0, 0, 0, 0, 0, kStart, 3);
    one("process-bad", 0x7FF0, 0, 0, 0, 0, 0, kStart, 3);
    SyncEvent event;
    one("process-event", handles.allocate(HandleType::Event, &event), 0, 0, 0, 0, 0, kStart, 3);
    one("process-no-create-thread", handles.allocate(HandleType::Process, &self, 0, 0x1FFFFD), 0, 0, 0, 0, 0,
        kStart, 3);
    one("process-real-handle", handles.allocate(HandleType::Process, &self, 0, 0x1FFFFF), 0, 1, 0, 0, 0, kStart, 3);
    // Revision 2, everything else empty.
    ASSERT_TRUE(memory.write_u32(kDescriptor, 2).is_ok());
    one("descriptor-bad", me, kDescriptor, 1, 0, 0, 0, kStart, 3);
}

TEST_P(RtlCreateUserThread, AnotherProcessIsRefusedNotFaked) {
    const Handle process = handles.allocate(HandleType::Process, &other, 0, 0x1FFFFF);
    write_ptr(kOut, 0x7777);
    EXPECT_EQ(static_cast<u32>(call("RtlCreateUserThread", {process, 0, 0, 0, 0, 0, kStart, 0x42, kOut, 0})),
              0xC00000BBu);
    EXPECT_EQ(read_ptr(kOut), 0x7777u);
    EXPECT_EQ(ran, 0u);
}

TEST_P(RtlCreateUserThread, PopsFortyBytesOnX86) { EXPECT_EQ(stdcall_bytes("RtlCreateUserThread"), 40u); }

INSTANTIATE_TEST_SUITE_P(BothBitnesses, RtlCreateUserThread, ::testing::Values(true, false),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
