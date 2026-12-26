// SPDX-License-Identifier: LGPL-2.1-only
//
// D3D11 command lists whose draws a deferred context translates when it
// records them, on the real Metal backend, driven through the guest entry
// points of both bitnesses (x64: RCX/RDX/R8/R9 + stack, 8-byte pointers; x86:
// stdcall stack slots, 4-byte pointers and pointer-sized struct members).
//
// The contract (Learn, ID3D11DeviceContext::ExecuteCommandList /
// FinishCommandList, "Immediate and Deferred Rendering"): nothing a list
// records takes effect before ExecuteCommandList, and the list then sees
// every resource as it is at that moment -- a Map(WRITE_DISCARD) or an
// UpdateSubresource on the immediate context between FinishCommandList and
// ExecuteCommandList, and an upload earlier in the list itself, are what
// the list's draws read. A list may be executed more than once. Queries
// begun on the executing context count the list's draws (Learn,
// ID3D11DeviceContext::Begin: an occlusion query counts "the samples that
// pass the depth and stencil tests" between Begin and End).
//
// Expected pixels come from the draws themselves: a full-target triangle
// shading one constant colour (from a constant buffer, or a vertex buffer's
// COLOR) into a 4x4 R8G8B8A8_UNORM target, so every texel is that colour.

#include <gtest/gtest.h>

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"
#include "winapi/graphics/dxgi/dxgi.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/object/shared_resource_handle.hpp"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-const-variable"
#pragma clang diagnostic ignored "-Wunused-variable"
#include "vt_feedback_shaders.h"
#include "../../oracle_data/d3d11_array_window_shaders.h"
#include "../../oracle_data/d3d11_a07_shaders.h"
#include "../../graphics/pixel_uav_shaders.h"
#include "../../graphics/uav_counter_shaders.h"
#pragma clang diagnostic pop
#include "graphics/shaders/dxbc_parser.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <thread>
#include <atomic>
#include <string_view>
#include <cstring>
#include <algorithm>
#include <initializer_list>
#include <vector>

namespace vitreo::winapi::d3d11_test {
namespace {

constexpr u32 kSide = 4;
constexpr u32 kRgba8Unorm = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
constexpr u32 kR16Uint = 57;     // DXGI_FORMAT_R16_UINT
constexpr u32 kRgba32Float = 2;  // DXGI_FORMAT_R32G32B32A32_FLOAT
constexpr u32 kR32Uint = 42;     // DXGI_FORMAT_R32_UINT
constexpr u32 kBindShaderResource = 0x8, kBindUnorderedAccess = 0x80;
constexpr u32 kMiscBufferStructured = 0x40;
constexpr u32 kUavDimensionBuffer = 1, kUavDimensionTexture2D = 4;
constexpr u32 kSrvDimensionBuffer = 1;
constexpr u32 kUavFlagCounter = 0x2;
constexpr u32 kBindVertex = 0x1, kBindIndex = 0x2, kBindConstant = 0x4,
              kBindRenderTarget = 0x20;
constexpr u32 kCpuWrite = 0x10000, kCpuRead = 0x20000;
constexpr u32 kMiscDrawIndirectArgs = 0x10;
constexpr u32 kMapRead = 1, kMapWriteDiscard = 4;

struct Colour {
    float r, g, b;
};
constexpr Colour kRed{1, 0, 0};
constexpr Colour kGreen{0, 1, 0};
constexpr Colour kBlue{0, 0, 1};
constexpr Colour kYellow{1, 1, 0};
constexpr Colour kMagenta{1, 0, 1};
constexpr Colour kCyan{0, 1, 1};

/// R8G8B8A8_UNORM of (r, g, b, 1) as a little-endian word.
u32 rgba8(const Colour& c) {
    const auto unorm = [](float v) { return static_cast<u32>(v * 255.0f + 0.5f); };
    return unorm(c.r) | (unorm(c.g) << 8) | (unorm(c.b) << 16) | (0xFFu << 24);
}

/// g_ps_cbcol's b0: c0 = (r, g, b, 1), the rest of the 64 bytes zero.
std::array<u32, 16> cb_words(const Colour& c) {
    std::array<u32, 16> words{};
    words[0] = std::bit_cast<u32>(c.r);
    words[1] = std::bit_cast<u32>(c.g);
    words[2] = std::bit_cast<u32>(c.b);
    words[3] = std::bit_cast<u32>(1.0f);
    return words;
}

void push_u32(std::vector<u8>& out, u32 word) {
    for (unsigned byte = 0; byte < 4; ++byte) {
        out.push_back(static_cast<u8>((word >> (byte * 8)) & 0xFFu));
    }
}

/// A DXBC container of an ISGN with no elements, an OSGN of SV_Target0
/// (float4) and the SHEX @p tokens, with its checksum: the shaders below
/// declare registers past the flat windows (b4+, t8+), so the D3D11
/// frontend binds them through descriptor tables
/// (shader_binding_layout: past_flat_capacity).
std::vector<u8> pixel_shader_blob(const std::vector<u32>& tokens) {
    std::vector<u8> isgn;
    push_u32(isgn, 0u);
    push_u32(isgn, 8u);
    std::vector<u8> osgn;
    push_u32(osgn, 1u);
    push_u32(osgn, 8u);
    push_u32(osgn, 8u + 24u);  // name offset
    push_u32(osgn, 0u);        // SemanticIndex
    push_u32(osgn, 0u);        // SystemValue (SV_Target: none)
    push_u32(osgn, 3u);        // float
    push_u32(osgn, 0u);        // o0
    push_u32(osgn, 0x0Fu);     // xyzw, all written
    for (const char c : std::string_view("SV_Target")) {
        osgn.push_back(static_cast<u8>(c));
    }
    osgn.push_back(0);
    while (osgn.size() % 4 != 0) osgn.push_back(0);
    std::vector<u8> code;
    for (const u32 token : tokens) push_u32(code, token);
    const std::array<std::pair<u32, const std::vector<u8>*>, 3> chunks{{
        {0x4E475349u, &isgn},  // ISGN
        {0x4E47534Fu, &osgn},  // OSGN
        {0x58454853u, &code},  // SHEX
    }};
    u32 at = 32u + 4u * static_cast<u32>(chunks.size());
    std::vector<u32> offsets;
    for (const auto& chunk : chunks) {
        offsets.push_back(at);
        at += 8u + static_cast<u32>(chunk.second->size());
    }
    std::vector<u8> blob;
    push_u32(blob, 0x43425844u);  // DXBC
    for (int i = 0; i < 4; ++i) push_u32(blob, 0u);
    push_u32(blob, 1u);
    push_u32(blob, at);
    push_u32(blob, static_cast<u32>(chunks.size()));
    for (const u32 offset : offsets) push_u32(blob, offset);
    for (const auto& chunk : chunks) {
        push_u32(blob, chunk.first);
        push_u32(blob, static_cast<u32>(chunk.second->size()));
        blob.insert(blob.end(), chunk.second->begin(), chunk.second->end());
    }
    u8 hash[16]{};
    ::vitreo::graphics::dxbc_container_checksum(blob.data(), at, hash);
    std::memcpy(blob.data() + 4, hash, sizeof(hash));
    return blob;
}

/// ps_5_0: dcl_constantbuffer cb5[1]; mov o0.xyzw, cb5[0].xyzw. b5 is past
/// the four flat constant-buffer slots: a descriptor-table shader.
std::vector<u8> table_cb5_pixel_shader() {
    return pixel_shader_blob({
        0x00000050u, 16u,                               // ps_5_0
        0x04000059u, 0x00208E46u, 5u, 1u,               // dcl_constantbuffer cb5[1]
        0x03000065u, 0x001020F2u, 0u,                   // dcl_output o0.xyzw
        0x06000036u, 0x001020F2u, 0u, 0x00208E46u, 5u, 0u,  // mov o0, cb5[0]
        0x0100003Eu,                                    // ret
    });
}

/// ps_5_0: dcl_resource_buffer (float,float,float,float) t9;
/// ld r0.xyzw, l(0,0,0,0), t9.xyzw; mov o0.xyzw, r0.xyzw. t9 is past the
/// eight flat shader-resource slots: a typed-buffer view in a table.
std::vector<u8> table_typed_t9_pixel_shader() {
    return pixel_shader_blob({
        0x00000050u, 27u,                               // ps_5_0
        0x04000858u, 0x00107000u, 9u, 0x00005555u,      // dcl_resource_buffer t9
        0x03000065u, 0x001020F2u, 0u,                   // dcl_output o0.xyzw
        0x02000068u, 1u,                                // dcl_temps 1
        0x0A00002Du, 0x001000F2u, 0u,                   // ld r0.xyzw,
        0x00004002u, 0u, 0u, 0u, 0u,                    //    l(0,0,0,0),
        0x00107E46u, 9u,                                //    t9.xyzw
        0x05000036u, 0x001020F2u, 0u, 0x00100E46u, 0u,  // mov o0, r0
        0x0100003Eu,                                    // ret
    });
}

/// ps_5_0 declaring a material-like binding set: t0..t15 (Texture2D, float),
/// s0..s3, cb0..cb5; writes cb5[0]. b5 puts every register space in
/// descriptor-table mode (timing probe only).
std::vector<u8> table_material_pixel_shader() {
    std::vector<u32> tokens{0x00000050u, 0u};  // ps_5_0, length patched below
    for (u32 cb = 0; cb < 6; ++cb) {
        tokens.insert(tokens.end(), {0x04000059u, 0x00208E46u, cb, 1u});
    }
    for (u32 s = 0; s < 4; ++s) tokens.insert(tokens.end(), {0x0300005Au, 0x00106000u, s});
    for (u32 t = 0; t < 16; ++t) {
        tokens.insert(tokens.end(), {0x04001858u, 0x00107000u, t, 0x00005555u});
    }
    tokens.insert(tokens.end(), {0x03000065u, 0x001020F2u, 0u,
                                 0x06000036u, 0x001020F2u, 0u, 0x00208E46u, 5u, 0u,
                                 0x0100003Eu});
    tokens[1] = static_cast<u32>(tokens.size());
    return pixel_shader_blob(tokens);
}

/// The guest side of one bitness: the managers, a stack and a bump arena.
class DeferredTranslateTest : public ::testing::TestWithParam<bool> {
protected:
    [[nodiscard]] bool x64() const { return GetParam(); }
    [[nodiscard]] usize ptr() const { return x64() ? 8u : 4u; }

