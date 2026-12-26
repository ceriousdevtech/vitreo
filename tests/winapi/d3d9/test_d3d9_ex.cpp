/// @file test_d3d9_ex.cpp
/// @brief Direct3D 9Ex: Direct3DCreate9Ex, IDirect3D9Ex, IDirect3DDevice9Ex,
///        IDirect3DSwapChain9Ex. Part of the D3D9 frontend contract tests.
///
/// Expected values come from the SDK headers (d3d9ex_sdk.hpp, generated from
/// shared\d3d9.h / d3d9types.h), Microsoft Learn (quoted next to each check),
/// and tools/oracle_probe/d3d9ex_probe{32,64}.winoracle-gpu.expected.

#include "d3d9_test_fixture.hpp"

#include <winapi/common/display_device_identity.hpp>
#include <winapi/graphics/d3d9/d3d9ex_sdk.hpp>

#include <array>

using namespace vitreo;
using namespace vitreo::winapi;
using vitreo::winapi::d3d9_test::D3D9ManagerTest;
namespace sdk = vitreo::winapi::d3d9::sdk;

namespace {

constexpr usize kSlotGetAdapterModeCount = 6;
constexpr usize kSlotEnumAdapterModes = 7;
constexpr usize kSlotCreateDevice = 16;
constexpr usize kSlotModeCountEx = 17;
constexpr usize kSlotEnumModesEx = 18;
constexpr usize kSlotDisplayModeEx = 19;
constexpr usize kSlotCreateDeviceEx = 20;
constexpr usize kSlotGetAdapterLuid = 21;

constexpr usize kDevTestCooperativeLevel = 3;
constexpr usize kDevGetSwapChain = 14;
constexpr usize kDevReset = 16;
constexpr usize kDevPresent = 17;
constexpr usize kDevCreateTexture = 23;
constexpr usize kDevCreateVolumeTexture = 24;
constexpr usize kDevCreateCubeTexture = 25;
constexpr usize kDevCreateVertexBuffer = 26;
constexpr usize kDevCreateIndexBuffer = 27;
constexpr usize kDevCreateRenderTarget = 28;
constexpr usize kDevSetRenderState = 57;
constexpr usize kDevGetRenderState = 58;
constexpr usize kDevConvolution = 119;
constexpr usize kDevComposeRects = 120;
constexpr usize kDevPresentEx = 121;
constexpr usize kDevGetGpuPriority = 122;
constexpr usize kDevSetGpuPriority = 123;
constexpr usize kDevWaitForVBlank = 124;
constexpr usize kDevResidency = 125;
constexpr usize kDevSetLatency = 126;
constexpr usize kDevGetLatency = 127;
constexpr usize kDevCheckDeviceState = 128;
constexpr usize kDevCreateRenderTargetEx = 129;
constexpr usize kDevCreateOffscreenEx = 130;
constexpr usize kDevCreateDepthStencilEx = 131;
constexpr usize kDevResetEx = 132;
constexpr usize kDevDisplayModeEx = 133;

constexpr usize kChainGetLastPresentCount = 10;
constexpr usize kChainGetPresentStats = 11;
constexpr usize kChainDisplayModeEx = 12;

constexpr u32 D3DCREATE_HARDWARE_VERTEXPROCESSING = 0x40;
constexpr u32 D3DFMT_A8R8G8B8_ = 21;
constexpr u32 D3DUSAGE_RENDERTARGET_ = 1;
constexpr u32 D3DUSAGE_DYNAMIC_ = 0x200;
constexpr u32 D3DRS_FOGCOLOR = 34;

class D3D9ExTest : public D3D9ManagerTest {
protected:
    static constexpr GuestAddr kOut = SCRATCH_ADDR + 0xA00;
    static constexpr GuestAddr kOut2 = SCRATCH_ADDR + 0xA04;
    static constexpr GuestAddr kStruct = SCRATCH_ADDR + 0xA40;
    static constexpr GuestAddr kModeEx = SCRATCH_ADDR + 0xA80;

    u32 create_ex_factory() {
        EXPECT_TRUE(memory_.write_u32(cpu_.gpr.rsp + 4, D3D_SDK_VERSION).is_ok());
        EXPECT_TRUE(memory_.write_u32(cpu_.gpr.rsp + 8, kOut).is_ok());
        export_named("Direct3DCreate9Ex").handler(marshaler_);
        EXPECT_EQ(static_cast<u32>(cpu_.gpr.rax), D3D_OK);
        return memory_.read_u32(kOut).value();
    }

    /// Direct3DCreate9Ex from a long-mode caller: the out pointer is 8 bytes.
    u32 create_ex_factory_x64(GuestAddr out) {
        EXPECT_TRUE(memory_.write_u64(out, UINT64_MAX).is_ok());
        cpu_.gpr.rcx = D3D_SDK_VERSION;
        cpu_.gpr.rdx = out;
        export_named("Direct3DCreate9Ex").handler(marshaler_);
        EXPECT_EQ(static_cast<u32>(cpu_.gpr.rax), D3D_OK);
        const u64 object = memory_.read_u64(out).value();
        EXPECT_LE(object, 0xFFFFFFFFull);
        return static_cast<u32>(object);
    }

    /// Windowed present parameters with a swap effect, count and flags.
    void write_pp(u32 swap_effect, u32 buffers, u32 flags = 0,
                  u32 windowed = 1, u32 multisample = 0) {
        write_present_parameters(640, 480);
        ASSERT_TRUE(memory_.write_u32(PRESENT_ADDR + 12, buffers).is_ok());
        ASSERT_TRUE(memory_.write_u32(PRESENT_ADDR + 16, multisample).is_ok());
        ASSERT_TRUE(memory_.write_u32(PRESENT_ADDR + 24, swap_effect).is_ok());
        ASSERT_TRUE(memory_.write_u32(PRESENT_ADDR + 32, windowed).is_ok());
        ASSERT_TRUE(memory_.write_u32(PRESENT_ADDR + 44, flags).is_ok());
    }

