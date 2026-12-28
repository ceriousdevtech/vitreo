/// @file test_d3d9_in_chain.cpp
/// @brief The in-chain contract class of the D3D9 COM methods
///        (d3d9_in_chain.hpp) and the brief form of the state methods.
///
/// Expected classes come from the reference pages: a method that can drive a
/// window or a display mode is never in-chain, one that can destroy an object
/// (whose private data may hold the program's own interface) may run guest
/// code, everything else returns to its caller. Every test of the D3D9
/// fixture calls methods the way an in-chain crossing does (the brief form
/// first), so the brief form's results are checked there as well.

#include "d3d9_test_fixture.hpp"

#include "winapi/graphics/d3d9/d3d9_in_chain.hpp"

#include <latch>
#include <set>
#include <string_view>
#include <thread>

using namespace vitreo;
using namespace vitreo::winapi;
using vitreo::winapi::d3d9_test::D3D9ManagerTest;

namespace {

constexpr auto kDevice = D3D9InterfaceId::Device;
constexpr auto kTexture = D3D9InterfaceId::Texture;

[[nodiscard]] std::string_view method_name(D3D9InterfaceId iface, usize slot) {
    usize count = 0;
    return d3d9_interface_methods(iface, count)[slot].name;
}

}  // namespace

TEST(D3D9InChainClassTest, DeviceMethodsThatDriveAWindowStayOut) {
    const std::set<std::string_view> window{
        "Release", "SetCursorProperties", "SetCursorPosition", "ShowCursor",
        "CreateAdditionalSwapChain", "Reset", "Present", "SetDialogBoxMode"};
    const std::set<std::string_view> may_release{
        "SetRenderTarget", "SetDepthStencilSurface", "SetTexture",
        "DrawPrimitiveUP", "DrawIndexedPrimitiveUP", "SetVertexDeclaration",
        "SetFVF", "SetVertexShader", "SetStreamSource", "SetIndices",
        "SetPixelShader",
        // Without a place for the block, what was recorded is given up.
        "EndStateBlock"};
    for (usize slot = 0; slot < d3d9_interface_method_count(kDevice); ++slot) {
        const std::string_view name = method_name(kDevice, slot);
        const InChainClass expected =
            slot >= D3D9EX_DEVICE_FIRST_SLOT || window.contains(name)
                ? InChainClass::None
            : may_release.contains(name) ? InChainClass::AGuestComRef
                                         : InChainClass::A;
        EXPECT_EQ(d3d9_method_in_chain_class(kDevice, slot), expected) << name;
    }
    EXPECT_EQ(d3d9_method_in_chain_class(
                  kDevice, d3d9_interface_method_count(kDevice)),
              InChainClass::None);
}

TEST(D3D9InChainClassTest, OnlyTheGdiMethodsOfADevicesObjectsStayOut) {
    const std::set<std::string_view> may_release{
        "Release", "SetPrivateData", "GetPrivateData", "FreePrivateData",
        "Capture", "Apply"};
    for (usize index = 0; index < D3D9_INTERFACE_COUNT; ++index) {
        const auto iface = static_cast<D3D9InterfaceId>(index);
        if (iface == kDevice) continue;
        const bool outer = iface == D3D9InterfaceId::Direct3D9 ||
                           iface == D3D9InterfaceId::SwapChain;
        for (usize slot = 0; slot < d3d9_interface_method_count(iface); ++slot) {
            const std::string_view name = method_name(iface, slot);
            const InChainClass expected =
                outer || name == "GetDC" || name == "ReleaseDC"
                    ? InChainClass::None
                : may_release.contains(name) ? InChainClass::AGuestComRef
                                             : InChainClass::A;
            EXPECT_EQ(d3d9_method_in_chain_class(iface, slot), expected)
                << d3d9_interface_name(iface) << "::" << name;
        }
    }
}