    void SetUp() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) {
            GTEST_SKIP() << "no Metal device";
        }
        ::vitreo::graphics::set_active_backend_device(&::vitreo::graphics::MetalDevice::instance());
        handles.set_close_callback([](Handle, HandleType type, void* object) {
            if (type == HandleType::SharedResource) {
                release_shared_resource_handle_object(object);
            }
            return true;
        });
        dxgi = std::make_unique<DxgiManager>(
            memory, x64(),
            dxgi::AdapterInfo{
                .description = "Metal GPU",
                .vendor_id = dxgi::VENDOR_ID_APPLE,
                .dedicated_video_memory = 8ull * 1024 * 1024 * 1024,
            });
        d3d11 = std::make_unique<D3D11Manager>(
            memory, x64(), ::vitreo::graphics::MetalDevice::instance(), *dxgi);
        d3d11->set_handle_table(&handles);
        ASSERT_TRUE(memory.map_region(kDataBase, kDataSize,
                                      MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kStackBase, 0x2000,
                                      MemoryProtection::ReadWrite).is_ok());
        if (x64()) {
            cpu.mode = cpu::CpuMode::Long;
        } else {
            cpu.init_protected_mode();
        }
        cpu.gpr.rsp = kStackBase + 0x800;
        GuestAddr thunk = 0x70000010;
        DxgiManager::MethodThunks dxgi_thunks{};
        fill(dxgi_thunks, thunk);
        dxgi->set_method_thunks(dxgi_thunks);
        D3D11Manager::MethodThunks d3d11_thunks{};
        fill(d3d11_thunks, thunk);
        d3d11->set_method_thunks(d3d11_thunks);
        marshaler.attach_cpu(cpu);

        const GuestAddr device_out = out_slot();
        const GuestAddr level_out = out_slot();
        const GuestAddr context_out = out_slot();
        for (usize index = 0; index < 10; ++index) set_arg(index, 0);
        set_arg(1, d3d11::DRIVER_TYPE_HARDWARE);
        set_arg(6, d3d11::SDK_VERSION);
        set_arg(7, device_out);
        set_arg(8, level_out);
        set_arg(9, context_out);
        d3d11->impl_D3D11CreateDevice(marshaler);
        ASSERT_EQ(rax(), d3d11::S_OK);
        device = read_ptr(device_out);
        immediate = read_ptr(context_out);
        ASSERT_NE(device, 0u);
        ASSERT_NE(immediate, 0u);
        const GuestAddr deferred_out = out_slot();
        ASSERT_EQ(device_call(27, {0, deferred_out}), d3d11::S_OK);
        deferred = read_ptr(deferred_out);
        ASSERT_NE(deferred, 0u);
        vs = shader(12, vtfb_vs_fullscreen, sizeof(vtfb_vs_fullscreen));
        ps = shader(15, g_ps_cbcol, sizeof(g_ps_cbcol));
        ASSERT_NE(vs, 0u);
        ASSERT_NE(ps, 0u);
        // D3D11_RASTERIZER_DESC: SOLID, CULL_NONE, depth clip on.
        const std::array<u32, 10> rs{3, 1, 0, 0, 0, 0, 1, 0, 0, 0};
        const GuestAddr rs_out = out_slot();
        ASSERT_EQ(device_call(22, {put(rs), rs_out}), d3d11::S_OK);
        rasterizer = read_ptr(rs_out);
    }
    void TearDown() override {
        if (d3d11 != nullptr) {
            (void)::vitreo::graphics::MetalDevice::instance().wait_idle();
        }
    }

    template <typename Thunks>
    static void fill(Thunks& thunks, GuestAddr& next) {
        auto* fields = reinterpret_cast<GuestAddr*>(&thunks);
        for (usize i = 0; i < sizeof(Thunks) / sizeof(GuestAddr); ++i) {
            fields[i] = next;
            next += 0x10;
        }
    }

    void set_arg(usize index, u64 value) {
        if (!x64()) {
            ASSERT_TRUE(memory.write_u32(cpu.gpr.rsp + 4 + index * 4,
                                         static_cast<u32>(value)).is_ok());
            return;
        }
        switch (index) {
        case 0: cpu.gpr.rcx = value; break;
        case 1: cpu.gpr.rdx = value; break;
        case 2: cpu.gpr.r8 = value; break;
        case 3: cpu.gpr.r9 = value; break;
        default:
            ASSERT_TRUE(memory.write_u64(cpu.gpr.rsp + 0x28 + (index - 4) * 8,
                                         value).is_ok());
            break;
        }
    }
    [[nodiscard]] u32 rax() const { return static_cast<u32>(cpu.gpr.rax); }
    [[nodiscard]] GuestAddr read_ptr(GuestAddr at) {
        return x64() ? static_cast<GuestAddr>(memory.read_u64(at).value())
                     : memory.read_u32(at).value();
    }

    u32 device_call(usize slot, std::initializer_list<u64> args) {
        set_arg(0, device);
        usize index = 1;
        for (const u64 arg : args) set_arg(index++, arg);
        d3d11->impl_DeviceMethod(marshaler, slot);
        return rax();
    }
    u32 call(GuestAddr self, usize slot, std::initializer_list<u64> args) {
        set_arg(0, self);
        usize index = 1;
        for (const u64 arg : args) set_arg(index++, arg);
        d3d11->impl_ContextMethod(marshaler, slot);
        return rax();
    }

    GuestAddr put(const void* bytes, usize size) {
        const GuestAddr at = m_next;
        m_next += (size + 15) & ~usize{15};
        EXPECT_LE(m_next, kDataBase + kDataSize);
        EXPECT_TRUE(memory.write_bytes(at, static_cast<const Byte*>(bytes),
                                       size).is_ok());
        return at;
    }
    template <typename T, usize N>
    GuestAddr put(const std::array<T, N>& values) {
        return put(values.data(), sizeof(T) * N);
    }
    GuestAddr out_slot() {
        const u64 zero = 0;
        return put(&zero, sizeof(zero));
    }
    /// An array of guest pointers, pointer-sized.
    GuestAddr pointers(std::initializer_list<GuestAddr> values) {
        std::vector<u8> bytes;
        for (const GuestAddr v : values) {
            const u64 wide = v;
            bytes.insert(bytes.end(), reinterpret_cast<const u8*>(&wide),
                         reinterpret_cast<const u8*>(&wide) + ptr());
        }
        return put(bytes.data(), bytes.size());
    }

    GuestAddr shader(usize slot, const unsigned char* blob, usize size) {
        const GuestAddr code = put(blob, size);
        const GuestAddr out = out_slot();
        EXPECT_EQ(device_call(slot, {code, size, 0, out}), d3d11::S_OK);
        return read_ptr(out);
    }
    /// ID3D11Device::CreateBuffer; @p init: D3D11_SUBRESOURCE_DATA
    /// {pSysMem, 0, 0} (pointer-sized pSysMem).
    GuestAddr buffer(u32 bytes, u32 usage, u32 bind, u32 cpu_access, u32 misc,
                     const void* init) {
        const std::array<u32, 6> desc{bytes, usage, bind, cpu_access, misc, 0};
        GuestAddr data = 0;
        if (init != nullptr) {
            const GuestAddr sys_mem = put(init, bytes);
            data = x64() ? put(std::array<u64, 2>{sys_mem, 0})
                         : put(std::array<u32, 3>{
                               static_cast<u32>(sys_mem), 0, 0});
        }
        const GuestAddr out = out_slot();
        EXPECT_EQ(device_call(3, {put(desc), data, out}), d3d11::S_OK);
        return read_ptr(out);
    }
    GuestAddr constant_buffer(u32 usage, const Colour& c) {
        const auto words = cb_words(c);
        return buffer(64, usage, kBindConstant,
                      usage == D3D11_USAGE_DYNAMIC ? kCpuWrite : 0, 0,
                      words.data());
    }
    GuestAddr texture(u32 usage, u32 bind, u32 cpu_access) {
        const std::array<u32, 11> desc{kSide, kSide, 1, 1, kRgba8Unorm, 1, 0,
                                       usage, bind, cpu_access, 0};
        const GuestAddr out = out_slot();
        EXPECT_EQ(device_call(5, {put(desc), 0, out}), d3d11::S_OK);
        return read_ptr(out);
    }
    struct Target {
        GuestAddr texture{0};
        GuestAddr rtv{0};
    };
    /// A 4x4 render target cleared to transparent black.
    Target target() {
        Target t;
        t.texture = texture(D3D11_USAGE_DEFAULT, kBindRenderTarget, 0);
        const GuestAddr out = out_slot();
        EXPECT_EQ(device_call(9, {t.texture, 0, out}), d3d11::S_OK);
        t.rtv = read_ptr(out);
        const std::array<float, 4> clear{0, 0, 0, 0};
        call(immediate, 50, {t.rtv, put(clear)});
        return t;
    }
    /// Map(WRITE_DISCARD) @p resource on @p self, write @p bytes, Unmap.
    void map_write(GuestAddr self, GuestAddr resource, const void* bytes,
                   usize size) {
        const GuestAddr mapped = put(std::array<u64, 2>{0, 0});
        ASSERT_EQ(call(self, 14, {resource, 0, kMapWriteDiscard, 0, mapped}),
                  d3d11::S_OK);
        const GuestAddr data = read_ptr(mapped);
        ASSERT_NE(data, 0u);
        ASSERT_TRUE(memory.write_bytes(data, static_cast<const Byte*>(bytes),
                                       size).is_ok());
        call(self, 15, {resource, 0});
    }
    void map_colour(GuestAddr self, GuestAddr cb, const Colour& c) {
        const auto words = cb_words(c);
        map_write(self, cb, words.data(), sizeof(words));
    }
    void update_colour(GuestAddr self, GuestAddr cb, const Colour& c) {
        const auto words = cb_words(c);
        call(self, 48, {cb, 0, 0, put(words), 64, 64});  // UpdateSubresource
    }
    /// The full-screen pipeline (vtfb_vs_fullscreen + g_ps_cbcol, no input
    /// layout, CULL_NONE) on @p self, drawing into @p into with b0 = @p cb.
    void bind(GuestAddr self, const Target& into, GuestAddr cb) {
        call(self, 43, {rasterizer});           // RSSetState
        const std::array<float, 6> vp{0, 0, kSide, kSide, 0, 1};
        call(self, 44, {1, put(vp)});           // RSSetViewports
        call(self, 11, {vs, 0, 0});             // VSSetShader
        call(self, 9, {ps, 0, 0});              // PSSetShader
        call(self, 17, {0});                    // IASetInputLayout
        call(self, 24, {4});                    // TRIANGLELIST
        call(self, 33, {1, pointers({into.rtv}), 0});  // OMSetRenderTargets
        call(self, 16, {0, 1, pointers({cb})});        // PSSetConstantBuffers
    }
    GuestAddr finish(GuestAddr self, u32 restore = 0) {
        const GuestAddr out = out_slot();
        EXPECT_EQ(call(self, 114, {restore, out}), d3d11::S_OK);
        return read_ptr(out);
    }
    /// Every texel of @p t, read through a STAGING copy on the immediate
    /// context.
    std::vector<u32> texels(const Target& t) {
        const GuestAddr staging = texture(D3D11_USAGE_STAGING, 0, kCpuRead);
        call(immediate, 47, {staging, t.texture});  // CopyResource
        const GuestAddr mapped = put(std::array<u64, 2>{0, 0});
        EXPECT_EQ(call(immediate, 14, {staging, 0, kMapRead, 0, mapped}),
                  d3d11::S_OK);
        const GuestAddr data = read_ptr(mapped);
        const u32 row_pitch = memory.read_u32(mapped + ptr()).value();
        std::vector<u32> out;
        if (data == 0) return out;
        for (u32 y = 0; y < kSide; ++y) {
            for (u32 x = 0; x < kSide; ++x) {
                out.push_back(memory.read_u32(data + y * row_pitch + x * 4)
                                  .value());
            }
        }
        call(immediate, 15, {staging, 0});
        return out;
    }
    void expect_colour(const Target& t, const Colour& c, const char* what) {
        const auto got = texels(t);
        ASSERT_EQ(got.size(), kSide * kSide) << what;
        for (usize i = 0; i < got.size(); ++i) {
            EXPECT_EQ(got[i], rgba8(c)) << what << ": texel " << i;
        }
    }
    [[nodiscard]] D3D11Manager::TranslatedListForTest translated(
        GuestAddr list) const {
        return d3d11->translated_list_for_test(list);
    }
    [[nodiscard]] bool translating() const {
        return d3d11->deferred_translate_enabled();
    }