    u32 create_device_ex(u32 factory, u32 behavior = 0, GuestAddr mode = 0) {
        return invoke_method(kSlotCreateDeviceEx,
                             {factory, 0, 1, TEST_HWND,
                              D3DCREATE_HARDWARE_VERTEXPROCESSING | behavior,
                              static_cast<u32>(PRESENT_ADDR),
                              static_cast<u32>(mode),
                              static_cast<u32>(DEVICE_OUT_ADDR)});
    }

    u32 ex_device(u32 behavior = 0, u32 swap_effect = 1, u32 buffers = 1) {
        const u32 factory = create_ex_factory();
        write_pp(swap_effect, buffers);
        EXPECT_EQ(create_device_ex(factory, behavior), D3D_OK);
        return memory_.read_u32(DEVICE_OUT_ADDR).value();
    }

    u32 query(D3D9InterfaceId iface, u32 object,
              const std::array<u8, 16>& iid) {
        EXPECT_TRUE(memory_.write_bytes(IID_ADDR, iid.data(), iid.size()).is_ok());
        return invoke(iface, 0, {object, static_cast<u32>(IID_ADDR),
                                 static_cast<u32>(kOut2)});
    }

    u32 implicit_chain(u32 device) {
        EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevGetSwapChain,
                         {device, 0, static_cast<u32>(kOut2)}),
                  D3D_OK);
        return memory_.read_u32(kOut2).value();
    }

    u32 last_present_count(u32 chain) {
        EXPECT_EQ(invoke(D3D9InterfaceId::SwapChain, kChainGetLastPresentCount,
                         {chain, static_cast<u32>(kOut)}),
                  D3D_OK);
        return memory_.read_u32(kOut).value();
    }
};

} // namespace

// =============================================================================
// Direct3DCreate9Ex and the IDirect3D9Ex factory
// =============================================================================

TEST_F(D3D9ExTest, VtablesAppendTheExSlotsWithTheirStdcallSizes) {
    // SDK shared\d3d9.h: IDirect3D9Ex adds 5 methods, IDirect3DDevice9Ex
    // 15, IDirect3DSwapChain9Ex 3. Callee-pop bytes are 4 * (1 + args).
    EXPECT_EQ(d3d9_interface_method_count(D3D9InterfaceId::Direct3D9), 22u);
    EXPECT_EQ(d3d9_interface_method_count(D3D9InterfaceId::Device), 134u);
    EXPECT_EQ(d3d9_interface_method_count(D3D9InterfaceId::SwapChain), 13u);
    usize count = 0;
    const auto* factory = d3d9_interface_methods(D3D9InterfaceId::Direct3D9, count);
    const std::array<std::pair<const char*, u16>, 5> factory_ex{{
        {"GetAdapterModeCountEx", 12}, {"EnumAdapterModesEx", 20},
        {"GetAdapterDisplayModeEx", 16}, {"CreateDeviceEx", 32},
        {"GetAdapterLUID", 12}}};
    for (usize i = 0; i < factory_ex.size(); ++i) {
        EXPECT_STREQ(factory[17 + i].name, factory_ex[i].first);
        EXPECT_EQ(factory[17 + i].stdcall_bytes, factory_ex[i].second);
    }
    const auto* device = d3d9_interface_methods(D3D9InterfaceId::Device, count);
    const std::array<std::pair<const char*, u16>, 15> device_ex{{
        {"SetConvolutionMonoKernel", 20}, {"ComposeRects", 36},
        {"PresentEx", 24}, {"GetGPUThreadPriority", 8},
        {"SetGPUThreadPriority", 8}, {"WaitForVBlank", 8},
        {"CheckResourceResidency", 12}, {"SetMaximumFrameLatency", 8},
        {"GetMaximumFrameLatency", 8}, {"CheckDeviceState", 8},
        {"CreateRenderTargetEx", 40}, {"CreateOffscreenPlainSurfaceEx", 32},
        {"CreateDepthStencilSurfaceEx", 40}, {"ResetEx", 12},
        {"GetDisplayModeEx", 16}}};
    for (usize i = 0; i < device_ex.size(); ++i) {
        EXPECT_STREQ(device[119 + i].name, device_ex[i].first);
        EXPECT_EQ(device[119 + i].stdcall_bytes, device_ex[i].second);
    }
    const auto* chain = d3d9_interface_methods(D3D9InterfaceId::SwapChain, count);
    EXPECT_STREQ(chain[10].name, "GetLastPresentCount");
    EXPECT_EQ(chain[10].stdcall_bytes, 8);
    EXPECT_STREQ(chain[11].name, "GetPresentStats");
    EXPECT_EQ(chain[11].stdcall_bytes, 8);
    EXPECT_STREQ(chain[12].name, "GetDisplayModeEx");
    EXPECT_EQ(chain[12].stdcall_bytes, 12);
}

TEST_F(D3D9ExTest, Direct3DCreate9ExMakesAnExFactory) {
    const u32 factory = create_ex_factory();
    ASSERT_NE(factory, 0u);
    EXPECT_EQ(query(D3D9InterfaceId::Direct3D9, factory, sdk::IID_IDirect3D9Ex_BYTES),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(kOut2).value(), factory);
    // A Direct3DCreate9 factory is not an IDirect3D9Ex.
    const u32 plain = mgr_.direct3d_create9(D3D_SDK_VERSION);
    EXPECT_EQ(query(D3D9InterfaceId::Direct3D9, plain, sdk::IID_IDirect3D9Ex_BYTES),
              E_NOINTERFACE_D3D);
    EXPECT_EQ(memory_.read_u32(kOut2).value(), 0u);
    // Its Ex slots refuse.
    EXPECT_EQ(invoke_method(kSlotGetAdapterLuid, {plain, 0, static_cast<u32>(kStruct)}),
              D3DERR_INVALIDCALL);
}

