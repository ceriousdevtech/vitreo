/// @file test_winsta.cpp
/// @brief winsta.dll WinStation* contracts (x86). Expected values come from
/// tools/oracle_probe/winsta_contract_probe{,.x86}.expected (Windows 11),
/// never from Vitreo.

#include <gtest/gtest.h>

#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/kernel32/environment/environment.hpp>
#include <winapi/kernel32/memory/global_local.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/vm/memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/system/winsta/winsta.hpp>
#include <winapi/system/ntdll/error/error.hpp>

#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr u32 kSelfPid = 0x1234;
constexpr u64 kSelfStart = 0x01DD7FA3B97A725Dull;
const std::vector<u8> kSid = {1, 5, 0, 0, 0, 0, 0, 5, 21, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 0xE9, 3, 0, 0};

class WinstaTest : public ::testing::Test {
protected:
    static constexpr GuestAddr STACK_BASE = 0x80000;
    static constexpr GuestAddr DATA = 0x1000;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(DATA, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(STACK_BASE, 0x1000, MemoryProtection::ReadWrite).is_ok());
        cpu.init_protected_mode();
        cpu.gpr.rsp = STACK_BASE + 0x800;
        marshaler.attach_cpu(cpu);
        WinstaHost host;
        host.processes = [] { return std::vector<WinstaProcess>{{kSelfPid, kSelfStart}}; };
        host.user_sid = [] { return kSid; };
        exports = create_winsta_thunks(allocations, environment, host);
    }

    u64 call(const char* name, std::initializer_list<u32> args) {
        usize i = 0;
        for (u32 a : args) EXPECT_TRUE(memory.write_u32(cpu.gpr.rsp + 4 + 4 * i++, a).is_ok());
        for (auto& e : exports.entries) {
            if (e.name == name) {
                e.handler(marshaler);
                return cpu.gpr.rax;
            }
        }
        ADD_FAILURE() << name;
        return 0xBAD;
    }

    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    VirtualMemoryManager vmm{memory};
    HandleTable handles;
    HeapManager heap{vmm, memory, handles};
    GlobalLocalManager allocations{heap};
    EnvironmentManager environment{"test.exe", memory};
    DllExports exports;
};

TEST_F(WinstaTest, QueryInformationWinStationInformationLayoutAndErrors) {
    const GuestAddr buf = DATA + 0x100, ret = DATA + 0x10;
    // Shorter than sizeof(WINSTATIONINFORMATIONW): ERROR_INVALID_PARAMETER, retlen 0.
    set_last_error(0xDEAD);
    EXPECT_EQ(call("WinStationQueryInformationW", {0, 0xFFFFFFFFu, 8, buf, 1215, ret}), 0u);
    EXPECT_EQ(get_last_error(), 87u);
    EXPECT_EQ(memory.read_u32(ret).value(), 0u);
    // NULL return length / NULL buffer: ERROR_INVALID_PARAMETER.
    EXPECT_EQ(call("WinStationQueryInformationW", {0, 0xFFFFFFFFu, 8, buf, 1216, 0}), 0u);
    EXPECT_EQ(get_last_error(), 87u);
    (void)memory.write_u32(ret, 0xAAAAAAAAu);
    EXPECT_EQ(call("WinStationQueryInformationW", {0, 0xFFFFFFFFu, 8, 0, 1216, ret}), 0u);
    EXPECT_EQ(memory.read_u32(ret).value(), 0xAAAAAAAAu);
    // A session that does not exist: ERROR_FILE_NOT_FOUND.
    EXPECT_EQ(call("WinStationQueryInformationW", {0, 9999, 8, buf, 1216, ret}), 0u);
    EXPECT_EQ(get_last_error(), 2u);
    // Success: 0x4C0 bytes, ERROR_NO_TOKEN left behind; LogonId @72.
    EXPECT_EQ(call("WinStationQueryInformationW", {0, 0xFFFFFFFFu, 8, buf, 4096, ret}), 1u);
    EXPECT_EQ(memory.read_u32(ret).value(), 0x4C0u);
    EXPECT_EQ(get_last_error(), 1008u);
    EXPECT_EQ(memory.read_u32(buf + 72).value(), 1u);
    EXPECT_EQ(memory.read_u16(buf + 4).value(), u16{'C'});
    // Classes Windows does not serve: ERROR_INVALID_FUNCTION; 14 access denied.
    EXPECT_EQ(call("WinStationQueryInformationW", {0, 0xFFFFFFFFu, 0, buf, 4096, ret}), 0u);
    EXPECT_EQ(get_last_error(), 1u);
    EXPECT_EQ(call("WinStationQueryInformationW", {0, 0xFFFFFFFFu, 14, buf, 4096, ret}), 0u);
    EXPECT_EQ(get_last_error(), 5u);
    // The ANSI query is not served by Windows 11 winsta.dll.
    EXPECT_EQ(call("WinStationQueryInformationA", {0, 0xFFFFFFFFu, 8, buf, 4096, ret}), 0u);
    EXPECT_EQ(get_last_error(), 1u);
}