TEST(D3D9InChainClassTest, ABriefMethodStoresStateOrCountsAReference) {
    for (usize index = 0; index < D3D9_INTERFACE_COUNT; ++index) {
        const auto iface = static_cast<D3D9InterfaceId>(index);
        for (usize slot = 0; slot < d3d9_interface_method_count(iface); ++slot) {
            if (!d3d9_method_is_brief(iface, slot)) continue;
            const std::string_view name = method_name(iface, slot);
            EXPECT_TRUE(in_chain_eligible(d3d9_method_in_chain_class(iface, slot)))
                << name;
            // No getter that writes guest memory, nothing that records or
            // creates.
            EXPECT_TRUE(name == "AddRef" ||
                        (name == "Release" && iface != kDevice) ||
                        (iface == kDevice &&
                         (name.starts_with("Set") || name == "LightEnable" ||
                          name == "MultiplyTransform" ||
                          name == "GetSoftwareVertexProcessing" ||
                          name == "GetNPatchMode")))
                << d3d9_interface_name(iface) << "::" << name;
        }
    }
}

TEST(D3D9InChainClassTest, ALeafMethodComputesWithNoFloat) {
    const std::set<std::string_view> floats = {
        "SetTransform", "MultiplyTransform", "SetViewport", "SetMaterial",
        "SetLight", "LightEnable", "SetClipPlane", "SetClipStatus",
        "SetNPatchMode", "GetNPatchMode"};
    for (usize index = 0; index < D3D9_INTERFACE_COUNT; ++index) {
        const auto iface = static_cast<D3D9InterfaceId>(index);
        for (usize slot = 0; slot < d3d9_interface_method_count(iface); ++slot) {
            const std::string_view name = method_name(iface, slot);
            EXPECT_EQ(d3d9_method_is_leaf(iface, slot),
                      d3d9_method_is_brief(iface, slot) && !floats.contains(name))
                << d3d9_interface_name(iface) << "::" << name;
        }
    }
}

TEST_F(D3D9ManagerTest, OnlyAnEligibleMethodHasADirectEntry) {
    for (usize index = 0; index < D3D9_INTERFACE_COUNT; ++index) {
        const auto iface = static_cast<D3D9InterfaceId>(index);
        for (usize slot = 0; slot < d3d9_interface_method_count(iface); ++slot) {
            const ExportEntry& entry =
                export_named(d3d9_method_export_name(iface, slot));
            const InChainClass expected = d3d9_method_in_chain_class(iface, slot);
            EXPECT_EQ(entry.in_chain, expected) << entry.name;
            EXPECT_EQ(entry.direct.fn != nullptr, in_chain_eligible(expected))
                << entry.name;
            EXPECT_EQ(entry.direct.brief != nullptr,
                      d3d9_method_is_brief(iface, slot))
                << entry.name;
        }
    }
}