TEST_F(D3D9ExTest, Direct3DCreate9On12ExMakesAnExFactory) {
    ASSERT_TRUE(memory_.write_u32(kOut, 0xDEADBEEFu).is_ok());
    ASSERT_TRUE(memory_.write_u32(cpu_.gpr.rsp + 4, D3D_SDK_VERSION).is_ok());
    ASSERT_TRUE(memory_.write_u32(cpu_.gpr.rsp + 8, 0).is_ok());
    ASSERT_TRUE(memory_.write_u32(cpu_.gpr.rsp + 12, 0).is_ok());
    ASSERT_TRUE(memory_.write_u32(cpu_.gpr.rsp + 16, kOut).is_ok());
    export_named("Direct3DCreate9On12Ex").handler(marshaler_);
    EXPECT_EQ(static_cast<u32>(cpu_.gpr.rax), D3D_OK);
    const u32 factory = memory_.read_u32(kOut).value();
    EXPECT_EQ(query(D3D9InterfaceId::Direct3D9, factory, sdk::IID_IDirect3D9Ex_BYTES),
              D3D_OK);
}

TEST_F(D3D9ExTest, GetAdapterLuidIsTheDxgiAdapterLuid) {
    // Learn GetAdapterLUID: the LUID maps the adapter across D3D9 and DXGI.
    const u32 factory = create_ex_factory();
    EXPECT_EQ(invoke_method(kSlotGetAdapterLuid, {factory, 0, static_cast<u32>(kStruct)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(kStruct).value(),
              display_device_identity::ADAPTER_LUID_LOW);
    EXPECT_EQ(memory_.read_u32(kStruct + 4).value(),
              display_device_identity::ADAPTER_LUID_HIGH);
    EXPECT_EQ(invoke_method(kSlotGetAdapterLuid, {factory, 1, static_cast<u32>(kStruct)}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke_method(kSlotGetAdapterLuid, {factory, 0, 0}), D3DERR_INVALIDCALL);
}

TEST_F(D3D9ExTest, ExModeEnumerationMatchesThePlainListAndChecksSizes) {
    const u32 factory = create_ex_factory();
    // D3DDISPLAYMODEFILTER {Size = 12, Format, ScanLineOrdering}.
    const std::array<u32, 3> filter{sdk::D3DDISPLAYMODEFILTER_SIZE_X86, 22,
                                    sdk::D3DSCANLINEORDERING_PROGRESSIVE};
    ASSERT_TRUE(memory_.write_bytes(kStruct, reinterpret_cast<const Byte*>(filter.data()),
                                    sizeof(filter)).is_ok());
    const u32 plain_count = invoke_method(kSlotGetAdapterModeCount, {factory, 0, 22});
    ASSERT_GT(plain_count, 0u);
    EXPECT_EQ(invoke_method(kSlotModeCountEx, {factory, 0, static_cast<u32>(kStruct)}),
              plain_count);
    // Every Vitreo mode is progressive; an interlaced filter selects none.
    ASSERT_TRUE(memory_.write_u32(kStruct + 8, sdk::D3DSCANLINEORDERING_INTERLACED).is_ok());
    EXPECT_EQ(invoke_method(kSlotModeCountEx, {factory, 0, static_cast<u32>(kStruct)}), 0u);
    ASSERT_TRUE(memory_.write_u32(kStruct + 8, sdk::D3DSCANLINEORDERING_UNKNOWN).is_ok());
    EXPECT_EQ(invoke_method(kSlotModeCountEx, {factory, 0, static_cast<u32>(kStruct)}),
              plain_count);

    EXPECT_EQ(invoke_method(kSlotEnumAdapterModes,
                            {factory, 0, 22, 0, static_cast<u32>(MODE_ADDR)}),
              D3D_OK);
    ASSERT_TRUE(memory_.write_u32(kModeEx, sdk::D3DDISPLAYMODEEX_SIZE_X86).is_ok());
    EXPECT_EQ(invoke_method(kSlotEnumModesEx, {factory, 0, static_cast<u32>(kStruct), 0,
                                               static_cast<u32>(kModeEx)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(kModeEx + 4).value(), memory_.read_u32(MODE_ADDR).value());
    EXPECT_EQ(memory_.read_u32(kModeEx + 8).value(), memory_.read_u32(MODE_ADDR + 4).value());
    EXPECT_EQ(memory_.read_u32(kModeEx + 16).value(), 22u);
    EXPECT_EQ(memory_.read_u32(kModeEx + 20).value(), sdk::D3DSCANLINEORDERING_PROGRESSIVE);
    // Past the list, and a mode structure without its Size.
    EXPECT_EQ(invoke_method(kSlotEnumModesEx, {factory, 0, static_cast<u32>(kStruct),
                                               plain_count, static_cast<u32>(kModeEx)}),
              D3DERR_INVALIDCALL);
    ASSERT_TRUE(memory_.write_u32(kModeEx, 0).is_ok());
    EXPECT_EQ(invoke_method(kSlotEnumModesEx, {factory, 0, static_cast<u32>(kStruct), 0,
                                               static_cast<u32>(kModeEx)}),
              D3DERR_INVALIDCALL);
}

TEST_F(D3D9ExTest, AdapterDisplayModeExReportsAnUnrotatedDesktop) {
    const u32 factory = create_ex_factory();
    ASSERT_TRUE(memory_.write_u32(kModeEx, sdk::D3DDISPLAYMODEEX_SIZE_X86).is_ok());
    ASSERT_TRUE(memory_.write_u32(kOut, 0x55).is_ok());
    EXPECT_EQ(invoke_method(kSlotDisplayModeEx, {factory, 0, static_cast<u32>(kModeEx),
                                                 static_cast<u32>(kOut)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(kModeEx + 4).value(), 1920u);
    EXPECT_EQ(memory_.read_u32(kModeEx + 8).value(), 1080u);
    EXPECT_EQ(memory_.read_u32(kOut).value(), sdk::D3DDISPLAYROTATION_IDENTITY);
    // Learn: pMode "Can be set to NULL"; pRotation may be NULL.
    EXPECT_EQ(invoke_method(kSlotDisplayModeEx, {factory, 0, 0, static_cast<u32>(kOut)}),
              D3D_OK);
    EXPECT_EQ(invoke_method(kSlotDisplayModeEx, {factory, 0, static_cast<u32>(kModeEx), 0}),
              D3D_OK);
    EXPECT_EQ(invoke_method(kSlotDisplayModeEx, {factory, 1, static_cast<u32>(kModeEx), 0}),
              D3DERR_INVALIDCALL);
}

// =============================================================================
// CreateDeviceEx
// =============================================================================

TEST_F(D3D9ExTest, CreateDeviceExMakesAnExDeviceAndSwapChain) {
    const u32 device = ex_device();
    ASSERT_NE(device, 0u);
    EXPECT_EQ(query(D3D9InterfaceId::Device, device, sdk::IID_IDirect3DDevice9Ex_BYTES),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(kOut2).value(), device);
    const u32 chain = implicit_chain(device);
    EXPECT_EQ(query(D3D9InterfaceId::SwapChain, chain, sdk::IID_IDirect3DSwapChain9Ex_BYTES),
              D3D_OK);
    // A plain device has neither.
    const auto [plain_factory, plain_device] = create_device();
    EXPECT_EQ(query(D3D9InterfaceId::Device, plain_device,
                    sdk::IID_IDirect3DDevice9Ex_BYTES),
              E_NOINTERFACE_D3D);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevGetLatency,
                     {plain_device, static_cast<u32>(kOut)}),
              D3DERR_INVALIDCALL);
}

TEST_F(D3D9ExTest, CreateDeviceOnAnExFactoryIsAnExDevice) {
    const u32 factory = create_ex_factory();
    write_pp(1, 1);
    ASSERT_EQ(invoke_method(kSlotCreateDevice,
                            {factory, 0, 1, TEST_HWND,
                             D3DCREATE_HARDWARE_VERTEXPROCESSING,
                             static_cast<u32>(PRESENT_ADDR),
                             static_cast<u32>(DEVICE_OUT_ADDR)}),
              D3D_OK);
    const u32 device = memory_.read_u32(DEVICE_OUT_ADDR).value();
    EXPECT_EQ(query(D3D9InterfaceId::Device, device, sdk::IID_IDirect3DDevice9Ex_BYTES),
              D3D_OK);
}

TEST_F(D3D9ExTest, CreateDeviceExPresentParameterRules) {
    const u32 factory = create_ex_factory();
    // d3d9.h D3DPRESENT_BACK_BUFFERS_MAX_EX = 30.
    write_pp(1, 30);
    EXPECT_EQ(create_device_ex(factory), D3D_OK);
    write_pp(1, 31);
    EXPECT_EQ(create_device_ex(factory), D3DERR_INVALIDCALL);
    // Learn D3DSWAPEFFECT: COPY only with a single back buffer.
    write_pp(sdk::D3DSWAPEFFECT_COPY, 2);
    EXPECT_EQ(create_device_ex(factory), D3DERR_INVALIDCALL);
    // Learn "Direct3D 9Ex improvements": LOCKABLE_BACKBUFFER cannot be set
    // with FLIPEX; D3DPRESENTFLAG: DEVICECLIP is not valid with FLIPEX.
    write_pp(sdk::D3DSWAPEFFECT_FLIPEX, 2, sdk::D3DPRESENTFLAG_LOCKABLE_BACKBUFFER);
    EXPECT_EQ(create_device_ex(factory), D3DERR_INVALIDCALL);
    write_pp(sdk::D3DSWAPEFFECT_FLIPEX, 2, sdk::D3DPRESENTFLAG_DEVICECLIP);
    EXPECT_EQ(create_device_ex(factory), D3DERR_INVALIDCALL);
    write_pp(sdk::D3DSWAPEFFECT_FLIPEX, 2);
    EXPECT_EQ(create_device_ex(factory), D3D_OK);
    // No hardware overlay plane.
    write_pp(sdk::D3DSWAPEFFECT_OVERLAY, 1);
    EXPECT_EQ(create_device_ex(factory), sdk::D3DERR_UNSUPPORTEDOVERLAY);
    write_pp(6, 1);
    EXPECT_EQ(create_device_ex(factory), D3DERR_INVALIDCALL);
    // Learn CreateDeviceEx: pFullscreenDisplayMode "must be NULL for
    // windowed mode".
    write_pp(1, 1);
    const std::array<u32, 6> mode{sdk::D3DDISPLAYMODEEX_SIZE_X86, 640, 480, 60, 22,
                                  sdk::D3DSCANLINEORDERING_PROGRESSIVE};
    ASSERT_TRUE(memory_.write_bytes(kModeEx, reinterpret_cast<const Byte*>(mode.data()),
                                    sizeof(mode)).is_ok());
    EXPECT_EQ(create_device_ex(factory, 0, kModeEx), D3DERR_INVALIDCALL);
    // ... and must be provided for a full-screen one.
    write_pp(1, 1, 0, 0);
    EXPECT_EQ(create_device_ex(factory, 0, 0), D3DERR_INVALIDCALL);
}

// =============================================================================
// The Ex device model
// =============================================================================

TEST_F(D3D9ExTest, ManagedPoolIsRefusedOnAnExDevice) {
    // Learn D3DPOOL: "D3DPOOL_MANAGED is valid with IDirect3DDevice9;
    // however, it is not valid with IDirect3DDevice9Ex."
    const u32 device = ex_device();
    const u32 out = static_cast<u32>(kOut);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {device, 16, 16, 1, 0, D3DFMT_A8R8G8B8_, D3DPOOL_MANAGED, out, 0}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateCubeTexture,
                     {device, 16, 1, 0, D3DFMT_A8R8G8B8_, D3DPOOL_MANAGED, out, 0}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateVolumeTexture,
                     {device, 8, 8, 8, 1, 0, D3DFMT_A8R8G8B8_, D3DPOOL_MANAGED, out, 0}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateVertexBuffer,
                     {device, 256, 0, 0, D3DPOOL_MANAGED, out, 0}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateIndexBuffer,
                     {device, 256, 0, D3DFMT_INDEX16, D3DPOOL_MANAGED, out, 0}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(memory_.read_u32(kOut).value(), 0u);
    // DEFAULT still works, and MANAGED on a plain device does too.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {device, 16, 16, 1, 0, D3DFMT_A8R8G8B8_, D3DPOOL_DEFAULT, out, 0}),
              D3D_OK);
    const auto [factory, plain] = create_device();
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {plain, 16, 16, 1, 0, D3DFMT_A8R8G8B8_, D3DPOOL_MANAGED, out, 0}),
              D3D_OK);
}

TEST_F(D3D9ExTest, NoDeviceLostModelAndOcclusionIsReported) {
    using State = D3D9Manager::WindowPresentState;
    State window = State::Visible;
    mgr_.set_window_present_state_resolver([&](u32) { return window; });
    const u32 device = ex_device();
    // Learn CheckDeviceState: TestCooperativeLevel "always returns S_OK in
    // Direct3D 9Ex applications".
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevTestCooperativeLevel, {device}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCheckDeviceState, {device, TEST_HWND}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCheckDeviceState, {device, 0}), D3D_OK);
    const u32 presents = backend_.record.presents;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx, {device, 0, 0, 0, 0, 0}),
              D3D_OK);
    EXPECT_EQ(backend_.record.presents, presents + 1);
    // Learn "Feature Summary (Direct3D 9 for Windows Vista)": an obscured
    // or minimized presentation area returns S_PRESENT_OCCLUDED.
    window = State::Occluded;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCheckDeviceState, {device, TEST_HWND}),
              sdk::S_PRESENT_OCCLUDED);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx, {device, 0, 0, 0, 0, 0}),
              sdk::S_PRESENT_OCCLUDED);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent, {device, 0, 0, 0, 0}),
              sdk::S_PRESENT_OCCLUDED);
    EXPECT_EQ(backend_.record.presents, presents + 1);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevTestCooperativeLevel, {device}), D3D_OK);
}