    /// D3D11_SUBRESOURCE_DATA {pSysMem, @p pitch, 0} for @p bytes of @p init
    /// (pSysMem pointer-sized).
    GuestAddr subresource(const void* init, usize bytes, u32 pitch) {
        const GuestAddr sys_mem = put(init, bytes);
        return x64() ? put(std::array<u64, 2>{sys_mem, pitch})
                     : put(std::array<u32, 3>{static_cast<u32>(sys_mem),
                                              pitch, 0});
    }
    /// A 4x4 R32G32B32A32_FLOAT texture @p bind, every texel @p texel.
    GuestAddr float4_texture(u32 bind, const std::array<float, 4>& texel) {
        std::array<float, kSide * kSide * 4> texels{};
        for (u32 i = 0; i < kSide * kSide; ++i) {
            std::copy(texel.begin(), texel.end(), texels.begin() + i * 4);
        }
        const std::array<u32, 11> desc{kSide, kSide, 1, 1, kRgba32Float, 1, 0,
                                       D3D11_USAGE_DEFAULT, bind, 0, 0};
        const GuestAddr out = out_slot();
        EXPECT_EQ(device_call(5, {put(desc),
                                  subresource(texels.data(), sizeof(texels),
                                              kSide * 16),
                                  out}),
                  d3d11::S_OK);
        return read_ptr(out);
    }
    /// ID3D11Device::CreateUnorderedAccessView with @p desc.
    template <usize N>
    GuestAddr uav(GuestAddr resource, const std::array<u32, N>& desc) {
        const GuestAddr out = out_slot();
        EXPECT_EQ(device_call(8, {resource, put(desc), out}), d3d11::S_OK);
        return read_ptr(out);
    }
    /// ID3D11Device::CreateShaderResourceView with @p desc.
    template <usize N>
    GuestAddr srv(GuestAddr resource, const std::array<u32, N>& desc) {
        const GuestAddr out = out_slot();
        EXPECT_EQ(device_call(7, {resource, put(desc), out}), d3d11::S_OK);
        return read_ptr(out);
    }
    /// OMSetRenderTargetsAndUnorderedAccessViews(1, {into.rtv}, NULL,
    /// @p slot, 1, {@p view}, @p initial_count) on @p self.
    void bind_uav(GuestAddr self, const Target& into, u32 slot, GuestAddr view,
                  GuestAddr initial_count = 0) {
        call(self, 34, {1, pointers({into.rtv}), 0, slot, 1,
                        pointers({view}), initial_count});
    }
    /// The bytes of buffer @p resource, read through a STAGING copy on the
    /// immediate context.
    std::vector<u32> buffer_words(GuestAddr resource, u32 bytes) {
        const GuestAddr staging =
            buffer(bytes, D3D11_USAGE_STAGING, 0, kCpuRead, 0, nullptr);
        call(immediate, 47, {staging, resource});  // CopyResource
        const GuestAddr mapped = put(std::array<u64, 2>{0, 0});
        EXPECT_EQ(call(immediate, 14, {staging, 0, kMapRead, 0, mapped}),
                  d3d11::S_OK);
        const GuestAddr data = read_ptr(mapped);
        std::vector<u32> out;
        if (data == 0) return out;
        for (u32 i = 0; i < bytes / 4; ++i) {
            out.push_back(memory.read_u32(data + i * 4).value());
        }
        call(immediate, 15, {staging, 0});
        return out;
    }
    /// Every texel of the R32G32B32A32_FLOAT @p resource, through a STAGING
    /// copy on the immediate context.
    std::vector<std::array<float, 4>> float4_texels(GuestAddr resource) {
        const std::array<u32, 11> desc{kSide, kSide, 1, 1, kRgba32Float, 1, 0,
                                       D3D11_USAGE_STAGING, 0, kCpuRead, 0};
        const GuestAddr out = out_slot();
        EXPECT_EQ(device_call(5, {put(desc), 0, out}), d3d11::S_OK);
        const GuestAddr staging = read_ptr(out);
        call(immediate, 47, {staging, resource});
        const GuestAddr mapped = put(std::array<u64, 2>{0, 0});
        EXPECT_EQ(call(immediate, 14, {staging, 0, kMapRead, 0, mapped}),
                  d3d11::S_OK);
        const GuestAddr data = read_ptr(mapped);
        const u32 row_pitch = memory.read_u32(mapped + ptr()).value();
        std::vector<std::array<float, 4>> texels;
        if (data == 0) return texels;
        for (u32 y = 0; y < kSide; ++y) {
            for (u32 x = 0; x < kSide; ++x) {
                std::array<float, 4> t{};
                for (u32 c = 0; c < 4; ++c) {
                    t[c] = std::bit_cast<float>(
                        memory.read_u32(data + y * row_pitch + x * 16 + c * 4)
                            .value());
                }
                texels.push_back(t);
            }
        }
        call(immediate, 15, {staging, 0});
        return texels;
    }

    static constexpr GuestAddr kDataBase = 0x100000;
    static constexpr usize kDataSize = 0x400000;
    static constexpr GuestAddr kStackBase = 0x80000;

    GuestMemory memory;
    cpu::CpuState cpu;
    HandleTable handles;
    std::unique_ptr<DxgiManager> dxgi;
    std::unique_ptr<D3D11Manager> d3d11;
    Marshaler marshaler{memory};
    GuestAddr device{0};
    GuestAddr immediate{0};
    GuestAddr deferred{0};
    GuestAddr vs{0};
    GuestAddr ps{0};
    GuestAddr rasterizer{0};
    GuestAddr m_next{kDataBase + 0x100};
};

// A Map(WRITE_DISCARD) of the list's constant buffer on the immediate
// context after FinishCommandList and before ExecuteCommandList: the list's
// draw shades what the buffer holds when it executes.
TEST_P(DeferredTranslateTest, ImmediateDiscardBetweenFinishAndExecuteIsSeen) {
    const Target t = target();
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DYNAMIC, kRed);
    map_colour(immediate, cb, kRed);
    bind(deferred, t, cb);
    call(deferred, 13, {3, 0});  // Draw(3, 0)
    const GuestAddr list = finish(deferred);
    ASSERT_NE(list, 0u);
    EXPECT_EQ(translated(list).draws, translating() ? 1u : 0u)
        << "the draw was not translated";
    for (const u32 texel : texels(t)) {
        EXPECT_EQ(texel, 0u) << "the list drew before ExecuteCommandList";
    }
    map_colour(immediate, cb, kGreen);
    call(immediate, 58, {list, 0});  // ExecuteCommandList(list, FALSE)
    EXPECT_EQ(translated(list).spliced, translating());
    expect_colour(t, kGreen, "after ExecuteCommandList");
}

// ExecuteCommandList resolves the list's bindings to the storage they have
// when it executes (Learn: the command list runs in order on the
// immediate context at that call). A Map(WRITE_DISCARD) on the immediate
// context after it returns renames the buffer for later work only; the
// executed draw still shades the executed contents, however late the
// backend finishes encoding it. Releasing the application's references to
// the list and the buffer right after does not take that storage away.
TEST_P(DeferredTranslateTest, ImmediateDiscardAfterExecuteIsNotSeen) {
    const Target t = target();
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DYNAMIC, kRed);
    bind(deferred, t, cb);
    call(deferred, 13, {3, 0});  // Draw(3, 0)
    const GuestAddr list = finish(deferred);
    ASSERT_NE(list, 0u);
    map_colour(immediate, cb, kGreen);
    call(immediate, 58, {list, 0});  // ExecuteCommandList(list, FALSE)
    EXPECT_EQ(translated(list).spliced, translating());
    map_colour(immediate, cb, kBlue);
    set_arg(0, list);
    d3d11->impl_CommandListMethod(marshaler, 2);  // Release
    expect_colour(t, kGreen, "a discard after ExecuteCommandList");
}

// The same through a descriptor table (b5): the table's words are
// published from the storage of the execute, not of a later discard.
TEST_P(DeferredTranslateTest, TableDrawIgnoresDiscardAfterExecute) {
    const Target t = target();
    const auto blob = table_cb5_pixel_shader();
    const GuestAddr ps_b5 = shader(15, blob.data(), blob.size());
    ASSERT_NE(ps_b5, 0u);
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DYNAMIC, kRed);
    bind(deferred, t, cb);
    call(deferred, 9, {ps_b5, 0, 0});
    call(deferred, 16, {5, 1, pointers({cb})});  // PSSetConstantBuffers(5)
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    ASSERT_NE(list, 0u);
    EXPECT_EQ(translated(list).draws, translating() ? 1u : 0u);
    map_colour(immediate, cb, kGreen);
    call(immediate, 58, {list, 0});
    EXPECT_EQ(translated(list).spliced, translating());
    map_colour(immediate, cb, kBlue);
    set_arg(0, list);
    d3d11->impl_CommandListMethod(marshaler, 2);  // Release
    expect_colour(t, kGreen, "a discard after ExecuteCommandList");
}

