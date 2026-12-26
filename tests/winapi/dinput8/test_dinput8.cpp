/// @file test_dinput8.cpp
/// @brief DINPUT8.DLL entry-point contract tests.

#include <gtest/gtest.h>

#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/media/dinput/dinput.hpp>
#include <windowing/cocoa/cocoa_bridge.hpp>
#include <winapi/media/dinput8/dinput8.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/core/thunk_registry.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr u32 DI_OK = 0;
constexpr u32 DIERR_INVALIDPARAM = 0x80070057u;
constexpr u32 E_NOINTERFACE = 0x80004002u;

// IID_IDirectInput8A = {BF798030-483A-4DA2-AA99-5D64ED369700}
constexpr u8 kIidDirectInput8A[16] = {
    0x30, 0x80, 0x79, 0xBF, 0x3A, 0x48, 0xA2, 0x4D,
    0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00,
};

class Dinput8Test : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(memory.map_region(
            DATA_BASE, 0x2000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(
            STACK_BASE, 0x1000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(
            THUNK_BASE, 0x10000, MemoryProtection::ReadWrite).is_ok());
        // The HINSTANCE every call passes: an image base starts with "MZ".
        ASSERT_TRUE(memory.map_region(
            INSTANCE, 0x1000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.write_u16(INSTANCE, 0x5A4D).is_ok());
        cpu.init_protected_mode();
        cpu.gpr.rsp = STACK_BASE + 0x800;
        marshaler.attach_cpu(cpu);

        mgr.set_memory(&memory);
        mgr.set_thunk_registry(&thunks);
        auto dinput_exports = create_dinput_thunks(mgr);
        ASSERT_TRUE(thunks.register_dll("dinput.dll",
                                        std::move(dinput_exports)).is_ok());
        exports = create_dinput8_thunks(mgr);
        ASSERT_EQ(exports.entries.size(), 1u);

        ASSERT_TRUE(memory.write_bytes(
            IID_ADDR, kIidDirectInput8A, sizeof(kIidDirectInput8A)).is_ok());
    }

    void set_args(GuestAddr iid, GuestAddr output, GuestAddr outer = 0) {
        ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4, static_cast<u32>(INSTANCE)).is_ok());
        ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 8, 0x0800).is_ok());
        ASSERT_TRUE(memory.write_u32(
            cpu.gpr.rsp + 12, static_cast<u32>(iid)).is_ok());
        ASSERT_TRUE(memory.write_u32(
            cpu.gpr.rsp + 16, static_cast<u32>(output)).is_ok());
        ASSERT_TRUE(memory.write_u32(
            cpu.gpr.rsp + 20, static_cast<u32>(outer)).is_ok());
    }

    void write_data_format(GuestAddr address, bool x64, u32 size,
                           const std::vector<std::array<u32, 2>>& objects) {
        const u32 pointer_size = x64 ? 8u : 4u;
        const u32 header_size = x64 ? 32u : 24u;
        const u32 object_size = x64 ? 24u : 16u;
        const GuestAddr table = DATA_BASE + 0x1800;
        ASSERT_TRUE(memory.write_u32(address, header_size));
        ASSERT_TRUE(memory.write_u32(address + 4, object_size));
        ASSERT_TRUE(memory.write_u32(address + 8, 2)); // DIDF_RELAXIS
        ASSERT_TRUE(memory.write_u32(address + 12, size));
        ASSERT_TRUE(memory.write_u32(address + 16, static_cast<u32>(objects.size())));
        if (x64) ASSERT_TRUE(memory.write_u64(address + 24, table));
        else ASSERT_TRUE(memory.write_u32(address + 20, static_cast<u32>(table)));
        for (usize i = 0; i < objects.size(); ++i) {
            const GuestAddr entry = table + i * object_size;
            if (x64) ASSERT_TRUE(memory.write_u64(entry, 0));
            else ASSERT_TRUE(memory.write_u32(entry, 0));
            ASSERT_TRUE(memory.write_u32(entry + pointer_size, objects[i][0]));
            ASSERT_TRUE(memory.write_u32(entry + pointer_size + 4, objects[i][1]));
            ASSERT_TRUE(memory.write_u32(entry + pointer_size + 8, 0));
        }
    }

    void write_mouse_format(GuestAddr address, bool x64, u32 size) {
        write_data_format(address, x64, size,
                          {{0, 0x001}, {4, 0x101}, {8, 0x201},
                           {12, 0x004}, {13, 0x104}, {14, 0x204}});
    }

    static constexpr GuestAddr DATA_BASE = 0x10000;
    static constexpr GuestAddr STACK_BASE = 0x80000;
    static constexpr GuestAddr THUNK_BASE = 0x70000000;
    static constexpr GuestAddr IID_ADDR = DATA_BASE;
    static constexpr GuestAddr INSTANCE = 0x400000;
    static constexpr GuestAddr OUTPUT = DATA_BASE + 0x100;

    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    ThunkRegistry thunks{THUNK_BASE};
    DirectInputManager mgr;
    DllExports exports;
};