TEST_F(D3D9ExTest, GpuThreadPriorityAndFrameLatencyRanges) {
    const u32 device = ex_device();
    const u32 out = static_cast<u32>(kOut);
    // Learn: priority -7..7; latency "typically 3, but can range from 1 to
    // 20. A value of 0 will reset latency to the default."
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevGetGpuPriority, {device, out}), D3D_OK);
    EXPECT_EQ(memory_.read_u32(kOut).value(), 0u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevSetGpuPriority, {device, static_cast<u32>(-7)}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevGetGpuPriority, {device, out}), D3D_OK);
    EXPECT_EQ(static_cast<i32>(memory_.read_u32(kOut).value()), -7);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevSetGpuPriority, {device, 8}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevSetGpuPriority, {device, static_cast<u32>(-8)}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevGetLatency, {device, out}), D3D_OK);
    EXPECT_EQ(memory_.read_u32(kOut).value(), 3u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevSetLatency, {device, 20}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevGetLatency, {device, out}), D3D_OK);
    EXPECT_EQ(memory_.read_u32(kOut).value(), 20u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevSetLatency, {device, 0}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevGetLatency, {device, out}), D3D_OK);
    EXPECT_EQ(memory_.read_u32(kOut).value(), 3u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevGetLatency, {device, 0}),
              D3DERR_INVALIDCALL);
    // Learn WaitForVBlank: "This method will always return D3D_OK."
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevWaitForVBlank, {device, 0}), D3D_OK);
}