// Timing probe, not a contract (run with --gtest_also_run_disabled_tests):
// the time ExecuteCommandList spends on the executing thread for a list of
// table-bound draws. VITREO_METAL_ENCODE_LANES=0 applies relocations there.
TEST_P(DeferredTranslateTest, DISABLED_ExecuteCommandListThreadTime) {
    const Target t = target();
    const auto blob = table_cb5_pixel_shader();
    const GuestAddr ps_b5 = shader(15, blob.data(), blob.size());
    ASSERT_NE(ps_b5, 0u);
    std::vector<GuestAddr> cbs;
    for (int i = 0; i < 64; ++i) cbs.push_back(constant_buffer(D3D11_USAGE_DYNAMIC, kGreen));
    bind(deferred, t, cbs[0]);
    call(deferred, 9, {ps_b5, 0, 0});
    double best = 1e9;
    for (int rep = 0; rep < 5; ++rep) {
        for (int i = 0; i < 2000; ++i) {
            call(deferred, 16, {5, 1, pointers({cbs[i % cbs.size()]})});
            call(deferred, 13, {3, 0});
        }
        const GuestAddr list = finish(deferred);
        ASSERT_NE(list, 0u);
        const auto start = std::chrono::steady_clock::now();
        call(immediate, 58, {list, 0});
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        best = std::min(best, ms);
        expect_colour(t, kGreen, "timed list");
        set_arg(0, list);
        d3d11->impl_CommandListMethod(marshaler, 2);
    }
    std::fprintf(stderr, "[timing] ExecuteCommandList(2000 table draws) %.3f ms on the executing thread\n", best);
}

// Timing probe, not a contract (run with --gtest_also_run_disabled_tests):
// recording cost per translated deferred draw, with per-object constant
// buffers changing every draw through a descriptor-table pixel shader.
// VITREO_PROBE_SECONDS repeats it for a profiler to attach.
TEST_P(DeferredTranslateTest, DISABLED_RecordTranslatedDrawThroughput) {
    const Target t = target();
    const auto blob = table_cb5_pixel_shader();
    const GuestAddr ps_b5 = shader(15, blob.data(), blob.size());
    ASSERT_NE(ps_b5, 0u);
    std::vector<GuestAddr> cbs;
    for (int i = 0; i < 64; ++i) cbs.push_back(constant_buffer(D3D11_USAGE_DYNAMIC, kGreen));
    std::vector<GuestAddr> cb_ptrs;
    for (const GuestAddr cb : cbs) cb_ptrs.push_back(pointers({cb}));
    const char* seconds_text = std::getenv("VITREO_PROBE_SECONDS");
    const double seconds = seconds_text != nullptr ? std::atof(seconds_text) : 0.0;
    constexpr int kDraws = 20000;
    double best = 1e9;
    const auto begin = std::chrono::steady_clock::now();
    for (int rep = 0;; ++rep) {
        bind(deferred, t, cbs[0]);
        call(deferred, 9, {ps_b5, 0, 0});
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < kDraws; ++i) {
            call(deferred, 16, {5, 1, cb_ptrs[i % cb_ptrs.size()]});      // PS b5
            call(deferred, 7, {0, 1, cb_ptrs[(i * 7) % cb_ptrs.size()]}); // VS b0
            call(deferred, 13, {3, 0});
        }
        const double us = std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - start).count() / kDraws;
        best = std::min(best, us);
        const GuestAddr list = finish(deferred);
        ASSERT_NE(list, 0u);
        if (rep == 0) {
            EXPECT_EQ(translated(list).draws, translating() ? u32{kDraws} : 0u);
        }
        call(immediate, 58, {list, 0});
        set_arg(0, list);
        d3d11->impl_CommandListMethod(marshaler, 2);
        if (rep >= 3 && std::chrono::duration<double>(
                std::chrono::steady_clock::now() - begin).count() >= seconds) break;
    }
    expect_colour(t, kGreen, "probe list");
    std::fprintf(stderr, "[timing] record+translate %.2f us per deferred draw (3 calls)\n", best);
}

// A shader binding constant buffers, shader resources and samplers through
// descriptor tables syncs three tables for one draw; each table's slot run
// (BackendDescriptorTable::begin_update) must end before the draw publishes
// them. Two draws, so the second finds every table free again.
TEST_P(DeferredTranslateTest, DrawSyncingThreeTablesPublishesEach) {
    const Target t = target();
    const auto blob = table_material_pixel_shader();
    const GuestAddr ps_mat = shader(15, blob.data(), blob.size());
    ASSERT_NE(ps_mat, 0u);
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DYNAMIC, kGreen);
    const GuestAddr tex = texture(D3D11_USAGE_DEFAULT, kBindShaderResource, 0);
    const GuestAddr view = srv(tex, std::array<u32, 4>{kRgba8Unorm, 4u, 0u, 1u});
    ASSERT_NE(view, 0u);
    bind(deferred, t, cb);
    call(deferred, 9, {ps_mat, 0, 0});
    call(deferred, 16, {0, 6, pointers({cb, cb, cb, cb, cb, cb})});
    call(deferred, 8, {0, 1, pointers({view})});
    call(deferred, 13, {3, 0});
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    ASSERT_NE(list, 0u);
    EXPECT_EQ(translated(list).draws, translating() ? 2u : 0u);
    call(immediate, 58, {list, 0});
    expect_colour(t, kGreen, "a draw over three descriptor tables");
}

// Timing probe, not a contract (run with --gtest_also_run_disabled_tests,
// x64): translated deferred draws recorded by 1 and by 8 threads at once,
// each into its own deferred context, in lists of 2000 table-bound draws
// that rebind a per-object b5 every draw. Equal per-draw times mean the
// recording scales; 8x means it is serialized.
TEST_P(DeferredTranslateTest, DISABLED_ParallelTranslatedRecordingScales) {
    if (!x64()) GTEST_SKIP() << "x64 calling convention only";
    constexpr u32 kThreads = 8;
    constexpr u32 kPerList = 2000;
    const char* draws_text = std::getenv("VITREO_PROBE_DRAWS");
    const u32 total = draws_text != nullptr ? static_cast<u32>(std::atoi(draws_text)) : 40000u;
    const Target t = target();
    const auto blob = table_cb5_pixel_shader();
    const GuestAddr ps_b5 = shader(15, blob.data(), blob.size());
    ASSERT_NE(ps_b5, 0u);
    std::vector<GuestAddr> cb_ptrs;
    for (int i = 0; i < 32; ++i) cb_ptrs.push_back(pointers({constant_buffer(D3D11_USAGE_DYNAMIC, kGreen)}));
    std::array<GuestAddr, kThreads> contexts{};
    for (u32 k = 0; k < kThreads; ++k) {
        const GuestAddr out = out_slot();
        ASSERT_EQ(device_call(27, {0, out}), d3d11::S_OK);
        contexts[k] = read_ptr(out);
        bind(contexts[k], t, 0);
        call(contexts[k], 9, {ps_b5, 0, 0});
    }
    struct Worker {
        cpu::CpuState cpu{};
        std::unique_ptr<Marshaler> marshaler;
        GuestAddr stack{0};
        GuestAddr out{0};
    };
    std::array<Worker, kThreads> workers{};
    for (u32 k = 0; k < kThreads; ++k) {
        Worker& w = workers[k];
        w.stack = 0xA0000 + k * 0x2000;
        ASSERT_TRUE(memory.map_region(w.stack, 0x2000, MemoryProtection::ReadWrite).is_ok());
        w.cpu.mode = cpu::CpuMode::Long;
        w.cpu.gpr.rsp = w.stack + 0x800;
        w.marshaler = std::make_unique<Marshaler>(memory);
        w.marshaler->attach_cpu(w.cpu);
        w.out = out_slot();
    }
    const auto ctx_call = [&](Worker& w, GuestAddr self, usize slot,
                              u64 a1, u64 a2, u64 a3) {
        w.cpu.gpr.rcx = self;
        w.cpu.gpr.rdx = a1;
        w.cpu.gpr.r8 = a2;
        w.cpu.gpr.r9 = a3;
        d3d11->impl_ContextMethod(*w.marshaler, slot);
        return static_cast<u32>(w.cpu.gpr.rax);
    };
    std::array<std::vector<GuestAddr>, kThreads> lists{};
    // keep: hold the lists for checking; else each worker releases its list
    // as soon as it is finished, so payloads recycle as a frame's do.
    const auto run = [&](u32 count, bool keep) {
        std::atomic<u32> ready{0};
        std::atomic<bool> go{false};
        std::vector<double> us(count, 0.0);
        std::vector<std::thread> threads;
        for (u32 k = 0; k < count; ++k) {
            threads.emplace_back([&, k] {
                Worker& w = workers[k];
                ++ready;
                while (!go.load()) {}
                double spent = 0;
                for (u32 done = 0; done < total; done += kPerList) {
                    const auto start = std::chrono::steady_clock::now();
                    for (u32 i = 0; i < kPerList; ++i) {
                        (void)ctx_call(w, contexts[k], 16, 5, 1, cb_ptrs[(i + k) % cb_ptrs.size()]);
                        (void)ctx_call(w, contexts[k], 13, 3, 0, 0);
                    }
                    spent += std::chrono::duration<double, std::micro>(
                        std::chrono::steady_clock::now() - start).count();
                    (void)memory.write_u64(w.out, 0);
                    (void)ctx_call(w, contexts[k], 114, 1, w.out, 0);  // FinishCommandList(TRUE)
                    const GuestAddr list = memory.read_u64(w.out).value();
                    if (keep) {
                        lists[k].push_back(list);
                    } else if (list != 0) {
                        w.cpu.gpr.rcx = list;
                        d3d11->impl_CommandListMethod(*w.marshaler, 2);  // Release
                    }
                }
                us[k] = spent / total;
            });
        }
        while (ready.load() != count) {}
        go = true;
        for (std::thread& thread : threads) thread.join();
        double mean = 0;
        for (double v : us) mean += v;
        return mean / count;
    };
    const auto release_lists = [&](bool check) {
        for (u32 k = 0; k < kThreads; ++k) {
            for (const GuestAddr list : lists[k]) {
                ASSERT_NE(list, 0u);
                if (check) {
                    EXPECT_EQ(translated(list).draws, translating() ? kPerList : 0u)
                        << "context " << k << ": draws were not translated";
                }
                set_arg(0, list);
                d3d11->impl_CommandListMethod(marshaler, 2);
            }
            lists[k].clear();
        }
    };
    (void)run(kThreads, true);  // warm every context and its lists' capacity
    release_lists(true);
    (void)run(kThreads, false);
    const double one = run(1, false);
    const double eight = run(kThreads, false);
    std::fprintf(stderr, "[timing] translated deferred draw record: 1 thread %.2f us, %u threads %.2f us per draw per thread (x%.2f)\n",
                 one, kThreads, eight, eight / one);
}