TEST_F(D3D9ManagerTest, ABriefCallNeverDestroysAnObject) {
    const auto [factory, device] = create_device();
    const auto texture = [&] {
        EXPECT_EQ(invoke(kDevice, 23,
                         {device, 4, 4, 1, 0, 21, 1,
                          static_cast<u32>(SCRATCH_ADDR), 0}),
                  D3D_OK);
        return memory_.read_u32(SCRATCH_ADDR).value();
    };
    const u32 first = texture();
    const u32 second = texture();
    EXPECT_TRUE(invoke_brief(kDevice, 65, {device, 0, first}));
    EXPECT_EQ(static_cast<u32>(cpu_.gpr.rax), D3D_OK);

    // The binding now holds the last reference: neither replacing it nor
    // releasing it is brief, and the refusal leaves everything as it was.
    EXPECT_TRUE(invoke_brief(kTexture, 2, {first}));
    EXPECT_EQ(static_cast<u32>(cpu_.gpr.rax), 1u);
    EXPECT_FALSE(invoke_brief(kTexture, 2, {first}));
    EXPECT_FALSE(invoke_brief(kDevice, 65, {device, 0, second}));
    EXPECT_FALSE(invoke_brief(kDevice, 65, {device, 0, 0}));
    ASSERT_EQ(invoke(kDevice, 64,
                     {device, 0, static_cast<u32>(SCRATCH_ADDR + 0x100)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x100).value(), first);
    EXPECT_EQ(invoke(kTexture, 2, {first}), 1u);

    // Another stage's binding is not in the way.
    EXPECT_TRUE(invoke_brief(kDevice, 65, {device, 1, second}));
    // The full entry makes the call the brief form declined.
    EXPECT_EQ(invoke(kDevice, 65, {device, 0, second}), D3D_OK);
    EXPECT_EQ(invoke(kTexture, 1, {first}), 0u) << "the texture is gone";
}

TEST_F(D3D9ManagerTest, ABriefCallDeclinesWhatHasAnErrorToReport) {
    const auto [factory, device] = create_device();
    EXPECT_FALSE(invoke_brief(kDevice, 57, {0x1234u, 7, 0}));
    EXPECT_FALSE(invoke_brief(kTexture, 1, {device}));
    // The method's own argument check answers as ever.
    EXPECT_TRUE(invoke_brief(kDevice, 65, {device, 16u, 0}));
    EXPECT_EQ(static_cast<u32>(cpu_.gpr.rax), D3DERR_INVALIDCALL);
}

TEST_F(D3D9ManagerTest, ABriefCallDeclinesWhileAnotherThreadIsInsideD3D9) {
    const auto [factory, device] = create_device();
    ASSERT_EQ(invoke(kDevice, 23,
                     {device, 4, 4, 1, 0, 21, 1,
                      static_cast<u32>(SCRATCH_ADDR), 0}),
              D3D_OK);
    const u32 texture = memory_.read_u32(SCRATCH_ADDR).value();

    std::latch inside{1};
    std::latch leave{1};
    mgr_.set_object_destroyed_callback([&](u32 object) {
        if (object != texture) return;
        inside.count_down();
        leave.wait();
    });
    std::thread other([&] {
        cpu::CpuState cpu;
        cpu.init_protected_mode();
        cpu.gpr.rsp = STACK_BASE + 0x400;
        Marshaler marshaler{memory_};
        marshaler.attach_cpu(cpu);
        EXPECT_TRUE(memory_.write_u32(cpu.gpr.rsp + 4, texture).is_ok());
        mgr_.impl_method(marshaler, kTexture, 2);
    });
    inside.wait();
    EXPECT_FALSE(invoke_brief(kDevice, 57, {device, 7, 0}));
    leave.count_down();
    other.join();
    mgr_.set_object_destroyed_callback({});
    EXPECT_TRUE(invoke_brief(kDevice, 57, {device, 7, 0}));
}

TEST_F(D3D9ManagerTest, RebindingADeclarationOnlyTheDeviceHoldsKeepsIt) {
    const auto [factory, device] = create_device();
    // { stream 0, offset 0, FLOAT3, POSITION }, D3DDECL_END.
    const std::array<u32, 4> elements{0x00000000u, 0x00000002u, 0x000000FFu,
                                      0x00000011u};
    ASSERT_TRUE(memory_.write_bytes(
        SCRATCH_ADDR, reinterpret_cast<const Byte*>(elements.data()),
        sizeof(elements)).is_ok());
    ASSERT_EQ(invoke(kDevice, 86,
                     {device, static_cast<u32>(SCRATCH_ADDR),
                      static_cast<u32>(SCRATCH_ADDR + 0x40)}),
              D3D_OK);
    const u32 declaration = memory_.read_u32(SCRATCH_ADDR + 0x40).value();
    ASSERT_EQ(invoke(kDevice, 87, {device, declaration}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::VertexDeclaration, 2, {declaration}), 1u);
    EXPECT_EQ(invoke(kDevice, 87, {device, declaration}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::VertexDeclaration, 1, {declaration}), 2u);
}