TEST_F(D3D9ExTest, ResidencyConvolutionAndComposeRectsArguments) {
    const u32 device = ex_device();
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {device, 16, 16, 1, 0, D3DFMT_A8R8G8B8_, D3DPOOL_DEFAULT,
                      static_cast<u32>(kOut), 0}),
              D3D_OK);
    const u32 texture = memory_.read_u32(kOut).value();
    ASSERT_TRUE(memory_.write_u32(kStruct, texture).is_ok());
    ASSERT_TRUE(memory_.write_u32(kStruct + 4, device).is_ok());  // not a resource
    // Learn: S_OK when every resource is in GPU-accessible memory.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevResidency,
                     {device, static_cast<u32>(kStruct), 1}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevResidency,
                     {device, static_cast<u32>(kStruct), 2}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevResidency, {device, 0, 1}),
              D3DERR_INVALIDCALL);
    // Learn: "up to a maximum of 65535".
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevResidency,
                     {device, static_cast<u32>(kStruct), 65536}),
              D3DERR_INVALIDCALL);
    // Learn SetConvolutionMonoKernel: 1..D3DCONVOLUTIONMONO_MAXWIDTH (7).
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevConvolution, {device, 7, 7, 0, 0}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevConvolution, {device, 1, 1, 0, 0}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevConvolution, {device, 0, 1, 0, 0}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevConvolution, {device, 1, 8, 0, 0}),
              D3DERR_INVALIDCALL);
    // ComposeRects needs D3DFMT_A1 surfaces, which no call can make.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevComposeRects,
                     {device, 0, 0, 0, 0, 0, 1, 0, 0}),
              D3DERR_INVALIDCALL);
}

TEST_F(D3D9ExTest, ExSurfaceCreationTakesTheUsageArgument) {
    const u32 device = ex_device();
    const u32 out = static_cast<u32>(kOut);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateRenderTargetEx,
                     {device, 32, 32, D3DFMT_A8R8G8B8_, 0, 0, 1, out, 0, 0}),
              D3D_OK);
    const u32 rt = memory_.read_u32(kOut).value();
    ASSERT_NE(rt, 0u);
    // GetDesc: Usage is D3DUSAGE_RENDERTARGET.
    ASSERT_EQ(invoke(D3D9InterfaceId::Surface, 12, {rt, static_cast<u32>(kStruct)}), D3D_OK);
    EXPECT_EQ(memory_.read_u32(kStruct + 8).value(), D3DUSAGE_RENDERTARGET_);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateRenderTargetEx,
                     {device, 32, 32, D3DFMT_A8R8G8B8_, 0, 0, 0, out, 0, D3DUSAGE_DYNAMIC_}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateOffscreenEx,
                     {device, 32, 32, D3DFMT_A8R8G8B8_, D3DPOOL_SYSTEMMEM, out, 0, 0}),
              D3D_OK);
    // Learn: "D3DPOOL_MANAGED is not allowed when creating an offscreen
    // plain surface."
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateOffscreenEx,
                     {device, 32, 32, D3DFMT_A8R8G8B8_, D3DPOOL_MANAGED, out, 0, 0}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateDepthStencilEx,
                     {device, 32, 32, 75 /* D24S8 */, 0, 0, 0, out, 0, 0}),
              D3D_OK);
}