TEST_F(Dinput8Test, RegistersFiveArgumentStdcallSignature) {
    EXPECT_EQ(exports.entries.front().name, "DirectInput8Create");
    EXPECT_EQ(exports.entries.front().stdcall_bytes, 20u);
}

TEST_F(Dinput8Test, CreatesIDirectInput8A) {
    constexpr u32 SENTINEL = 0xA5A5A5A5u;
    ASSERT_TRUE(memory.write_u32(OUTPUT, SENTINEL).is_ok());
    set_args(IID_ADDR, OUTPUT);

    exports.entries.front().handler(marshaler);

    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), DI_OK);
    const u32 object = memory.read_u32(OUTPUT).value();
    EXPECT_NE(object, 0u);
    EXPECT_NE(object, SENTINEL);
    // Object starts with the DI8 vtable pointer.
    EXPECT_NE(memory.read_u32(object).value(), 0u);
}

// Results, output and module loads measured on Windows 11 x86 and x64:
// tools/oracle_probe/dinput_module_load_probe{32,64}.expected.
TEST_F(Dinput8Test, CreateReportsNativeErrorsInNativeOrder) {
    constexpr GuestAddr kUnknownIid = DATA_BASE + 0x40;
    constexpr GuestAddr kBogusIid = DATA_BASE + 0x60;
    constexpr u8 kIidUnknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    ASSERT_TRUE(memory.write_bytes(kUnknownIid, kIidUnknown, sizeof(kIidUnknown)).is_ok());
    ASSERT_TRUE(memory.write_u32(kBogusIid, 1).is_ok());
    struct Case { GuestAddr instance; u32 version; GuestAddr iid; u32 hr; };
    const Case cases[] = {
        {INSTANCE, 0, IID_ADDR, 0x80070015u},      {INSTANCE, 1, IID_ADDR, 0x80070481u},
        {INSTANCE, 0x0300, IID_ADDR, 0x80070481u}, {INSTANCE, 0x07FF, IID_ADDR, 0x80070481u},
        {INSTANCE, 0x0800, IID_ADDR, DI_OK},       {INSTANCE, 0x0801, IID_ADDR, 0x8007047Eu},
        {INSTANCE, 0x0900, IID_ADDR, 0x8007047Eu}, {INSTANCE, 0xFFFFFFFFu, IID_ADDR, 0x8007047Eu},
        {0, 0x0900, IID_ADDR, 0x80070057u},        {INSTANCE, 0x0900, kBogusIid, E_NOINTERFACE},
        {0, 0x0800, kBogusIid, E_NOINTERFACE},     {0x1230000, 0x0800, IID_ADDR, 0x80070057u},
        {INSTANCE, 0x0800, kUnknownIid, DI_OK},
    };
    for (const bool x64 : {false, true}) {
        for (const Case& c : cases) {
            ASSERT_TRUE(memory.write_u64(OUTPUT, 0x5555555555555555ull).is_ok());
            EXPECT_EQ(mgr.direct_input8_create_initialized(c.instance, c.version, c.iid, OUTPUT, 0, x64), c.hr)
                << std::hex << "instance " << c.instance << " version " << c.version << " x64 " << x64;
            const u64 out = x64 ? memory.read_u64(OUTPUT).value() : memory.read_u32(OUTPUT).value();
            EXPECT_EQ(out != 0, c.hr == DI_OK);
        }
    }
}