// Timing probe (as above) with a material-like pixel shader: 16 SRVs, 4
// samplers, 6 constant buffers, all table-bound; every draw rebinds the
// per-object constant buffers and every fourth draw a new texture set.
TEST_P(DeferredTranslateTest, DISABLED_RecordMaterialDrawThroughput) {
    const Target t = target();
    const auto blob = table_material_pixel_shader();
    const GuestAddr ps_mat = shader(15, blob.data(), blob.size());
    ASSERT_NE(ps_mat, 0u);
    // VITREO_PROBE_OBJECTS: distinct constant buffers (views: a quarter),
    // a game-sized working set instead of a cache-resident one.
    const char* objects_text = std::getenv("VITREO_PROBE_OBJECTS");
    const int objects = objects_text != nullptr ? std::atoi(objects_text) : 64;
    std::vector<GuestAddr> cbs;
    for (int i = 0; i < objects; ++i) cbs.push_back(constant_buffer(D3D11_USAGE_DYNAMIC, kGreen));
    std::vector<GuestAddr> views;
    for (int i = 0; i < std::max(48, objects / 4); ++i) {
        const GuestAddr tex = texture(D3D11_USAGE_DEFAULT, kBindShaderResource, 0);
        views.push_back(srv(tex, std::array<u32, 4>{kRgba8Unorm, 4u, 0u, 1u}));
        ASSERT_NE(views.back(), 0u);
    }
    std::vector<GuestAddr> sets;
    for (int m = 0; m < std::max(16, objects / 16); ++m) {
        std::vector<u8> bytes;
        for (int i = 0; i < 16; ++i) {
            const u64 wide = views[(m * 5 + i) % views.size()];
            bytes.insert(bytes.end(), reinterpret_cast<const u8*>(&wide),
                         reinterpret_cast<const u8*>(&wide) + ptr());
        }
        sets.push_back(put(bytes.data(), bytes.size()));
    }
    std::vector<GuestAddr> cb_sets;
    const int n = objects;
    for (int i = 0; i < n; ++i) {
        cb_sets.push_back(pointers({cbs[i], cbs[(i + 1) % n], cbs[(i + 2) % n],
                                    cbs[(i + 3) % n], cbs[(i + 4) % n], cbs[(i + 5) % n]}));
    }
    const char* seconds_text = std::getenv("VITREO_PROBE_SECONDS");
    const double seconds = seconds_text != nullptr ? std::atof(seconds_text) : 0.0;
    constexpr int kDraws = 10000;
    double best = 1e9;
    const auto begin = std::chrono::steady_clock::now();
    for (int rep = 0;; ++rep) {
        bind(deferred, t, cbs[0]);
        call(deferred, 9, {ps_mat, 0, 0});
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < kDraws; ++i) {
            if (i % 4 == 0) call(deferred, 8, {0, 16, sets[(i / 4) % sets.size()]});
            call(deferred, 16, {0, 6, cb_sets[i % cb_sets.size()]});
            call(deferred, 7, {0, 1, cb_sets[(i * 7) % cb_sets.size()]});
            call(deferred, 13, {3, 0});
        }
        const double us = std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - start).count() / kDraws;
        best = std::min(best, us);
        const GuestAddr list = finish(deferred);
        ASSERT_NE(list, 0u);
        if (rep == 0) {
            EXPECT_EQ(translated(list).draws, translating() ? u32{kDraws} : 0u);
        }
        call(immediate, 58, {list, 0});
        set_arg(0, list);
        d3d11->impl_CommandListMethod(marshaler, 2);
        if (rep >= 3 && std::chrono::duration<double>(
                std::chrono::steady_clock::now() - begin).count() >= seconds) break;
    }
    expect_colour(t, kGreen, "probe list");
    std::fprintf(stderr, "[timing] material record+translate %.2f us per deferred draw\n", best);
}

// Deferred Map(WRITE_DISCARD)s of one constant buffer, each followed by a
// draw into its own target: each draw reads the block its Map handed out
// (the upload replays at execute, renaming the buffer; the draw after it
// resolves to the new storage).
TEST_P(DeferredTranslateTest, InListDiscardThenDrawSeesBlock) {
    const Target first = target();
    const Target second = target();
    const Target third = target();
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DYNAMIC, kRed);
    bind(deferred, first, cb);
    map_colour(deferred, cb, kBlue);
    call(deferred, 13, {3, 0});
    call(deferred, 33, {1, pointers({second.rtv}), 0});
    map_colour(deferred, cb, kYellow);
    call(deferred, 13, {3, 0});
    call(deferred, 33, {1, pointers({third.rtv}), 0});
    map_colour(deferred, cb, kCyan);
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 3u : 0u);
    call(immediate, 58, {list, 0});
    expect_colour(first, kBlue, "first draw");
    expect_colour(second, kYellow, "second draw");
    expect_colour(third, kCyan, "third draw");
}

// One list executed twice: the first execute splices the translated draw,
// the second replays the recording. Both see the list's own
// UpdateSubresource, whatever the immediate context wrote in between.
TEST_P(DeferredTranslateTest, ListExecutedTwiceIsCorrectBothTimes) {
    const Target t = target();
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kRed);
    bind(deferred, t, cb);
    update_colour(deferred, cb, kYellow);
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 1u : 0u);
    call(immediate, 58, {list, 0});
    EXPECT_EQ(translated(list).spliced, translating());
    expect_colour(t, kYellow, "first execute");

    const std::array<float, 4> clear{0, 0, 0, 0};
    call(immediate, 50, {t.rtv, put(clear)});
    update_colour(immediate, cb, kMagenta);
    call(immediate, 58, {list, 0});
    expect_colour(t, kYellow, "second execute");
    // And a third time after a Map-free immediate rewrite, still the list's.
    update_colour(immediate, cb, kCyan);
    call(immediate, 58, {list, 0});
    expect_colour(t, kYellow, "third execute");
}

// An occlusion query begun on the immediate context counts the samples of
// the list's draw: 4x4 one-sample pixels, no depth or stencil test, 16.
// (Splicing is refused while a query is building on the executing context;
// the list replays and its draw is counted.)
TEST_P(DeferredTranslateTest, OpenImmediateOcclusionQueryCountsListDraws) {
    const Target t = target();
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kGreen);
    bind(deferred, t, cb);
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 1u : 0u);
    const std::array<u32, 2> qdesc{1 /* OCCLUSION */, 0};
    const GuestAddr qout = out_slot();
    ASSERT_EQ(device_call(24, {put(qdesc), qout}), d3d11::S_OK);
    const GuestAddr query = read_ptr(qout);
    call(immediate, 27, {query});  // Begin
    call(immediate, 58, {list, 0});
    call(immediate, 28, {query});  // End
    EXPECT_FALSE(translated(list).spliced)
        << "a list spliced while a query was building on the executing context";
    const GuestAddr data = out_slot();
    u32 hr = 1;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (hr == 1 && std::chrono::steady_clock::now() < deadline) {
        hr = call(immediate, 29, {query, data, 8, 0});  // GetData
    }
    ASSERT_EQ(hr, d3d11::S_OK);
    EXPECT_EQ(memory.read_u64(data).value(), u64{kSide * kSide});
    expect_colour(t, kGreen, "the counted draw");
    // With the query ended the next execute splices: the list was not
    // spliced yet.
    const std::array<float, 4> clear{0, 0, 0, 0};
    call(immediate, 50, {t.rtv, put(clear)});
    call(immediate, 58, {list, 0});
    EXPECT_EQ(translated(list).spliced, translating());
    expect_colour(t, kGreen, "the spliced draw");
}

// Hot consecutive draws must not keep a previous eligibility decision over
// Begin/End. Only the two bracketed full-target draws count into this query.
TEST_P(DeferredTranslateTest, ConsecutiveDrawEligibilityRefreshesAtQueryBoundaries) {
    const Target t = target();
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kGreen);
    const std::array<u32, 2> qdesc{1 /* OCCLUSION */, 0};
    const GuestAddr qout = out_slot();
    ASSERT_EQ(device_call(24, {put(qdesc), qout}), d3d11::S_OK);
    const GuestAddr query = read_ptr(qout);
    bind(deferred, t, cb);
    call(deferred, 13, {3, 0});
    call(deferred, 13, {3, 0});
    call(deferred, 27, {query});
    call(deferred, 13, {3, 0});
    call(deferred, 13, {3, 0});
    call(deferred, 28, {query});
    call(deferred, 13, {3, 0});
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 4u : 0u);
    call(immediate, 58, {list, 0});
    const GuestAddr data = out_slot();
    u32 hr = 1;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (hr == 1 && std::chrono::steady_clock::now() < deadline) {
        hr = call(immediate, 29, {query, data, 8, 0});
    }
    ASSERT_EQ(hr, d3d11::S_OK);
    EXPECT_EQ(memory.read_u64(data).value(), u64{2 * kSide * kSide});
    expect_colour(t, kGreen, "consecutive draws around a deferred query");
}