TEST_F(D3D9ExTest, ResetExKeepsDeviceStateWhileResetOnAPlainDeviceClearsIt) {
    // Learn ResetEx: it "does not cause surfaces, textures or state
    // information to be lost".
    const u32 device = ex_device();
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevSetRenderState,
                     {device, D3DRS_FOGCOLOR, 0x123456}),
              D3D_OK);
    write_pp(1, 1);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevResetEx,
                     {device, static_cast<u32>(PRESENT_ADDR), 0}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevGetRenderState,
                     {device, D3DRS_FOGCOLOR, static_cast<u32>(kOut)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(kOut).value(), 0x123456u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevResetEx, {device, 0, 0}),
              D3DERR_INVALIDCALL);

    const auto [factory, plain] = create_device();
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevSetRenderState,
                     {plain, D3DRS_FOGCOLOR, 0x123456}),
              D3D_OK);
    write_present_parameters(640, 480);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevReset,
                     {plain, static_cast<u32>(PRESENT_ADDR)}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevGetRenderState,
                     {plain, D3DRS_FOGCOLOR, static_cast<u32>(kOut)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(kOut).value(), 0u);
}

TEST_F(D3D9ExTest, DisplayModeExOnDeviceAndSwapChain) {
    const u32 device = ex_device();
    ASSERT_TRUE(memory_.write_u32(kModeEx, sdk::D3DDISPLAYMODEEX_SIZE_X86).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevDisplayModeEx,
                     {device, 0, static_cast<u32>(kModeEx), static_cast<u32>(kOut)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(kModeEx + 4).value(), 1920u);
    EXPECT_EQ(memory_.read_u32(kOut).value(), sdk::D3DDISPLAYROTATION_IDENTITY);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevDisplayModeEx,
                     {device, 1, static_cast<u32>(kModeEx), 0}),
              D3DERR_INVALIDCALL);
    const u32 chain = implicit_chain(device);
    EXPECT_EQ(invoke(D3D9InterfaceId::SwapChain, kChainDisplayModeEx,
                     {chain, static_cast<u32>(kModeEx), 0}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(kModeEx + 8).value(), 1080u);
}

// =============================================================================
// PresentEx and present statistics
// =============================================================================

TEST_F(D3D9ExTest, PresentExFlagRulesAndPresentCount) {
    const u32 device = ex_device();
    const u32 chain = implicit_chain(device);
    EXPECT_EQ(last_present_count(chain), 0u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx, {device, 0, 0, 0, 0, 0}),
              D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresent, {device, 0, 0, 0, 0}), D3D_OK);
    EXPECT_EQ(last_present_count(chain), 2u);
    // Learn D3DPRESENT_FORCEIMMEDIATE: FLIPEX only, else an invalid
    // parameter error; PresentEx: DONOTFLIP windowed needs FLIPEX.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx,
                     {device, 0, 0, 0, 0, sdk::D3DPRESENT_FORCEIMMEDIATE}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx,
                     {device, 0, 0, 0, 0, sdk::D3DPRESENT_DONOTFLIP}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx, {device, 0, 0, 0, 0, 0x200}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx,
                     {device, 0, 0, 0, 0, sdk::D3DPRESENT_LINEAR_CONTENT}),
              D3D_OK);
    EXPECT_EQ(last_present_count(chain), 3u);
}

TEST_F(D3D9ExTest, FlipExPresentRules) {
    const u32 device = ex_device(0, sdk::D3DSWAPEFFECT_FLIPEX, 2);
    const u32 chain = implicit_chain(device);
    const u32 presents = backend_.record.presents;
    // Learn D3DPRESENT_DONOTFLIP: no flip, but the call counts.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx,
                     {device, 0, 0, 0, 0, sdk::D3DPRESENT_DONOTFLIP}),
              D3D_OK);
    EXPECT_EQ(backend_.record.presents, presents);
    EXPECT_EQ(last_present_count(chain), 1u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx,
                     {device, 0, 0, 0, 0, sdk::D3DPRESENT_FORCEIMMEDIATE}),
              D3D_OK);
    EXPECT_EQ(backend_.record.presents, presents + 1);
    // Learn: with FLIPEX the rectangles, the override window and the dirty
    // region must be NULL.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx,
                     {device, static_cast<u32>(kStruct), 0, 0, 0, 0}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx, {device, 0, 0, TEST_HWND, 0, 0}),
              D3DERR_INVALIDCALL);
}