TEST_F(Dinput8Test, CreateLoadsTheModulesWindowsLoads) {
    std::vector<std::string> loaded;
    mgr.set_module_loader([&](std::string_view dll) { loaded.emplace_back(dll); });
    const auto has = [&](const char* dll) {
        return std::find(loaded.begin(), loaded.end(), dll) != loaded.end();
    };
    const auto expect_backend = [&](const char* what) {
        for (const char* dll : {"hid.dll", "setupapi.dll", "cfgmgr32.dll", "winmm.dll",
                                "wintrust.dll", "crypt32.dll"}) {
            EXPECT_TRUE(has(dll)) << what << ' ' << dll;
        }
        loaded.clear();
    };
    // A NULL output pointer is refused before anything loads.
    EXPECT_EQ(mgr.direct_input8_create_initialized(INSTANCE, 0x0800, IID_ADDR, 0, 0, true), 0x80004003u);
    EXPECT_TRUE(loaded.empty());
    // Every other call loads them, a failing one included.
    (void)mgr.direct_input8_create_initialized(INSTANCE, 0x0800, IID_ADDR, OUTPUT, 0, true);
    expect_backend("success");
    (void)mgr.direct_input8_create_initialized(INSTANCE, 0x0900, IID_ADDR, OUTPUT, 0, true);
    expect_backend("bad version");
    (void)mgr.direct_input8_create_initialized(0, 0x0800, IID_ADDR, OUTPUT, 0, false);
    expect_backend("null instance");
    (void)mgr.direct_input8_create(0, 0x0800, IID_ADDR, OUTPUT, 0, true);
    expect_backend("CoCreateInstance");
    (void)mgr.direct_input_create(INSTANCE, 0x0700, OUTPUT, 0);
    expect_backend("dinput.dll");
}

