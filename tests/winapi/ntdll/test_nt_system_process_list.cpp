/// @file test_nt_system_process_list.cpp
/// @brief NtQuerySystemInformation process / handle / processor classes:
/// layouts and length rules from tools/oracle_probe/nt_process_list_probe
/// {,.x86}.expected (Windows 11), never from Vitreo.

#include <gtest/gtest.h>

#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/system/ntdll/nt_system_process_information.hpp>

#include <unistd.h>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

class NtSystemProcessListTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr BUF = 0x100000;
    static constexpr GuestAddr RET = 0x0FF000;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(0x0FF000, 0x101000, MemoryProtection::ReadWrite).is_ok());
        if (GetParam()) cpu.init_long_mode(); else cpu.init_protected_mode();
        m.attach_cpu(cpu);
        NtSystemProcessHost host;
        host.processes = [] {
            ipc::ProcessSnapshotEntry self;
            self.pid = 0x5E68;
            self.parent_pid = 0x2294;
            self.image_name = "ntpl.exe";
            self.image_path = "C:\\ntpl.exe";
            self.host_pid = static_cast<u32>(::getpid());
            return std::vector<ipc::ProcessSnapshotEntry>{self};
        };
        host.current_process_id = [] { return 0x5E68u; };
        host.current_threads = [] {
            return std::vector<NtSystemThread>{{0x5D2C, 0x401000, 1, 2, 3, 8, false},
                                               {0x6114, 0x402000, 1, 0, 0, 9, true}};
        };
        host.current_handles = [] {
            return std::vector<NtSystemHandle>{{0xC8, u"Event", 0x1F0003, 0}};
        };
        host.user_sid = [] { return std::vector<u8>{1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0}; };
        host.processor_count = [] { return 2u; };
        set_nt_system_process_host(host);
    }
    void TearDown() override { set_nt_system_process_host({}); }

    bool is64() const { return GetParam(); }
    u64 ptr(GuestAddr at) { return is64() ? memory.read_u64(at).value() : memory.read_u32(at).value(); }

    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler m{memory};
};

TEST_P(NtSystemProcessListTest, LengthRules) {
    (void)memory.write_u32(RET, 0xAAAAAAAAu);
    query_system_process_list(m, 5, 0, 0, RET);
    EXPECT_EQ(m.return_value(), 0xC0000004u);
    const u32 size = memory.read_u32(RET).value();
    EXPECT_GT(size, 0u);
    (void)memory.write_u32(RET, 0xAAAAAAAAu);
    query_system_process_list(m, 5, 0, size, RET);
    EXPECT_EQ(m.return_value(), 0xC0000005u);
    EXPECT_EQ(memory.read_u32(RET).value(), 0xAAAAAAAAu);
    query_system_process_list(m, 5, BUF, 0x10000, 0);
    EXPECT_EQ(m.return_value(), 0u);
}

TEST_P(NtSystemProcessListTest, EntriesThreadsAndNames) {
    for (const u32 cls : {5u, 57u, 148u}) {
        query_system_process_list(m, cls, BUF, 0x10000, RET);
        ASSERT_EQ(m.return_value(), 0u) << cls;
        const u32 header = is64() ? 0x100 : 0xB8;
        const u32 thread = cls == 5 ? (is64() ? 0x50 : 0x40) : (is64() ? 0x88 : 0x60);
        const u32 pid_at = is64() ? 0x50 : 0x44;
        // Idle (no name), System, then the guest process, chained by
        // 8-aligned NextEntryOffset.
        GuestAddr e = BUF;
        EXPECT_EQ(ptr(e + pid_at), 0u);
        EXPECT_EQ(memory.read_u16(e + 0x38).value(), 0u);
        u32 next = memory.read_u32(e).value();
        EXPECT_EQ(next % 8, 0u);
        e += next;
        EXPECT_EQ(ptr(e + pid_at), 4u);
        e += memory.read_u32(e).value();
        EXPECT_EQ(ptr(e + pid_at), 0x5E68u);
        EXPECT_EQ(memory.read_u32(e).value(), 0u);   // last
        EXPECT_EQ(memory.read_u32(e + 4).value(), 2u);
        EXPECT_EQ(ptr(e + (is64() ? 0x58 : 0x48)), 0x2294u);
        EXPECT_EQ(memory.read_u32(e + (is64() ? 0x60 : 0x4C)).value(), 1u);  // handles
        EXPECT_EQ(memory.read_u32(e + (is64() ? 0x64 : 0x50)).value(), 1u);  // session
        // Second thread: ClientId and base priority.
        const GuestAddr t1 = e + header + thread;
        EXPECT_EQ(ptr(t1 + (is64() ? 0x30 : 0x24)), 0x6114u);
        EXPECT_EQ(memory.read_u32(t1 + (is64() ? 0x3C : 0x2C)).value(), 9u);
        EXPECT_EQ(memory.read_u32(t1 + (is64() ? 0x44 : 0x34)).value(), 5u);  // Waiting
        EXPECT_EQ(memory.read_u32(t1 + (is64() ? 0x48 : 0x38)).value(), 5u);  // Suspended
        // The image name: Length, MaximumLength rounded to 8, Buffer.
        const u16 len = memory.read_u16(e + 0x38).value();
        EXPECT_EQ(memory.read_u16(e + 0x3A).value(), (len + 2 + 7) & ~7);
        const GuestAddr name = static_cast<GuestAddr>(ptr(e + (is64() ? 0x40 : 0x3C)));
        if (cls != 148) {
            EXPECT_EQ(len, 16u);
            EXPECT_EQ(memory.read_u16(name).value(), u16{'n'});
            EXPECT_EQ(name, e + header + 2 * thread + (is64() ? 0x170u : 0xD8u));
        }
    }
}