TEST_F(D3D9ExTest, PresentStatsFollowTheFlipModelRules) {
    // Learn GetPresentStatistics: needs D3DCREATE_ENABLE_PRESENTSTATS; a
    // windowed Blt-model chain reports zeros; a FLIPEX sequence starts with
    // D3DERR_PRESENT_STATISTICS_DISJOINT.
    const u32 blt = ex_device(sdk::D3DCREATE_ENABLE_PRESENTSTATS);
    const u32 blt_chain = implicit_chain(blt);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx, {blt, 0, 0, 0, 0, 0}), D3D_OK);
    std::array<u8, 28> fill{};
    fill.fill(0xCD);
    ASSERT_TRUE(memory_.write_bytes(kStruct, fill.data(), fill.size()).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::SwapChain, kChainGetPresentStats,
                     {blt_chain, static_cast<u32>(kStruct)}),
              D3D_OK);
    for (usize offset = 0; offset < sdk::D3DPRESENTSTATS_SIZE_X86; offset += 4) {
        EXPECT_EQ(memory_.read_u32(kStruct + offset).value(), 0u) << offset;
    }
    const u32 flip = ex_device(sdk::D3DCREATE_ENABLE_PRESENTSTATS,
                               sdk::D3DSWAPEFFECT_FLIPEX, 2);
    const u32 flip_chain = implicit_chain(flip);
    EXPECT_EQ(invoke(D3D9InterfaceId::SwapChain, kChainGetPresentStats,
                     {flip_chain, static_cast<u32>(kStruct)}),
              sdk::D3DERR_PRESENT_STATISTICS_DISJOINT);
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx, {flip, 0, 0, 0, 0, 0}),
                  D3D_OK);
    }
    EXPECT_EQ(invoke(D3D9InterfaceId::SwapChain, kChainGetPresentStats,
                     {flip_chain, static_cast<u32>(kStruct)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(kStruct + sdk::D3DPRESENTSTATS_PresentCount_X86).value(), 3u);
    const u32 present_refresh =
        memory_.read_u32(kStruct + sdk::D3DPRESENTSTATS_PresentRefreshCount_X86).value();
    const u32 sync_refresh =
        memory_.read_u32(kStruct + sdk::D3DPRESENTSTATS_SyncRefreshCount_X86).value();
    EXPECT_NE(sync_refresh, 0u);
    EXPECT_LE(present_refresh, sync_refresh);
    EXPECT_NE(memory_.read_u32(kStruct + sdk::D3DPRESENTSTATS_SyncQPCTime_X86).value() |
                  memory_.read_u32(kStruct + sdk::D3DPRESENTSTATS_SyncQPCTime_X86 + 4).value(),
              0u);
    EXPECT_EQ(invoke(D3D9InterfaceId::SwapChain, kChainGetPresentStats, {flip_chain, 0}),
              D3DERR_INVALIDCALL);
}

// =============================================================================
// Shared resources
// =============================================================================

TEST_F(D3D9ExTest, SharedTextureHandleOpensAMatchingTexture) {
    const u32 device = ex_device();
    const u32 other = ex_device();
    const u32 out = static_cast<u32>(kOut);
    const GuestAddr handle_address = kStruct;
    ASSERT_TRUE(memory_.write_u32(handle_address, 0).is_ok());
    // Learn: pSharedHandle pointing at NULL creates a shared resource and
    // returns its handle.
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {device, 32, 32, 1, D3DUSAGE_RENDERTARGET_, D3DFMT_A8R8G8B8_,
                      D3DPOOL_DEFAULT, out, static_cast<u32>(handle_address)}),
              D3D_OK);
    const u32 created = memory_.read_u32(kOut).value();
    const u32 handle = memory_.read_u32(handle_address).value();
    EXPECT_NE(handle, 0u);
    EXPECT_EQ(handle & 0xC0000000u, 0x40000000u);
    EXPECT_TRUE(backend_.record.last_texture_desc.shareable);
    // Opening it on another device is another texture over the same storage.
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {other, 32, 32, 1, D3DUSAGE_RENDERTARGET_, D3DFMT_A8R8G8B8_,
                      D3DPOOL_DEFAULT, out, static_cast<u32>(handle_address)}),
              D3D_OK);
    const u32 opened = memory_.read_u32(kOut).value();
    EXPECT_NE(opened, 0u);
    EXPECT_NE(opened, created);
    EXPECT_EQ(memory_.read_u32(handle_address).value(), handle);
    // A different description, or another creation API, does not open it.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {other, 64, 32, 1, D3DUSAGE_RENDERTARGET_, D3DFMT_A8R8G8B8_,
                      D3DPOOL_DEFAULT, out, static_cast<u32>(handle_address)}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateRenderTarget,
                     {other, 32, 32, D3DFMT_A8R8G8B8_, 0, 0, 0, out,
                      static_cast<u32>(handle_address)}),
              D3DERR_INVALIDCALL);
    // Learn: shared resources live in D3DPOOL_DEFAULT.
    ASSERT_TRUE(memory_.write_u32(kStruct + 0x10, 0).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateVertexBuffer,
                     {device, 256, 0, 0, D3DPOOL_SYSTEMMEM, out,
                      static_cast<u32>(kStruct + 0x10)}),
              D3DERR_INVALIDCALL);
    // A handle that names nothing.
    ASSERT_TRUE(memory_.write_u32(handle_address, 0x40001234u).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {other, 32, 32, 1, D3DUSAGE_RENDERTARGET_, D3DFMT_A8R8G8B8_,
                      D3DPOOL_DEFAULT, out, static_cast<u32>(handle_address)}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(memory_.read_u32(kOut).value(), 0u);
}

TEST_F(D3D9ExTest, SharedRenderTargetAndUnsharedKinds) {
    const u32 device = ex_device();
    const u32 out = static_cast<u32>(kOut);
    ASSERT_TRUE(memory_.write_u32(kStruct, 0).is_ok());
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateRenderTargetEx,
                     {device, 32, 32, D3DFMT_A8R8G8B8_, 0, 0, 0, out,
                      static_cast<u32>(kStruct), 0}),
              D3D_OK);
    const u32 handle = memory_.read_u32(kStruct).value();
    EXPECT_EQ(handle & 0xC0000000u, 0x40000000u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateRenderTarget,
                     {device, 32, 32, D3DFMT_A8R8G8B8_, 0, 0, 0, out,
                      static_cast<u32>(kStruct)}),
              D3D_OK);
    const u32 opened = memory_.read_u32(kOut).value();
    // Learn: only the creating process may lock; an opening is not lockable.
    EXPECT_EQ(invoke(D3D9InterfaceId::Surface, 13,
                     {opened, static_cast<u32>(kStruct + 0x20), 0, 0}),
              D3DERR_INVALIDCALL);
    // Kinds without shareable storage refuse loudly.
    ASSERT_TRUE(memory_.write_u32(kStruct, 0).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateCubeTexture,
                     {device, 16, 1, 0, D3DFMT_A8R8G8B8_, D3DPOOL_DEFAULT, out,
                      static_cast<u32>(kStruct)}),
              D3DERR_NOTAVAILABLE);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateVertexBuffer,
                     {device, 256, 0, 0, D3DPOOL_DEFAULT, out, static_cast<u32>(kStruct)}),
              D3DERR_NOTAVAILABLE);
    // A backend that cannot share the format refuses the creation.
    backend_.record.share_supported = false;
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {device, 32, 32, 1, 0, D3DFMT_A8R8G8B8_, D3DPOOL_DEFAULT, out,
                      static_cast<u32>(kStruct)}),
              D3DERR_NOTAVAILABLE);
}