TEST_F(Dinput8Test, GetObjectInfoUsesNativeIdentityAndActiveGuestOffsets) {
    // Native x86/x64 A/W values from dinput_object_info_probe.expected.
    constexpr GuestAddr keyboard_guid = DATA_BASE + 0x200;
    constexpr GuestAddr device_output = DATA_BASE + 0x220;
    constexpr GuestAddr format = DATA_BASE + 0x240;
    constexpr GuestAddr info = DATA_BASE + 0x380;
    constexpr GuestAddr count = DATA_BASE + 0x650;
    constexpr GuestAddr events = DATA_BASE + 0x660;
    constexpr GuestAddr property = DATA_BASE + 0x700;
    constexpr std::array<u8, 16> keyboard{
        0x61, 0x2b, 0x1d, 0x6f, 0xa0, 0xd5, 0xcf, 0x11,
        0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0, 0};
    ASSERT_TRUE(memory.write_bytes(keyboard_guid, keyboard.data(), keyboard.size()));
    ASSERT_TRUE(memory.write_u32(property + 16, 16));
    for (bool x64 : {false, true}) {
        for (bool wide : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "x64=" << x64 << " wide=" << wide);
            auto iid = std::to_array(kIidDirectInput8A);
            iid[0] += wide;
            ASSERT_TRUE(memory.write_bytes(IID_ADDR, iid.data(), iid.size()));
            ASSERT_EQ(mgr.direct_input8_create(0, 0x0800, IID_ADDR, OUTPUT, 0, x64), DI_OK);
            const auto di = x64 ? memory.read_u64(OUTPUT).value() : memory.read_u32(OUTPUT).value();
            ASSERT_EQ(mgr.create_device(di, keyboard_guid, device_output, 0), DI_OK);
            const auto device = x64 ? memory.read_u64(device_output).value()
                                    : memory.read_u32(device_output).value();
            std::array<u8, 576> sentinel;
            sentinel.fill(0xcc);
            const u32 dx3 = wide ? 552 : 292;
            const u32 full = dx3 + 24;
            ASSERT_TRUE(memory.write_bytes(info, sentinel.data(), sentinel.size()));
            ASSERT_TRUE(memory.write_u32(info, full));
            EXPECT_EQ(mgr.device_get_object_info(device, 0, 0, 1), 0x80004003u);
            EXPECT_EQ(mgr.device_get_object_info(device, info, 0x1e, 1), 0x80070002u);
            EXPECT_EQ(mgr.device_get_object_info(device, info, 0, 0), DIERR_INVALIDPARAM);
            EXPECT_EQ(mgr.device_get_object_info(device, info, 0x70004, 3), 0x80004001u);
            EXPECT_EQ(memory.read_u32(info + 20).value(), 0xccccccccu);
            EXPECT_EQ(mgr.device_get_object_info(device, info, 0x1e04, 2), DI_OK);
            write_data_format(format, x64, 16, {{12, 0x1e0c}, {13, 0x8000000c}});
            ASSERT_EQ(mgr.device_set_data_format(device, format), DI_OK);
            ASSERT_TRUE(memory.write_bytes(info, sentinel.data(), sentinel.size()));
            ASSERT_TRUE(memory.write_u32(info, dx3));
            EXPECT_EQ(mgr.device_get_object_info(device, info, 12, 1), DI_OK);
            EXPECT_EQ(memory.read_u32(info + 4).value(), 0x55728220u);
            EXPECT_EQ(memory.read_u32(info + 20).value(), 0x1eu);
            EXPECT_EQ(memory.read_u32(info + 24).value(), 0x1e04u);
            EXPECT_EQ(memory.read_u8(info + 32).value(), 'A');
            EXPECT_EQ(memory.read_u8(info + dx3 - 1).value(), wide ? 0u : 0xccu);
            EXPECT_EQ(memory.read_u8(info + dx3).value(), 0xcc);
            ASSERT_TRUE(memory.write_u32(info, full));
            EXPECT_EQ(mgr.device_get_object_info(device, info, 0xffffffff, 1), 0x80070002u);
            EXPECT_EQ(mgr.device_get_object_info(device, info, 0x1e, 1), 0x80070002u);
            EXPECT_EQ(mgr.device_get_object_info(device, info, 13, 1), 0x80070002u);
            EXPECT_EQ(mgr.device_get_object_info(device, info, 0x1e0c, 2), 0x80070002u);
            EXPECT_EQ(mgr.device_get_object_info(device, info, 0x80001e04, 2), DI_OK);
            EXPECT_EQ(memory.read_u32(info + dx3).value(), 0u);
            ASSERT_TRUE(memory.write_u32(info, full - 1));
            EXPECT_EQ(mgr.device_get_object_info(device, info, 12, 1), DIERR_INVALIDPARAM);

            ASSERT_EQ(mgr.device_set_property(device, 1, property), DI_OK);
            ASSERT_EQ(mgr.device_acquire(device), DI_OK);
            mgr.note_key_transition('A', true);
            for (int repeat = 0; repeat < 20; ++repeat) {
                mgr.note_key_transition('A', true, /*repeat=*/true);
            }
            mgr.note_key_transition('A', false);
            mgr.note_key_transition('B', true);
            ASSERT_TRUE(memory.write_u32(count, 8));
            const u32 record_size = x64 ? 24 : 20;
            ASSERT_EQ(mgr.device_get_device_data(device, record_size, events, count, 0), DI_OK);
            EXPECT_EQ(memory.read_u32(count).value(), 2u);
            EXPECT_EQ(memory.read_u32(events).value(), 12u);
            EXPECT_EQ(memory.read_u32(events + 4).value(), 0x80u);
            EXPECT_EQ(memory.read_u32(events + record_size).value(), 12u);
            EXPECT_EQ(memory.read_u32(events + record_size + 4).value(), 0u);
            EXPECT_EQ(mgr.device_release(device), 0u);
            EXPECT_EQ(mgr.release(di), 0u);
        }
    }
}