// Translated and replayed runs interleaved in one list: a translated draw;
// a DrawIndexed through a DEFAULT index buffer, which is not translated (its
// indices are scanned on the CPU, and a DEFAULT buffer's bytes may change)
// and replays with the bindings it was recorded under; a translated
// DrawIndexed through an IMMUTABLE index buffer; a clear between them; a
// draw whose vertex buffer the list itself maps. Every target holds the
// colour its own draw shades.
TEST_P(DeferredTranslateTest, MixedRunsStateMatchesReplay) {
    const Target a = target();
    const Target b = target();
    const Target c = target();
    const Target d = target();
    const Target e = target();
    const GuestAddr cb_red = constant_buffer(D3D11_USAGE_DEFAULT, kRed);
    const GuestAddr cb_blue = constant_buffer(D3D11_USAGE_DEFAULT, kBlue);
    const GuestAddr cb_yellow = constant_buffer(D3D11_USAGE_DEFAULT, kYellow);
    const std::array<u16, 4> indices{0, 1, 2, 0};
    const GuestAddr ib_default =
        buffer(sizeof(indices), D3D11_USAGE_DEFAULT, kBindIndex, 0, 0,
               indices.data());
    const GuestAddr ib_immutable =
        buffer(sizeof(indices), D3D11_USAGE_IMMUTABLE, kBindIndex, 0, 0,
               indices.data());

    bind(deferred, a, cb_red);
    call(deferred, 13, {3, 0});                       // translated: a red
    call(deferred, 33, {1, pointers({b.rtv}), 0});
    call(deferred, 16, {0, 1, pointers({cb_blue})});
    call(deferred, 19, {ib_default, kR16Uint, 0});    // IASetIndexBuffer
    call(deferred, 12, {3, 0, 0});                    // replayed: b blue
    const std::array<float, 4> white{1, 1, 1, 1};
    call(deferred, 50, {e.rtv, put(white)});          // replayed clear
    call(deferred, 33, {1, pointers({c.rtv}), 0});
    call(deferred, 16, {0, 1, pointers({cb_yellow})});
    call(deferred, 19, {ib_immutable, kR16Uint, 0});
    call(deferred, 12, {3, 0, 0});                    // translated: c yellow

    // POSITION / COLOR (vs_pos_col, ps_col): a full-target triangle in a
    // DYNAMIC vertex buffer the list maps itself.
    const GuestAddr position = put("POSITION", 9);
    const GuestAddr colour = put("COLOR", 6);
    std::vector<u8> layout;
    const auto element = [&](GuestAddr name, u32 offset) {
        const u64 wide = name;
        layout.insert(layout.end(), reinterpret_cast<const u8*>(&wide),
                      reinterpret_cast<const u8*>(&wide) + ptr());
        // SemanticIndex, R32G32B32A32_FLOAT, InputSlot 0, offset,
        // PER_VERTEX, step 0.
        const std::array<u32, 6> fields{0, 2, 0, offset, 0, 0};
        layout.insert(layout.end(), reinterpret_cast<const u8*>(fields.data()),
                      reinterpret_cast<const u8*>(fields.data()) +
                          sizeof(fields));
    };
    element(position, 0);
    element(colour, 16);
    const GuestAddr vs_pos_col = shader(12, g_vs_pos_col, sizeof(g_vs_pos_col));
    const GuestAddr ps_col = shader(15, g_ps_col, sizeof(g_ps_col));
    const GuestAddr layout_out = out_slot();
    ASSERT_EQ(device_call(11, {put(layout.data(), layout.size()), 2,
                               put(g_vs_pos_col, sizeof(g_vs_pos_col)),
                               sizeof(g_vs_pos_col), layout_out}),
              d3d11::S_OK);
    const GuestAddr input_layout = read_ptr(layout_out);
    const auto triangle = [](const Colour& col) {
        std::array<float, 24> v{};
        const std::array<std::array<float, 2>, 3> xy{
            {{-1.0f, -1.0f}, {-1.0f, 3.0f}, {3.0f, -1.0f}}};
        for (usize i = 0; i < 3; ++i) {
            v[i * 8 + 0] = xy[i][0];
            v[i * 8 + 1] = xy[i][1];
            v[i * 8 + 2] = 0.5f;
            v[i * 8 + 3] = 1.0f;
            v[i * 8 + 4] = col.r;
            v[i * 8 + 5] = col.g;
            v[i * 8 + 6] = col.b;
            v[i * 8 + 7] = 1.0f;
        }
        return v;
    };
    const auto magenta = triangle(kMagenta);
    const GuestAddr vb = buffer(sizeof(magenta), D3D11_USAGE_DYNAMIC,
                                kBindVertex, kCpuWrite, 0, magenta.data());
    const auto cyan = triangle(kCyan);
    call(deferred, 11, {vs_pos_col, 0, 0});
    call(deferred, 9, {ps_col, 0, 0});
    call(deferred, 17, {input_layout});
    const std::array<u32, 1> strides{32};
    const std::array<u32, 1> offsets{0};
    call(deferred, 18, {0, 1, pointers({vb}), put(strides), put(offsets)});
    call(deferred, 33, {1, pointers({d.rtv}), 0});
    map_write(deferred, vb, cyan.data(), sizeof(cyan));
    call(deferred, 13, {3, 0});                       // translated: d cyan
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 3u : 0u)
        << "translated: the plain draw, the IMMUTABLE DrawIndexed and the "
           "vertex-buffer draw";
    EXPECT_GE(translated(list).runs, translating() ? 4u : 0u);

    call(immediate, 58, {list, 0});
    expect_colour(a, kRed, "translated draw");
    expect_colour(b, kBlue, "replayed DrawIndexed");
    expect_colour(c, kYellow, "translated DrawIndexed");
    expect_colour(d, kCyan, "translated vertex-buffer draw");
    expect_colour(e, {1, 1, 1}, "replayed clear");
}

// A DrawIndexedInstancedIndirect reads its counts when the list executes:
// the immediate context rewrites the argument buffer (IndexCount 3 -> 0)
// after FinishCommandList, and the list then draws nothing.
TEST_P(DeferredTranslateTest, IndirectDrawReadsArgumentsAtExecute) {
    const Target drawn = target();
    const Target empty = target();
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kGreen);
    const std::array<u16, 4> indices{0, 1, 2, 0};
    const GuestAddr ib = buffer(sizeof(indices), D3D11_USAGE_DEFAULT,
                                kBindIndex, 0, 0, indices.data());
    // D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS, twice.
    const std::array<u32, 10> args{3, 1, 0, 0, 0, 3, 1, 0, 0, 0};
    const GuestAddr arguments = buffer(sizeof(args), D3D11_USAGE_DEFAULT, 0, 0,
                                       kMiscDrawIndirectArgs, args.data());
    bind(deferred, drawn, cb);
    call(deferred, 19, {ib, kR16Uint, 0});
    call(deferred, 39, {arguments, 0});
    call(deferred, 33, {1, pointers({empty.rtv}), 0});
    call(deferred, 39, {arguments, 20});
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 2u : 0u);
    const std::array<u32, 5> none{0, 1, 0, 0, 0};
    const std::array<u32, 6> box{20, 0, 0, 40, 1, 1};
    call(immediate, 48, {arguments, 0, put(box), put(none), 0, 0});
    call(immediate, 58, {list, 0});
    expect_colour(drawn, kGreen, "the first indirect draw");
    const auto got = texels(empty);
    ASSERT_EQ(got.size(), kSide * kSide);
    for (const u32 texel : got) {
        EXPECT_EQ(texel, 0u) << "a draw of IndexCount 0 wrote the target";
    }
}

// A run of DrawIndexedInstancedIndirect calls over consecutive argument
// records (Learn: each call draws with the arguments at its own
// AlignedByteOffsetForArgs). Recorded as one stepped run, every call still
// reads its own record: with only one record of the run naming indices, the
// target is drawn exactly when that record's call is in the run.
TEST_P(DeferredTranslateTest, IndirectRunReadsEachRecord) {
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kGreen);
    const std::array<u16, 4> indices{0, 1, 2, 0};
    const GuestAddr ib = buffer(sizeof(indices), D3D11_USAGE_DEFAULT,
                                kBindIndex, 0, 0, indices.data());
    constexpr u32 kRecords = 8;
    // D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS x 8: only `live` draws.
    const auto arguments_with = [&](u32 live) {
        std::array<u32, kRecords * 5> args{};
        for (u32 r = 0; r < kRecords; ++r) {
            args[r * 5 + 0] = r == live ? 3u : 0u;  // IndexCountPerInstance
            args[r * 5 + 1] = 1;                    // InstanceCount
        }
        return buffer(sizeof(args), D3D11_USAGE_DEFAULT, 0, 0,
                      kMiscDrawIndirectArgs, args.data());
    };
    // first..last: the records the run's calls name, in order.
    const auto run = [&](GuestAddr arguments, u32 first, u32 last) {
        const Target t = target();
        bind(deferred, t, cb);
        call(deferred, 19, {ib, kR16Uint, 0});
        for (u32 r = first; r <= last; ++r) {
            call(deferred, 39, {arguments, r * 20u});
        }
        const GuestAddr list = finish(deferred);
        EXPECT_EQ(translated(list).draws,
                  translating() ? last - first + 1 : 0u);
        call(immediate, 58, {list, 0});
        return t;
    };
    for (const u32 live : {0u, 1u, 2u, 5u, 7u}) {
        const GuestAddr arguments = arguments_with(live);
        expect_colour(run(arguments, 0, kRecords - 1), kGreen,
                      "the run that includes the live record");
    }
    // A run that stops before the live record, and one that starts after
    // it, draw nothing: no call read another call's record.
    const GuestAddr arguments = arguments_with(5);
    for (const u32 texel : texels(run(arguments, 0, 4))) {
        EXPECT_EQ(texel, 0u) << "a call before record 5 drew";
    }
    for (const u32 texel : texels(run(arguments, 6, 7))) {
        EXPECT_EQ(texel, 0u) << "a call after record 5 drew";
    }
}

// A run whose step changes (records 0, 1, then 5) and a call repeated at the
// run's last offset: each is still its own draw at its own offset.
TEST_P(DeferredTranslateTest, IndirectRunWithChangedStepReadsEachRecord) {
    const Target t = target();
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kGreen);
    const std::array<u16, 4> indices{0, 1, 2, 0};
    const GuestAddr ib = buffer(sizeof(indices), D3D11_USAGE_DEFAULT,
                                kBindIndex, 0, 0, indices.data());
    std::array<u32, 6 * 5> args{};
    args[5 * 5 + 0] = 3;  // only record 5 draws
    args[5 * 5 + 1] = 1;
    const GuestAddr arguments = buffer(sizeof(args), D3D11_USAGE_DEFAULT, 0, 0,
                                       kMiscDrawIndirectArgs, args.data());
    bind(deferred, t, cb);
    call(deferred, 19, {ib, kR16Uint, 0});
    call(deferred, 39, {arguments, 0});
    call(deferred, 39, {arguments, 20});
    call(deferred, 39, {arguments, 20});   // the same record again
    call(deferred, 39, {arguments, 100});  // a different step
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 4u : 0u);
    call(immediate, 58, {list, 0});
    expect_colour(t, kGreen, "the call at the changed step");
}

// D3D11.3 8.19: an index fetched past the end of the bound index buffer
// reads 0, so a primitive made only of such indices is degenerate and draws
// nothing. A GPU-driven renderer relies on it (AC Syndicate draws records
// whose StartIndexLocation belongs to a larger index buffer than the one
// bound). Metal reads whatever lies past the buffer; the draw must not.
TEST_P(DeferredTranslateTest, IndirectDrawPastTheIndexBufferDrawsNothing) {
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kGreen);
    const std::array<u16, 4> indices{0, 1, 2, 0};
    const GuestAddr ib = buffer(sizeof(indices), D3D11_USAGE_DEFAULT,
                                kBindIndex, 0, 0, indices.data());
    // Record 0 starts a million indices past the 4-index buffer, record 1
    // straddles its end (indices 2, 3 inside, the third past it: (2, 0, 0)
    // on Windows, degenerate), record 2 is in range.
    const std::array<u32, 15> args{3, 1, 1000000, 0, 0,
                                   3, 1, 2, 0, 0,
                                   3, 1, 0, 0, 0};
    const GuestAddr arguments = buffer(sizeof(args), D3D11_USAGE_DEFAULT, 0, 0,
                                       kMiscDrawIndirectArgs, args.data());
    const auto draw = [&](u32 record) {
        const Target t = target();
        bind(deferred, t, cb);
        call(deferred, 19, {ib, kR16Uint, 0});
        call(deferred, 39, {arguments, record * 20u});
        const GuestAddr list = finish(deferred);
        call(immediate, 58, {list, 0});
        return t;
    };
    for (const u32 texel : texels(draw(0))) {
        EXPECT_EQ(texel, 0u) << "indices past the index buffer drew";
    }
    for (const u32 texel : texels(draw(1))) {
        EXPECT_EQ(texel, 0u) << "a primitive straddling the end drew";
    }
    expect_colour(draw(2), kGreen, "the in-range record");
}