TEST_F(D3D9ExTest, SystemMemoryTextureWrapsCallerMemory) {
    // Learn "Feature Summary (Direct3D 9 for Windows Vista)": a SYSTEMMEM
    // texture created with pSharedHandle pointing at caller memory wraps it;
    // pitch is width x bytes per pixel; one level only.
    const u32 device = ex_device();
    const u32 out = static_cast<u32>(kOut);
    constexpr GuestAddr kPixels = SHADER_ADDR + 0x1000;
    ASSERT_TRUE(memory_.write_u32(kStruct, static_cast<u32>(kPixels)).is_ok());
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {device, 16, 16, 1, 0, D3DFMT_A8R8G8B8_, D3DPOOL_SYSTEMMEM, out,
                      static_cast<u32>(kStruct)}),
              D3D_OK);
    const u32 texture = memory_.read_u32(kOut).value();
    // IDirect3DTexture9::LockRect(level 0, D3DLOCKED_RECT*, NULL, 0).
    ASSERT_EQ(invoke(D3D9InterfaceId::Texture, 19,
                     {texture, 0, static_cast<u32>(kStruct + 0x20), 0, 0}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(kStruct + 0x20).value(), 64u);
    EXPECT_EQ(memory_.read_u32(kStruct + 0x24).value(), static_cast<u32>(kPixels));
    EXPECT_EQ(invoke(D3D9InterfaceId::Texture, 20, {texture, 0}), D3D_OK);
    ASSERT_TRUE(memory_.write_u32(kStruct, static_cast<u32>(kPixels)).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {device, 16, 16, 2, 0, D3DFMT_A8R8G8B8_, D3DPOOL_SYSTEMMEM, out,
                      static_cast<u32>(kStruct)}),
              D3DERR_INVALIDCALL);
}

// =============================================================================
// x64 layouts
// =============================================================================

TEST_F(D3D9ExTest, X64PresentStatsAndPointerArraysUseTheX64Layout) {
    // d3d9types.h packs to 4 on x86 only: D3DPRESENTSTATS is 28 bytes with
    // SyncQPCTime at 12 on x86, 32 bytes with it at 16 on x64.
    static_assert(sdk::D3DPRESENTSTATS_SIZE_X64 == 32);
    static_assert(sdk::D3DPRESENTSTATS_SyncQPCTime_X64 == 16);
    static_assert(sdk::D3DPRESENTSTATS_SyncQPCTime_X86 == 12);
    const u32 flip = ex_device(sdk::D3DCREATE_ENABLE_PRESENTSTATS,
                               sdk::D3DSWAPEFFECT_FLIPEX, 2);
    const u32 chain = implicit_chain(flip);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevPresentEx, {flip, 0, 0, 0, 0, 0}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, kDevCreateTexture,
                     {flip, 16, 16, 1, 0, D3DFMT_A8R8G8B8_, D3DPOOL_DEFAULT,
                      static_cast<u32>(kOut), 0}),
              D3D_OK);
    const u32 texture = memory_.read_u32(kOut).value();

    constexpr GuestAddr high = 0x140000000;
    ASSERT_TRUE(memory_.map_region(high, 0x1000, MemoryProtection::ReadWrite).is_ok());
    std::array<u8, 40> fill{};
    fill.fill(0xCD);
    ASSERT_TRUE(memory_.write_bytes(high, fill.data(), fill.size()).is_ok());
    cpu_.init_long_mode();
    cpu_.gpr.rsp = STACK_BASE + 0x800;
    const auto call = [&](D3D9InterfaceId iface, usize slot, u64 a, u64 b, u64 c = 0) {
        cpu_.gpr.rcx = a;
        cpu_.gpr.rdx = b;
        cpu_.gpr.r8 = c;
        mgr_.impl_method(marshaler_, iface, slot);
        return static_cast<u32>(cpu_.gpr.rax);
    };
    EXPECT_EQ(call(D3D9InterfaceId::SwapChain, kChainGetPresentStats, chain, high),
              sdk::D3DERR_PRESENT_STATISTICS_DISJOINT);
    EXPECT_EQ(memory_.read_u32(high + 32).value(), 0xCDCDCDCDu);  // 32 bytes only
    EXPECT_EQ(call(D3D9InterfaceId::SwapChain, kChainGetPresentStats, chain, high), D3D_OK);
    EXPECT_EQ(memory_.read_u32(high).value(), 1u);  // PresentCount
    EXPECT_EQ(memory_.read_u32(high + 12).value(), 0u);  // x64 padding
    EXPECT_NE(memory_.read_u64(high + 16).value(), 0u);  // SyncQPCTime
    EXPECT_EQ(memory_.read_u64(high + 24).value(), 0u);  // SyncGPUTime unused
    // CheckResourceResidency reads an array of 8-byte pointers.
    ASSERT_TRUE(memory_.write_u64(high + 0x100, texture).is_ok());
    ASSERT_TRUE(memory_.write_u64(high + 0x108, texture).is_ok());
    EXPECT_EQ(call(D3D9InterfaceId::Device, kDevResidency, flip, high + 0x100, 2), D3D_OK);
    // GetAdapterLUID through a 64-bit pointer.
    const u32 factory = create_ex_factory_x64(high + 0x200);
    EXPECT_EQ(call(D3D9InterfaceId::Direct3D9, kSlotGetAdapterLuid, factory, 0, high + 0x300),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(high + 0x300).value(),
              display_device_identity::ADAPTER_LUID_LOW);
}