TEST_F(Dinput8Test, MouseImmediateStateReportsAccumulatedRelativeMotionOnce) {
    constexpr GuestAddr MOUSE_GUID = DATA_BASE + 0x200;
    constexpr GuestAddr DEVICE_OUTPUT = DATA_BASE + 0x220;
    constexpr GuestAddr DATA_FORMAT = DATA_BASE + 0x240;
    constexpr GuestAddr MOUSE_STATE = DATA_BASE + 0x280;
    const std::array<u8, 16> sys_mouse_guid = {
        0x60, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11,
        0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
    };
    ASSERT_TRUE(memory.write_bytes(MOUSE_GUID, sys_mouse_guid.data(),
                                   sys_mouse_guid.size()).is_ok());
    write_mouse_format(DATA_FORMAT, false, 16);

    ASSERT_EQ(mgr.direct_input8_create(0, 0x0800, IID_ADDR, OUTPUT, 0, /*is_64bit=*/false), DI_OK);
    const u32 object = memory.read_u32(OUTPUT).value();
    ASSERT_EQ(mgr.create_device(object, MOUSE_GUID, DEVICE_OUTPUT, 0), DI_OK);
    const u32 device = memory.read_u32(DEVICE_OUTPUT).value();
    ASSERT_EQ(mgr.device_set_data_format(device, DATA_FORMAT), DI_OK);
    ASSERT_EQ(mgr.device_acquire(device), DI_OK);

    // Device deltas, as the host reports them (NSEvent deltaX/deltaY);
    // sub-count motion carries over rather than being lost.
    mgr.note_mouse_motion(12.0, -7.0);
    mgr.note_mouse_motion(2.5, 8.0);
    mgr.note_mouse_motion(0.5, 0.0);
    ASSERT_EQ(mgr.device_get_device_state(device, 16, MOUSE_STATE), DI_OK);
    EXPECT_EQ(static_cast<i32>(memory.read_u32(MOUSE_STATE).value()), 15);
    EXPECT_EQ(static_cast<i32>(memory.read_u32(MOUSE_STATE + 4).value()), 1);

    ASSERT_EQ(mgr.device_get_device_state(device, 16, MOUSE_STATE), DI_OK);
    EXPECT_EQ(memory.read_u32(MOUSE_STATE).value(), 0u);
    EXPECT_EQ(memory.read_u32(MOUSE_STATE + 4).value(), 0u);
}

// dinput.h DIMOUSESTATE: LONG lX, lY, lZ (the wheel); DIMOFS_Z = 8 is its
// buffered dwOfs. The wheel delta is the signed WHEEL_DELTA-unit value.
TEST_F(Dinput8Test, MouseWheelIsTheZAxisInStateAndBuffer) {
    constexpr GuestAddr MOUSE_GUID = DATA_BASE + 0x200;
    constexpr GuestAddr DEVICE_OUTPUT = DATA_BASE + 0x220;
    constexpr GuestAddr DATA_FORMAT = DATA_BASE + 0x240;
    constexpr GuestAddr PROP = DATA_BASE + 0x260;
    constexpr GuestAddr MOUSE_STATE = DATA_BASE + 0x280;
    constexpr GuestAddr COUNT = DATA_BASE + 0x2A0;
    constexpr GuestAddr RECORDS = DATA_BASE + 0x300;
    constexpr GuestAddr DIPROP_BUFFERSIZE = 1;
    constexpr u32 DIMOFS_Z = 8;
    const std::array<u8, 16> sys_mouse_guid = {
        0x60, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11,
        0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
    };
    ASSERT_TRUE(memory.write_bytes(MOUSE_GUID, sys_mouse_guid.data(),
                                   sys_mouse_guid.size()).is_ok());
    write_mouse_format(DATA_FORMAT, false, 16);
    ASSERT_TRUE(memory.write_u32(PROP + 0, 20).is_ok());
    ASSERT_TRUE(memory.write_u32(PROP + 4, 16).is_ok());
    ASSERT_TRUE(memory.write_u32(PROP + 16, 8).is_ok());

    ASSERT_EQ(mgr.direct_input8_create(0, 0x0800, IID_ADDR, OUTPUT, 0, /*is_64bit=*/false), DI_OK);
    const u32 object = memory.read_u32(OUTPUT).value();
    ASSERT_EQ(mgr.create_device(object, MOUSE_GUID, DEVICE_OUTPUT, 0), DI_OK);
    const u32 device = memory.read_u32(DEVICE_OUTPUT).value();
    ASSERT_EQ(mgr.device_set_data_format(device, DATA_FORMAT), DI_OK);
    ASSERT_EQ(mgr.device_set_property(device, DIPROP_BUFFERSIZE, PROP), DI_OK);
    ASSERT_EQ(mgr.device_acquire(device), DI_OK);

    mgr.note_mouse_wheel(120);
    mgr.note_mouse_wheel(-360);
    mgr.note_mouse_wheel(0);
    ASSERT_EQ(mgr.device_get_device_state(device, 16, MOUSE_STATE), DI_OK);
    EXPECT_EQ(static_cast<i32>(memory.read_u32(MOUSE_STATE + 8).value()), -240);
    ASSERT_EQ(mgr.device_get_device_state(device, 16, MOUSE_STATE), DI_OK);
    EXPECT_EQ(memory.read_u32(MOUSE_STATE + 8).value(), 0u) << "read once";

    ASSERT_TRUE(memory.write_u32(COUNT, 8).is_ok());
    ASSERT_EQ(mgr.device_get_device_data(device, 20, RECORDS, COUNT, 0), DI_OK);
    ASSERT_EQ(memory.read_u32(COUNT).value(), 2u) << "a zero delta is no event";
    EXPECT_EQ(memory.read_u32(RECORDS + 0).value(), DIMOFS_Z);
    EXPECT_EQ(static_cast<i32>(memory.read_u32(RECORDS + 4).value()), 120);
    EXPECT_EQ(memory.read_u32(RECORDS + 20).value(), DIMOFS_Z);
    EXPECT_EQ(static_cast<i32>(memory.read_u32(RECORDS + 24).value()), -360);
}