TEST_F(WinstaTest, EnumerateGivesSessionIdEntriesOf76Bytes) {
    const GuestAddr list = DATA + 0x10, count = DATA + 0x14;
    EXPECT_EQ(call("WinStationEnumerateW", {0, list, count}), 1u);
    EXPECT_EQ(get_last_error(), 0u);
    EXPECT_EQ(memory.read_u32(count).value(), 1u);
    const u32 block = memory.read_u32(list).value();
    EXPECT_EQ(memory.read_u32(block).value(), 1u);       // SessionId
    EXPECT_EQ(memory.read_u16(block + 4).value(), u16{'C'});
    EXPECT_EQ(memory.read_u32(block + 72).value(), 0u);  // WTSActive
    set_last_error(0xDEAD);
    EXPECT_EQ(call("WinStationFreeMemory", {block}), 1u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
}

TEST_F(WinstaTest, NamesAndSessionChangesFailAsMeasured) {
    const GuestAddr name = DATA + 0x200, id = DATA + 0x10;
    EXPECT_EQ(call("WinStationNameFromLogonIdW", {0, 9999, name}), 0u);
    EXPECT_EQ(get_last_error(), 7022u);
    (void)memory.write_u32(id, 0xAAAA);
    EXPECT_EQ(call("LogonIdFromWinStationNameW", {0, name, id}), 0u);
    EXPECT_EQ(get_last_error(), 7022u);
    EXPECT_EQ(memory.read_u32(id).value(), 0xAAAAu);
    EXPECT_EQ(call("WinStationNameFromLogonIdW", {0, 0xFFFFFFFFu, name}), 1u);
    EXPECT_EQ(call("LogonIdFromWinStationNameW", {0, name, id}), 1u);
    EXPECT_EQ(memory.read_u32(id).value(), 1u);
    EXPECT_EQ(call("WinStationConnectW", {0, 9999, 0xFFFFFFFFu, 0, 1}), 0u);
    EXPECT_EQ(get_last_error(), 2u);
    EXPECT_EQ(call("WinStationConnectW", {0, 1, 0xFFFFFFFFu, 0, 1}), 0u);
    EXPECT_EQ(get_last_error(), 7045u);
    EXPECT_EQ(call("WinStationShadow", {0, 0, 9999, 0x6A, 2}), 0u);
    EXPECT_EQ(get_last_error(), 7050u);
    EXPECT_EQ(call("WinStationDisconnect", {0, 9999, 1}), 0u);
    EXPECT_EQ(get_last_error(), 2u);
    EXPECT_EQ(call("WinStationReset", {0, 9999, 1}), 0u);
    EXPECT_EQ(get_last_error(), 2u);
}

TEST_F(WinstaTest, GetProcessSidChecksTheStartTimeAndTheBuffer) {
    const GuestAddr sid = DATA + 0x300, size = DATA + 0x10;
    const u32 lo = static_cast<u32>(kSelfStart), hi = static_cast<u32>(kSelfStart >> 32);
    (void)memory.write_u32(size, 0);
    EXPECT_EQ(call("WinStationGetProcessSid", {0, kSelfPid, lo, hi, 0, size}), 0u);
    EXPECT_EQ(get_last_error(), 122u);
    EXPECT_EQ(memory.read_u32(size).value(), 28u);
    (void)memory.write_u32(size, 256);
    EXPECT_EQ(call("WinStationGetProcessSid", {0, kSelfPid, lo + 1, hi, sid, size}), 0u);
    EXPECT_EQ(get_last_error(), 6u);
    EXPECT_EQ(memory.read_u32(size).value(), 256u);
    EXPECT_EQ(call("WinStationGetProcessSid", {0, 0x7FFFFFF0u, 0, 0, sid, size}), 0u);
    EXPECT_EQ(get_last_error(), 87u);
    EXPECT_EQ(call("WinStationGetProcessSid", {0, 4, 0, 0, sid, size}), 0u);
    EXPECT_EQ(get_last_error(), 5u);
    set_last_error(0xDEAD);
    EXPECT_EQ(call("WinStationGetProcessSid", {0, kSelfPid, lo, hi, sid, size}), 1u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    EXPECT_EQ(memory.read_u32(size).value(), 28u);
    EXPECT_EQ(memory.read_u8(sid + 24).value(), 0xE9u);
}

TEST_F(WinstaTest, ServerHandles) {
    set_last_error(0xDEAD);
    EXPECT_EQ(call("WinStationServerPing", {0}), 1u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    const GuestAddr bogus = DATA + 0x400;
    const char16_t text[] = u"NoSuchHostVitreoProbe";
    for (usize i = 0; i < sizeof(text) / 2; ++i) (void)memory.write_u16(bogus + i * 2, text[i]);
    const u32 remote = static_cast<u32>(call("WinStationOpenServerW", {bogus}));
    EXPECT_NE(remote, 0u);
    EXPECT_EQ(get_last_error(), 0u);
    EXPECT_EQ(call("WinStationServerPing", {remote}), 0u);
    EXPECT_EQ(get_last_error(), 6u);
    EXPECT_EQ(call("WinStationCloseServer", {remote}), 1u);
    EXPECT_EQ(call("WinStationCloseServer", {0}), 1u);
    const u32 local = static_cast<u32>(call("WinStationOpenServerW", {0}));
    EXPECT_EQ(call("WinStationServerPing", {local}), 1u);
}

}  // namespace