// A Dispatch recorded on a deferred context runs when its list executes
// (Learn, ExecuteCommandList), with the contents its buffers hold then: a
// Map(WRITE_DISCARD) of its constant buffer on the immediate context between
// FinishCommandList and ExecuteCommandList is what the dispatch reads, and
// nothing is written before the list executes. vtfb_cs_fill stores
// u0[i] = i * 3 + cb0[0].x.
TEST_P(DeferredTranslateTest, DispatchReadsItsConstantsAtExecute) {
    const GuestAddr cs = shader(18, vtfb_cs_fill, sizeof(vtfb_cs_fill));
    ASSERT_NE(cs, 0u);
    constexpr u32 kElements = 256;
    // D3D11_BUFFER_DESC: DEFAULT, UNORDERED_ACCESS, BUFFER_STRUCTURED, stride 4.
    const std::array<u32, 6> desc{kElements * 4, 0, kBindUnorderedAccess, 0,
                                  kMiscBufferStructured, 4};
    const GuestAddr out_buffer = out_slot();
    ASSERT_EQ(device_call(3, {put(desc), 0, out_buffer}), d3d11::S_OK);
    const GuestAddr target = read_ptr(out_buffer);
    // D3D11_UNORDERED_ACCESS_VIEW_DESC: UNKNOWN, BUFFER, elements [0, 256).
    const std::array<u32, 5> view{0, kUavDimensionBuffer, 0, kElements, 0};
    const GuestAddr out_view = out_slot();
    ASSERT_EQ(device_call(8, {target, put(view), out_view}), d3d11::S_OK);
    const GuestAddr uav = read_ptr(out_view);
    const std::array<u32, 6> staging_desc{kElements * 4, D3D11_USAGE_STAGING, 0,
                                          kCpuRead, 0, 0};
    const GuestAddr out_staging = out_slot();
    ASSERT_EQ(device_call(3, {put(staging_desc), 0, out_staging}), d3d11::S_OK);
    const GuestAddr staging = read_ptr(out_staging);
    const auto read_target = [&] {
        call(immediate, 47, {staging, target});  // CopyResource
        const GuestAddr mapped = put(std::array<u64, 2>{0, 0});
        EXPECT_EQ(call(immediate, 14, {staging, 0, kMapRead, 0, mapped}),
                  d3d11::S_OK);
        const GuestAddr data = read_ptr(mapped);
        std::vector<u32> words;
        for (u32 i = 0; data != 0 && i < kElements; ++i) {
            words.push_back(memory.read_u32(data + i * 4).value());
        }
        call(immediate, 15, {staging, 0});  // Unmap
        return words;
    };

    const GuestAddr cb = constant_buffer(D3D11_USAGE_DYNAMIC, kGreen);
    map_colour(immediate, cb, kGreen);
    call(deferred, 69, {cs, 0, 0});                    // CSSetShader
    call(deferred, 71, {0, 1, pointers({cb})});        // CSSetConstantBuffers
    call(deferred, 68, {0, 1, pointers({uav}), 0});    // CSSetUnorderedAccessViews
    call(deferred, 41, {kElements / 64, 1, 1});        // Dispatch
    const GuestAddr list = finish(deferred);
    ASSERT_NE(list, 0u);
    for (const u32 word : read_target()) {
        EXPECT_EQ(word, 0u) << "the list wrote before ExecuteCommandList";
    }
    map_colour(immediate, cb, kRed);
    call(immediate, 58, {list, 0});  // ExecuteCommandList(list, FALSE)
    const float red = kRed.r;
    u32 seed = 0;
    std::memcpy(&seed, &red, sizeof(seed));
    ASSERT_NE(seed, 0u);
    const auto words = read_target();
    ASSERT_EQ(words.size(), kElements);
    for (u32 i = 0; i < kElements; ++i) {
        ASSERT_EQ(words[i], i * 3 + seed) << "element " << i;
    }
}

// A command list owns repeated references independently of the application.
// Execute twice also checks the replay fallback after its first splice.
TEST_P(DeferredTranslateTest, RepeatedIndirectArgumentsOutliveApplicationRelease) {
    const Target t = target();
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kGreen);
    const std::array<u16, 4> indices{0, 1, 2, 0};
    const GuestAddr ib = buffer(sizeof(indices), D3D11_USAGE_DEFAULT,
                                kBindIndex, 0, 0, indices.data());
    const std::array<u32, 5> args{3, 1, 0, 0, 0};
    const GuestAddr arguments = buffer(sizeof(args), D3D11_USAGE_DEFAULT, 0, 0,
                                       kMiscDrawIndirectArgs, args.data());
    bind(deferred, t, cb);
    call(deferred, 19, {ib, kR16Uint, 0});
    for (int i = 0; i < 64; ++i) call(deferred, 39, {arguments, 0});
    const GuestAddr list = finish(deferred);
    set_arg(0, arguments);
    d3d11->impl_BufferMethod(marshaler, 2);
    EXPECT_EQ(cpu.gpr.rax, 0u);
    call(immediate, 58, {list, 0});
    expect_colour(t, kGreen, "first execution with released arguments");
    call(immediate, 58, {list, 0});
    expect_colour(t, kGreen, "replayed execution with released arguments");
}

// P3a: a pixel shader reading b5 binds it through a descriptor table. The
// list's draw is translated with the table's buffer slot a relocation: a
// Map(WRITE_DISCARD) of the buffer on the immediate context between
// FinishCommandList and ExecuteCommandList renames its storage, and the
// draw shades what the buffer holds when the list executes.
TEST_P(DeferredTranslateTest, TableDrawSeesDiscardBetweenFinishAndExecute) {
    const Target t = target();
    const auto blob = table_cb5_pixel_shader();
    const GuestAddr ps_b5 = shader(15, blob.data(), blob.size());
    ASSERT_NE(ps_b5, 0u);
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DYNAMIC, kRed);
    map_colour(immediate, cb, kRed);
    bind(deferred, t, cb);
    call(deferred, 9, {ps_b5, 0, 0});
    call(deferred, 16, {5, 1, pointers({cb})});  // PSSetConstantBuffers(5)
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    ASSERT_NE(list, 0u);
    EXPECT_EQ(translated(list).draws, translating() ? 1u : 0u)
        << "the descriptor-table draw was not translated";
    map_colour(immediate, cb, kGreen);
    call(immediate, 58, {list, 0});
    EXPECT_EQ(translated(list).spliced, translating());
    expect_colour(t, kGreen, "after ExecuteCommandList");
}

// Two descriptor-table draws over one table whose only buffer the list
// itself maps between them: both draws share the table as captured, but
// each resolves the storage of its own point in the list. A table whose
// published words were patched in place would show the second block in
// both targets.
TEST_P(DeferredTranslateTest, TableDrawsAroundAnInListDiscardEachSeeTheirBlock) {
    const Target first = target();
    const Target second = target();
    const auto blob = table_cb5_pixel_shader();
    const GuestAddr ps_b5 = shader(15, blob.data(), blob.size());
    ASSERT_NE(ps_b5, 0u);
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DYNAMIC, kRed);
    bind(deferred, first, cb);
    call(deferred, 9, {ps_b5, 0, 0});
    call(deferred, 16, {5, 1, pointers({cb})});
    map_colour(deferred, cb, kBlue);
    call(deferred, 13, {3, 0});
    call(deferred, 33, {1, pointers({second.rtv}), 0});
    map_colour(deferred, cb, kYellow);
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 2u : 0u);
    call(immediate, 58, {list, 0});
    expect_colour(first, kBlue, "first table draw");
    expect_colour(second, kYellow, "second table draw");
    // Executed again, the list replays: the same blocks.
    const std::array<float, 4> clear{0, 0, 0, 0};
    call(immediate, 50, {first.rtv, put(clear)});
    call(immediate, 50, {second.rtv, put(clear)});
    call(immediate, 58, {list, 0});
    expect_colour(first, kBlue, "first table draw, second execute");
    expect_colour(second, kYellow, "second table draw, second execute");
}

// A typed-buffer view at t9 (in the shader-resource table): the table slot
// holds the view's alias texture, which is rebuilt over the storage the
// buffer has when the list executes -- here renamed by a Map(WRITE_DISCARD)
// on the immediate context after FinishCommandList.
// Returning to an earlier binding may share immutable descriptor metadata;
// its dynamic buffer storage must still resolve after the intervening upload.
TEST_P(DeferredTranslateTest, AlternatingTableBindingsResolveEachUploadRange) {
    const Target a = target(), b = target(), c = target();
    const auto blob = table_cb5_pixel_shader();
    const GuestAddr ps_b5 = shader(15, blob.data(), blob.size());
    ASSERT_NE(ps_b5, 0u);
    const GuestAddr first = constant_buffer(D3D11_USAGE_DYNAMIC, kRed);
    const GuestAddr second = constant_buffer(D3D11_USAGE_DEFAULT, kGreen);
    map_colour(deferred, first, kRed);
    bind(deferred, a, first);
    call(deferred, 9, {ps_b5, 0, 0});
    call(deferred, 16, {5, 1, pointers({first})});
    call(deferred, 13, {3, 0});
    call(deferred, 33, {1, pointers({b.rtv}), 0});
    call(deferred, 16, {5, 1, pointers({second})});
    call(deferred, 13, {3, 0});
    map_colour(deferred, first, kBlue);
    call(deferred, 33, {1, pointers({c.rtv}), 0});
    call(deferred, 16, {5, 1, pointers({first})});
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 3u : 0u);
    call(immediate, 58, {list, 0});
    expect_colour(a, kRed, "first binding before upload");
    expect_colour(b, kGreen, "alternate binding");
    expect_colour(c, kBlue, "first binding after upload");
}