// dinput.h DIDEVICEOBJECTDATA is DWORD x4 + UINT_PTR uAppData: 20 bytes on
// x86, 24 on x64; DIDEVICEOBJECTDATA_DX3 is 16. Expected results are
// tools/oracle_probe/dinput_device_data_probe.expected: a DirectInput 8 device
// takes only its own size and refuses others with DIERR_INVALIDPARAM, count
// untouched; a pre-8 device takes 16 and returns DI_OK writing nothing for any
// other. Skyrim SE (x64) passes 24; refusing it left its count stale and it
// walked uninitialized records.
TEST_F(Dinput8Test, GetDeviceDataTakesExactlyTheInterfaceRecordSize) {
    constexpr GuestAddr MOUSE_GUID = DATA_BASE + 0x200;
    constexpr GuestAddr DEVICE_OUTPUT = DATA_BASE + 0x220;
    constexpr GuestAddr DATA_FORMAT = DATA_BASE + 0x240;
    constexpr GuestAddr PROP = DATA_BASE + 0x280;
    constexpr GuestAddr COUNT = DATA_BASE + 0x2A0;
    constexpr GuestAddr RECORDS = DATA_BASE + 0x300;
    constexpr GuestAddr DIPROP_BUFFERSIZE = 1;
    constexpr u32 DIMOFS_BUTTON0 = 12;
    const std::array<u8, 16> sys_mouse_guid = {
        0x60, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11,
        0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00,
    };
    ASSERT_TRUE(memory.write_bytes(MOUSE_GUID, sys_mouse_guid.data(),
                                   sys_mouse_guid.size()).is_ok());
    ASSERT_TRUE(memory.write_u32(PROP + 0, 20).is_ok());
    ASSERT_TRUE(memory.write_u32(PROP + 4, 16).is_ok());
    ASSERT_TRUE(memory.write_u32(PROP + 16, 8).is_ok());

    enum class Kind { Di8x64, Di8x86, Legacy };
    const auto buffered_mouse = [&](Kind kind) -> GuestAddr {
        EXPECT_TRUE(memory.write_u64(OUTPUT, 0).is_ok());
        EXPECT_TRUE(memory.write_u64(DEVICE_OUTPUT, 0).is_ok());
        const bool is_64bit = kind == Kind::Di8x64;
        if (kind == Kind::Legacy) {
            EXPECT_EQ(mgr.direct_input_create(0, 0x0700, OUTPUT, 0), DI_OK);
        } else {
            EXPECT_EQ(mgr.direct_input8_create(0, 0x0800, IID_ADDR, OUTPUT, 0,
                                               is_64bit), DI_OK);
        }
        const GuestAddr object = is_64bit ? memory.read_u64(OUTPUT).value()
                                          : memory.read_u32(OUTPUT).value();
        EXPECT_EQ(mgr.create_device(object, MOUSE_GUID, DEVICE_OUTPUT, 0),
                  DI_OK);
        const GuestAddr device = is_64bit
            ? memory.read_u64(DEVICE_OUTPUT).value()
            : memory.read_u32(DEVICE_OUTPUT).value();
        write_mouse_format(DATA_FORMAT, is_64bit, 16);
        EXPECT_EQ(mgr.device_set_data_format(device, DATA_FORMAT), DI_OK);
        EXPECT_EQ(mgr.device_set_property(device, DIPROP_BUFFERSIZE, PROP),
                  DI_OK);
        EXPECT_EQ(mgr.device_acquire(device), DI_OK);
        mgr.note_mouse_button(0, true);
        mgr.note_mouse_button(0, false);
        return device;
    };
    const auto get = [&](GuestAddr device, u32 size) {
        EXPECT_TRUE(memory.write_u32(COUNT, 7).is_ok());
        return mgr.device_get_device_data(device, size, RECORDS, COUNT, 0);
    };

    for (const Kind kind : {Kind::Di8x64, Kind::Di8x86}) {
        const u32 native = kind == Kind::Di8x64 ? 24u : 20u;
        const GuestAddr device = buffered_mouse(kind);
        for (const u32 wrong : {0u, 16u, 20u, 24u, 28u}) {
            if (wrong == native) continue;
            EXPECT_EQ(get(device, wrong), DIERR_INVALIDPARAM) << wrong;
            EXPECT_EQ(memory.read_u32(COUNT).value(), 7u) << wrong;
        }
        ASSERT_TRUE(memory.write_bytes(RECORDS, std::vector<u8>(64, 0xCC).data(),
                                       64).is_ok());
        ASSERT_EQ(get(device, native), DI_OK);
        ASSERT_EQ(memory.read_u32(COUNT).value(), 2u);
        EXPECT_EQ(memory.read_u32(RECORDS + 0).value(), DIMOFS_BUTTON0);
        EXPECT_EQ(memory.read_u32(RECORDS + 4).value(), 0x80u);
        EXPECT_EQ(memory.read_u32(RECORDS + native + 0).value(),
                  DIMOFS_BUTTON0);
        EXPECT_EQ(memory.read_u32(RECORDS + native + 4).value(), 0u);
        // uAppData fills the record's tail: a UINT_PTR of the caller's size.
        EXPECT_EQ(memory.read_u32(RECORDS + 16).value(), 0u);
        if (native == 24) EXPECT_EQ(memory.read_u32(RECORDS + 20).value(), 0u);
    }

    const GuestAddr legacy = buffered_mouse(Kind::Legacy);
    EXPECT_EQ(get(legacy, 20), DI_OK);
    EXPECT_EQ(memory.read_u32(COUNT).value(), 7u) << "nothing written";
    ASSERT_EQ(get(legacy, 16), DI_OK);
    ASSERT_EQ(memory.read_u32(COUNT).value(), 2u) << "events kept";
    EXPECT_EQ(memory.read_u32(RECORDS + 16 + 4).value(), 0u);
}