// The same list for host code: the entries and values of the process classes.
TEST_P(NtSystemProcessListTest, HostListHoldsTheSameProcesses) {
    const auto list = list_system_processes();
    ASSERT_EQ(list.size(), 3u);
    EXPECT_EQ(list[0].process_id, 0u);
    EXPECT_TRUE(list[0].image_name.empty());
    EXPECT_EQ(list[1].process_id, 4u);
    EXPECT_EQ(list[1].image_name, "System");
    EXPECT_EQ(list[1].session_id, 0u);
    EXPECT_FALSE(list[1].current);
    const auto& self = list[2];
    EXPECT_TRUE(self.current);
    EXPECT_EQ(self.process_id, 0x5E68u);
    EXPECT_EQ(self.parent_process_id, 0x2294u);
    EXPECT_EQ(self.session_id, 1u);
    EXPECT_EQ(self.image_name, "ntpl.exe");
    EXPECT_EQ(self.image_path, "C:\\ntpl.exe");
    EXPECT_EQ(self.thread_count, 2u);
    EXPECT_EQ(self.handle_count, std::optional<u32>(1));
    query_system_process_list(m, 5, BUF, 0x10000, RET);
    ASSERT_EQ(m.return_value(), 0u);
    GuestAddr e = BUF;
    while (const u32 next = memory.read_u32(e).value()) e += next;
    EXPECT_EQ(memory.read_u64(e + 0x20).value(), self.creation_time);
}

TEST_P(NtSystemProcessListTest, HandleListsAndProcessorPerformance) {
    (void)memory.write_u32(RET, 0);
    query_system_handle_list(m, 16, BUF, 1, RET);
    EXPECT_EQ(m.return_value(), 0xC0000004u);
    EXPECT_EQ(memory.read_u32(RET).value(), is64() ? 0x20u : 0x14u);
    query_system_handle_list(m, 64, BUF, 0x1000, RET);
    ASSERT_EQ(m.return_value(), 0u);
    const u32 p = is64() ? 8 : 4;
    EXPECT_EQ(ptr(BUF), 1u);
    const GuestAddr e = BUF + 2 * p;
    EXPECT_EQ(ptr(e + p), 0x5E68u);
    EXPECT_EQ(ptr(e + 2 * p), 0xC8u);
    EXPECT_EQ(memory.read_u32(e + 3 * p).value(), 0x1F0003u);
    EXPECT_EQ(memory.read_u16(e + 3 * p + 6).value(), 0x15u);   // Event's TypeIndex
    query_system_handle_list(m, 16, BUF, 0x1000, RET);
    ASSERT_EQ(m.return_value(), 0u);
    EXPECT_EQ(memory.read_u16(BUF + p + 6).value(), 0xC8u);
    EXPECT_EQ(memory.read_u8(BUF + p + 4).value(), 0x15u);

    query_system_processor_performance(m, BUF, 47, RET);
    EXPECT_EQ(m.return_value(), 0xC0000004u);
    EXPECT_EQ(memory.read_u32(RET).value(), 0x60u);
    query_system_processor_performance(m, BUF, 48, RET);
    EXPECT_EQ(m.return_value(), 0u);
    EXPECT_EQ(memory.read_u32(RET).value(), 0x30u);
    query_system_processor_performance(m, BUF, 0x67, RET);
    EXPECT_EQ(m.return_value(), is64() ? 0xC0000004u : 0u);
}

INSTANTIATE_TEST_SUITE_P(Bitness, NtSystemProcessListTest, ::testing::Values(false, true));

}  // namespace