TEST_P(DeferredTranslateTest, TableTypedBufferViewSeesDiscardBeforeExecute) {
    const Target t = target();
    const auto blob = table_typed_t9_pixel_shader();
    const GuestAddr ps_t9 = shader(15, blob.data(), blob.size());
    ASSERT_NE(ps_t9, 0u);
    const std::array<float, 4> red{1, 0, 0, 1};
    const GuestAddr data =
        buffer(sizeof(red), D3D11_USAGE_DYNAMIC, kBindShaderResource,
               kCpuWrite, 0, red.data());
    // D3D11_SHADER_RESOURCE_VIEW_DESC: R32G32B32A32_FLOAT, BUFFER, element
    // 0, one element.
    const GuestAddr view =
        srv(data, std::array<u32, 4>{kRgba32Float, kSrvDimensionBuffer, 0, 1});
    ASSERT_NE(view, 0u);
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kRed);
    bind(deferred, t, cb);
    call(deferred, 9, {ps_t9, 0, 0});
    call(deferred, 8, {9, 1, pointers({view})});  // PSSetShaderResources(9)
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 1u : 0u);
    const std::array<float, 4> cyan{0, 1, 1, 1};
    map_write(immediate, data, cyan.data(), sizeof(cyan));
    call(immediate, 58, {list, 0});
    expect_colour(t, kCyan, "the view's contents at execute");
}

// ps_typed_buffer (pixel_uav_shaders.h) writes a RWBuffer<uint> at u2,
// bound by OMSetRenderTargetsAndUnorderedAccessViews: element 16 + p =
// 3p + 1 for pixel p = x + 4y, one InterlockedAdd of 1 on element 0 per
// pixel, and InterlockedMax(element 1, p). The immediate context rewrites
// element 0 after FinishCommandList: the list's atomics add to that value.
TEST_P(DeferredTranslateTest, PixelUavTypedBufferWritesExpectedWords) {
    constexpr u32 kWords = 48;
    constexpr u32 kSentinel = 0xDEADBEEFu;
    const Target t = target();
    const GuestAddr ps_uav = shader(15, pixel_uav_ps_typed_buffer,
                                    sizeof(pixel_uav_ps_typed_buffer));
    ASSERT_NE(ps_uav, 0u);
    std::array<u32, kWords> init{};
    init.fill(kSentinel);
    init[0] = 100;
    init[1] = 7;
    const GuestAddr words = buffer(sizeof(init), D3D11_USAGE_DEFAULT,
                                   kBindUnorderedAccess, 0, 0, init.data());
    // D3D11_UNORDERED_ACCESS_VIEW_DESC: R32_UINT, BUFFER, [0, kWords).
    const GuestAddr view = uav(
        words, std::array<u32, 5>{kR32Uint, kUavDimensionBuffer, 0, kWords, 0});
    ASSERT_NE(view, 0u);
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kRed);
    bind(deferred, t, cb);
    call(deferred, 9, {ps_uav, 0, 0});
    bind_uav(deferred, t, 2, view);
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 1u : 0u)
        << "the pixel-UAV draw was not translated";
    const std::array<u32, 1> two_hundred{200};
    const std::array<u32, 6> box{0, 0, 0, 4, 1, 1};
    call(immediate, 48, {words, 0, put(box), put(two_hundred), 0, 0});
    call(immediate, 58, {list, 0});
    EXPECT_EQ(translated(list).spliced, translating());
    const auto got = buffer_words(words, sizeof(init));
    ASSERT_EQ(got.size(), kWords);
    EXPECT_EQ(got[0], 200u + kSide * kSide) << "one add per pixel";
    EXPECT_EQ(got[1], kSide * kSide - 1) << "max of 7 and every pixel index";
    for (u32 i = 2; i < 16; ++i) EXPECT_EQ(got[i], kSentinel) << i;
    for (u32 p = 0; p < kSide * kSide; ++p) {
        EXPECT_EQ(got[16 + p], p * 3 + 1) << "pixel " << p;
    }
    for (u32 i = 32; i < kWords; ++i) EXPECT_EQ(got[i], kSentinel) << i;
}

// ps_typed_texture (pixel_uav_shaders.h) reads its pixel of the RWTexture2D
// at u1 and writes back x * 0.5 + (0.25, 0.5, 0.75, 1): every draw reads
// what the draw before it wrote (D3D11 orders UAV accesses between draws).
// Three translated draws and one replayed between them (a DrawIndexed
// through a DEFAULT index buffer): four steps, x_n = 2c + (x_0 - 2c) / 2^n.
// Executed again (replayed), four more.
//
// Not covered here, and not specific to command lists: two such draws into
// the same target on the immediate context also apply one step, not two
// (measured on this Mac; a Flush between them gives two). The encoder keeps
// them in one render encoder ordered only by a fragment -> fragment
// memoryBarrier (encode_draw_in_pass), which this GPU does not honour for a
// read of the texel the earlier draw wrote. The translated draws are encoded
// exactly as inline ones, so they share that defect.
TEST_P(DeferredTranslateTest, UavDrawsOrderAcrossTranslatedAndReplayedRuns) {
    const Target t = target();
    const GuestAddr ps_uav = shader(15, pixel_uav_ps_typed_texture,
                                    sizeof(pixel_uav_ps_typed_texture));
    ASSERT_NE(ps_uav, 0u);
    const std::array<float, 4> x0{0.5f, 0.25f, 1.0f, 1.0f};
    const GuestAddr image = float4_texture(kBindUnorderedAccess, x0);
    ASSERT_NE(image, 0u);
    // D3D11_UNORDERED_ACCESS_VIEW_DESC: R32G32B32A32_FLOAT, TEXTURE2D, mip 0.
    const GuestAddr view = uav(
        image, std::array<u32, 3>{kRgba32Float, kUavDimensionTexture2D, 0});
    ASSERT_NE(view, 0u);
    const std::array<u16, 4> indices{0, 1, 2, 0};
    const GuestAddr ib_default = buffer(sizeof(indices), D3D11_USAGE_DEFAULT,
                                        kBindIndex, 0, 0, indices.data());
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kRed);
    // Each draw renders into the other target: a pass of its own, so the
    // read of the previous draw's writes crosses an encoder boundary (see
    // the note on the test).
    const Target other = target();
    bind(deferred, t, cb);
    call(deferred, 9, {ps_uav, 0, 0});
    bind_uav(deferred, t, 1, view);
    call(deferred, 13, {3, 0});                     // translated
    bind_uav(deferred, other, 1, view);
    call(deferred, 13, {3, 0});                     // translated
    bind_uav(deferred, t, 1, view);
    call(deferred, 19, {ib_default, kR16Uint, 0});
    call(deferred, 12, {3, 0, 0});                  // replayed
    bind_uav(deferred, other, 1, view);
    call(deferred, 13, {3, 0});                     // translated
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 3u : 0u);
    const std::array<float, 4> c{0.25f, 0.5f, 0.75f, 1.0f};
    const auto expect_steps = [&](u32 steps, const char* what) {
        const auto texels = float4_texels(image);
        ASSERT_EQ(texels.size(), kSide * kSide) << what;
        const float scale = 1.0f / static_cast<float>(1u << steps);
        for (usize i = 0; i < texels.size(); ++i) {
            for (u32 k = 0; k < 4; ++k) {
                const float expected = 2 * c[k] + (x0[k] - 2 * c[k]) * scale;
                EXPECT_EQ(texels[i][k], expected)
                    << what << ": texel " << i << " component " << k;
            }
        }
    };
    call(immediate, 58, {list, 0});
    EXPECT_EQ(translated(list).spliced, translating());
    expect_steps(4, "first execute");
    call(immediate, 58, {list, 0});
    expect_steps(8, "second execute");
}

// uav_counter_ps_main (uav_counter_shaders.h) appends its pixel index
// through the hidden counter of the structured UAV at u1
// (imm_atomic_alloc). The list's OMSetRenderTargetsAndUnorderedAccessViews
// sets the counter to 2 (pUAVInitialCounts), so the sixteen pixels fill
// elements 2..17 in some order and the counter ends at 18; the other
// elements keep their initial contents. Executed twice, the same.
TEST_P(DeferredTranslateTest, UavCounterDrawAppendsAfterInitialCount) {
    constexpr u32 kElements = 20;
    constexpr u32 kSentinel = 0xDEADBEEFu;
    const Target t = target();
    const GuestAddr ps_append =
        shader(15, uav_counter_ps_main, sizeof(uav_counter_ps_main));
    ASSERT_NE(ps_append, 0u);
    std::array<u32, kElements> init{};
    init.fill(kSentinel);
    const std::array<u32, 6> desc{sizeof(init), D3D11_USAGE_DEFAULT,
                                  kBindUnorderedAccess, 0,
                                  kMiscBufferStructured, 4};
    const GuestAddr elements_out = out_slot();
    ASSERT_EQ(device_call(3, {put(desc),
                              subresource(init.data(), sizeof(init), 0),
                              elements_out}),
              d3d11::S_OK);
    const GuestAddr elements = read_ptr(elements_out);
    // UNKNOWN, BUFFER, [0, kElements), D3D11_BUFFER_UAV_FLAG_COUNTER.
    const GuestAddr view = uav(
        elements, std::array<u32, 5>{0, kUavDimensionBuffer, 0, kElements,
                                     kUavFlagCounter});
    ASSERT_NE(view, 0u);
    const GuestAddr count = buffer(16, D3D11_USAGE_DEFAULT, 0, 0, 0, nullptr);
    const GuestAddr cb = constant_buffer(D3D11_USAGE_DEFAULT, kRed);
    bind(deferred, t, cb);
    call(deferred, 9, {ps_append, 0, 0});
    bind_uav(deferred, t, 1, view, put(std::array<u32, 1>{2}));
    call(deferred, 13, {3, 0});
    const GuestAddr list = finish(deferred);
    EXPECT_EQ(translated(list).draws, translating() ? 1u : 0u)
        << "the UAV-counter draw was not translated";
    for (int execute = 0; execute < 2; ++execute) {
        call(immediate, 58, {list, 0});
        call(immediate, 49, {count, 0, view});  // CopyStructureCount
        const auto counted = buffer_words(count, 16);
        ASSERT_EQ(counted.size(), 4u);
        EXPECT_EQ(counted[0], 18u) << "execute " << execute;
        const auto got = buffer_words(elements, sizeof(init));
        ASSERT_EQ(got.size(), kElements);
        EXPECT_EQ(got[0], kSentinel) << "execute " << execute;
        EXPECT_EQ(got[1], kSentinel) << "execute " << execute;
        std::vector<u32> appended(got.begin() + 2, got.begin() + 18);
        std::sort(appended.begin(), appended.end());
        for (u32 p = 0; p < kSide * kSide; ++p) {
            EXPECT_EQ(appended[p], p) << "execute " << execute;
        }
        EXPECT_EQ(got[18], kSentinel) << "execute " << execute;
        EXPECT_EQ(got[19], kSentinel) << "execute " << execute;
    }
    EXPECT_EQ(translated(list).spliced, translating());
}

INSTANTIATE_TEST_SUITE_P(Bitness, DeferredTranslateTest,
                         ::testing::Values(true, false),
                         [](const ::testing::TestParamInfo<bool>& info) {
                             return info.param ? "x64" : "x86";
                         });

}  // namespace
}  // namespace vitreo::winapi::d3d11_test
