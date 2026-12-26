// SPDX-License-Identifier: LGPL-2.1-only
//
// Gate, the guest-visible D3D11 half (plan decision 5): M4's media members
// leave what a guest sees of D3D11 as it was. A guest CreateTexture2D with
// D3D11_BIND_DECODER is refused (winoracle's adapter refuses it too:
// mf_dxgi_probe "CreateTexture2D NV12 176x144 DECODER -> 80070057"),
// CheckFormatSupport(NV12 / P010) reports the plain mask with no
// video-engine bit, and the device answers no ID3D11VideoDevice
// (mf_dxgi_probe "QI ID3D11VideoDevice -> 80004002"). Only the decoder's own
// textures, created through D3D11MediaBridge, may carry BIND_DECODER before
// M7.
#include <gtest/gtest.h>

#include "../d3d11/d3d11_test_fixture.hpp"

#include "winapi/graphics/d3d11/d3d11_format_caps.hpp"
#include "winapi/media/mfplat/mf_dxgi_guids.hpp"

#include <array>
#include <cstring>

namespace vitreo::winapi::d3d11_test {
namespace {

class MfKillSwitchM4D3D11 : public D3D11ManagerTest {};

TEST_F(MfKillSwitchM4D3D11, GuestVisibleD3D11Unchanged) {
    // D3D11CreateDevice(HARDWARE, VIDEO_SUPPORT | BGRA_SUPPORT): the probe's flags.
    prepare_create();
    set_arg(3, 0x800 | 0x20);
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    d3d11.impl_D3D11CreateDevice(marshaler);
    ASSERT_EQ(cpu.gpr.rax, d3d11::S_OK);
    const GuestAddr device = memory.read_u64(DEVICE_OUT).value();

    // QI ID3D11VideoDevice: E_NOINTERFACE, *ppv nulled.
    ASSERT_TRUE(memory.write_bytes(IID_ADDRESS, reinterpret_cast<const Byte*>(&mfdxgi::kIidID3D11VideoDevice), 16).is_ok());
    ASSERT_TRUE(memory.write_u64(INTERFACE_OUT, 0xA5A5).is_ok());
    set_arg(0, device);
    set_arg(1, IID_ADDRESS);
    set_arg(2, INTERFACE_OUT);
    d3d11.impl_DeviceMethod(marshaler, 0);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), d3d11::E_NOINTERFACE);
    EXPECT_EQ(memory.read_u64(INTERFACE_OUT).value(), 0u);

    // CheckFormatSupport (slot 29): the planar mask, no DECODER_OUTPUT /
    // VIDEO_PROCESSOR_* / VIDEO_ENCODER bit (D3D11ManagerTest.
    // CheckFormatSupportSeparatesUnsupportedFromInvalid pins the same mask).
    constexpr u32 kVideoBits = d3d11::FORMAT_SUPPORT_DECODER_OUTPUT | d3d11::FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT |
                               d3d11::FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT | d3d11::FORMAT_SUPPORT_VIDEO_ENCODER;
    for (const u32 format : {mfdxgi::kDxgiFormatNV12, mfdxgi::kDxgiFormatP010}) {
        ASSERT_TRUE(memory.write_u32(INTERFACE_OUT, 0xDEADBEEFu).is_ok());
        set_arg(0, device);
        set_arg(1, format);
        set_arg(2, INTERFACE_OUT);
        d3d11.impl_DeviceMethod(marshaler, 29);
        EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), d3d11::S_OK) << format;
        const u32 mask = memory.read_u32(INTERFACE_OUT).value();
        EXPECT_EQ(mask, 0x0282c320u) << format;
        EXPECT_EQ(mask & kVideoBits, 0u) << format;
    }

    // CreateTexture2D (slot 5) NV12 176x144: BIND_DECODER refused with no
    // object, SHADER_RESOURCE accepted (the probe's two rows).
    const auto create = [&](u32 bind) {
        const std::array<u32, 11> desc{176, 144, 1, 1, mfdxgi::kDxgiFormatNV12, 1, 0, 0, bind, 0, 0};
        EXPECT_TRUE(memory.write_bytes(TEXTURE_DESC, reinterpret_cast<const Byte*>(desc.data()), 44).is_ok());
        EXPECT_TRUE(memory.write_u64(TEXTURE_OUT, 0).is_ok());
        set_arg(0, device);
        set_arg(1, TEXTURE_DESC);
        set_arg(2, 0);
        set_arg(3, TEXTURE_OUT);
        d3d11.impl_DeviceMethod(marshaler, 5);
        return std::pair{static_cast<u32>(cpu.gpr.rax), memory.read_u64(TEXTURE_OUT).value()};
    };
    const auto [decoder_hr, decoder_tex] = create(mfdxgi::kBindDecoder);
    EXPECT_EQ(decoder_hr, d3d11::E_INVALIDARG);
    EXPECT_EQ(decoder_tex, 0u);
    const auto [srv_hr, srv_tex] = create(mfdxgi::kBindShaderResource);
    EXPECT_EQ(srv_hr, d3d11::S_OK);
    EXPECT_NE(srv_tex, 0u);
}

}  // namespace
}  // namespace vitreo::winapi::d3d11_test