TEST_F(Dinput8Test, RejectsNullOutputPointer) {
    set_args(IID_ADDR, 0);

    exports.entries.front().handler(marshaler);

    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0x80004003u);
}

TEST_F(Dinput8Test, RejectsUnknownIid) {
    u8 bogus[16]{};
    std::memset(bogus, 0x11, sizeof(bogus));
    ASSERT_TRUE(memory.write_bytes(IID_ADDR, bogus, sizeof(bogus)).is_ok());
    ASSERT_TRUE(memory.write_u32(OUTPUT, 0xA5A5A5A5u).is_ok());
    set_args(IID_ADDR, OUTPUT);

    exports.entries.front().handler(marshaler);

    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), E_NOINTERFACE);
    EXPECT_EQ(memory.read_u32(OUTPUT).value(), 0u);
}

TEST_F(Dinput8Test, NativeMouseButtonsRemainHeldAcrossImmediatePollsWithoutKeyboardEvents) {
    // Microsoft Learn "Immediate Mouse Data": rgbButtons' high bit is the
    // current held state, not a consumable click latch. Buffered down/up
    // records are independent of GetDeviceState reads.
    constexpr GuestAddr MOUSE_GUID = DATA_BASE + 0x200;
    constexpr GuestAddr DEVICE_OUTPUT = DATA_BASE + 0x220;
    constexpr GuestAddr DATA_FORMAT = DATA_BASE + 0x240;
    constexpr GuestAddr STATE = DATA_BASE + 0x280;
    constexpr GuestAddr PROP = DATA_BASE + 0x2A0;
    constexpr GuestAddr COUNT = DATA_BASE + 0x2C0;
    constexpr GuestAddr EVENTS = DATA_BASE + 0x300;
    const std::array<u8, 16> guid = {
        0x60, 0x2B, 0x1D, 0x6F, 0xA0, 0xD5, 0xCF, 0x11,
        0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
    ASSERT_TRUE(memory.write_bytes(MOUSE_GUID, guid.data(), guid.size()));
    ASSERT_TRUE(memory.write_u32(PROP + 0, 20));
    ASSERT_TRUE(memory.write_u32(PROP + 4, 16));
    ASSERT_TRUE(memory.write_u32(PROP + 8, 0));
    ASSERT_TRUE(memory.write_u32(PROP + 12, 0));
    ASSERT_TRUE(memory.write_u32(PROP + 16, 8));
    windowing::CocoaBridge bridge;
    mgr.set_cocoa_bridge(&bridge);
    struct ResetBridge {
        DirectInputManager& manager;
        ~ResetBridge() { manager.set_cocoa_bridge(nullptr); }
    } reset{mgr};
    u32 keyboard_events = 0, mouse_events = 0;
    bridge.set_native_input_callbacks(
        [&](u32, bool, bool) { ++keyboard_events; },
        [&](u32 button, bool down, windowing::HWND) {
            ++mouse_events;
            mgr.note_mouse_button(button, down);
        }, {});
    constexpr std::array<u32, 3> buttons = {0x01, 0x02, 0x04};
    for (const bool wide : {false, true}) {
        for (const u32 state_size : {16u, 20u}) {
            SCOPED_TRACE(::testing::Message() << "wide=" << wide << " bytes=" << state_size);
            ASSERT_EQ(mgr.direct_input8_create(0, 0x0800, IID_ADDR, OUTPUT, 0, wide), DI_OK);
            const GuestAddr object = wide ? memory.read_u64(OUTPUT).value()
                                          : memory.read_u32(OUTPUT).value();
            ASSERT_EQ(mgr.create_device(object, MOUSE_GUID, DEVICE_OUTPUT, 0), DI_OK);
            const GuestAddr device = wide ? memory.read_u64(DEVICE_OUTPUT).value()
                                          : memory.read_u32(DEVICE_OUTPUT).value();
            write_mouse_format(DATA_FORMAT, wide, state_size);
            ASSERT_EQ(mgr.device_set_data_format(device, DATA_FORMAT), DI_OK);
            ASSERT_EQ(mgr.device_set_property(device, 1, PROP), DI_OK); // DIPROP_BUFFERSIZE
            ASSERT_EQ(mgr.device_acquire(device), DI_OK);
            for (usize button = 0; button < buttons.size(); ++button) {
                SCOPED_TRACE(button);
                bridge.note_native_mouse_button_transition(buttons[button], true, 0);
                EXPECT_TRUE(bridge.native_key_is_down(buttons[button]));
                for (int poll = 0; poll < 2; ++poll) {
                    ASSERT_EQ(mgr.device_get_device_state(device, state_size, STATE), DI_OK);
                    for (u32 i = 0; i < state_size - 12; ++i)
                        EXPECT_EQ(memory.read_u8(STATE + 12 + i).value(), i == button ? 0x80u : 0u);
                }
                bridge.note_native_mouse_button_transition(buttons[button], false, 0);
                EXPECT_FALSE(bridge.native_key_is_down(buttons[button]));
                ASSERT_EQ(mgr.device_get_device_state(device, state_size, STATE), DI_OK);
                for (u32 i = 0; i < state_size - 12; ++i)
                    EXPECT_EQ(memory.read_u8(STATE + 12 + i).value(), 0u);
                const u32 record_size = wide ? 24u : 20u;
                ASSERT_TRUE(memory.write_u32(COUNT, 2));
                ASSERT_EQ(mgr.device_get_device_data(device, record_size, EVENTS, COUNT, 0), DI_OK);
                ASSERT_EQ(memory.read_u32(COUNT).value(), 2u);
                EXPECT_EQ(memory.read_u32(EVENTS + 0).value(), 12u + button);
                EXPECT_EQ(memory.read_u32(EVENTS + 4).value(), 0x80u);
                EXPECT_EQ(memory.read_u32(EVENTS + record_size + 0).value(), 12u + button);
                EXPECT_EQ(memory.read_u32(EVENTS + record_size + 4).value(), 0u);
            }
            ASSERT_EQ(mgr.device_unacquire(device), DI_OK);
        }
    }
    EXPECT_EQ(mouse_events, 24u);
    EXPECT_EQ(keyboard_events, 0u);
}

} // namespace
