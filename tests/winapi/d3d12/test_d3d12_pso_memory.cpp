// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_d3d12_pso_memory.cpp
/// @brief What a pipeline state costs in host memory while nothing draws it.
///
/// An engine that precaches its pipelines creates tens of thousands over a
/// few thousand shaders and keeps them all; most are never drawn. A pipeline
/// whose shaders, root signature and input layout other pipelines already use
/// adds its own description and nothing else.
///
/// VITREO_PSO_MEMORY_PIPELINES sets how many pipelines the measured round
/// creates (600 without it). VITREO_PSO_MEMORY_CENSUS names a file prefix:
/// `heap` writes its class table there after the measured round.

#include "../../tools/d3d12_pso_replay_core.hpp"
#include "d3d12_sm5_tokens.hpp"
#if __has_include("graphics/common/background_work.hpp")
#include "graphics/common/background_work.hpp"
#define VITREO_BACKGROUND_WORK 1
#endif
#include "graphics/shaders/translation_cache.hpp"
#include "winapi/graphics/d3d12/d3d12_root_signature.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"

#include <gtest/gtest.h>

#include <mach/mach.h>
#include <malloc/malloc.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

namespace vitreo::winapi {
namespace {

using namespace d3d12;
using pso_replay::Frame;
using pso_replay::Harness;

struct SignatureElement {
    const char* name;
    u32 index;
    u32 system_value;
    u32 component_type;  ///< 1 uint, 2 int, 3 float
    u32 reg;
    u32 mask;
};

/// An ISGN / OSGN chunk body.
std::vector<u8> signature(const std::vector<SignatureElement>& elements) {
    std::vector<u8> out, names;
    const auto put = [&](u32 v) {
        const auto* p = reinterpret_cast<const u8*>(&v);
        out.insert(out.end(), p, p + 4);
    };
    put(static_cast<u32>(elements.size()));
    put(8);
    const u32 names_at = 8u + 24u * static_cast<u32>(elements.size());
    for (const SignatureElement& e : elements) {
        put(names_at + static_cast<u32>(names.size()));
        put(e.index);
        put(e.system_value);
        put(e.component_type);
        put(e.reg);
        put(e.mask | (e.mask << 8));
        for (const char* c = e.name; *c != 0; ++c) names.push_back(static_cast<u8>(*c));
        names.push_back(0);
    }
    while (names.size() % 4 != 0) names.push_back(0xAB);
    out.insert(out.end(), names.begin(), names.end());
    return out;
}

std::vector<u8> container(const std::vector<SignatureElement>& inputs,
                          const std::vector<SignatureElement>& outputs,
                          const std::vector<u32>& tokens) {
    sm5::Chunk code;
    code.fourcc = sm5::kFourccShex;
    code.data.resize(tokens.size() * 4);
    std::memcpy(code.data.data(), tokens.data(), code.data.size());
    return sm5::make_container({{0x4E475349u, signature(inputs)},
                                {0x4E47534Fu, signature(outputs)},
                                std::move(code)});
}

/// @p count dependent `mad r0.x, r0.x, l(a), l(b)` with constants from @p seed.
void mads(sm5::Program& p, u32 seed, u32 count) {
    using namespace sm5;
    std::mt19937 rng(seed);
    for (u32 k = 0; k < count; ++k) {
        p.op(kMad, {dst(kTemp, 0, 0x1), sel(kTemp, 0, 0),
                    imm(1.0f + static_cast<float>(rng() % 1000u) * 1e-6f),
                    imm(static_cast<float>(rng() % 1000u) * 1e-4f)});
    }
}

/// A material's vertex shader: five attributes, three constant buffers, a
/// structured buffer, @p steps of arithmetic, five interpolators and, with
/// @p cull, a cull distance.
std::vector<u8> vertex_shader(u32 seed, u32 steps, bool cull) {
    using namespace sm5;
    Program p(kVs50);
    p.global_flags_refactoring_allowed();
    for (u32 c = 0; c < 3; ++c) p.dcl_constant_buffer(c, 8);
    p.dcl_structured(0, 16);
    for (u32 i = 0; i < 5; ++i) p.dcl_input(i, 0xF);
    p.dcl_output_position(0);
    for (u32 o = 1; o < 6; ++o) p.dcl_output(o, 0xF);
    if (cull) p.raw({opcode(kDclOutputSiv, 4), 0x00102012u, 6u, 3u});
    p.dcl_temps(2);
    p.op(kLdStructured, {dst(kTemp, 1, 0x1), immu(0), immu(0), src(kResource, 0, kXxxx)});
    p.op(kMad, {dst(kTemp, 0, 0x1), sel(kTemp, 1, 0), cbc(1, 0, 0), cbc(2, 0, 0)});
    mads(p, seed, steps);
    p.op(kMad, {dst(kOutput, 0, 0xF), src(kInput, 0, kXyzw), cb(0, 0, kXyzw), cb(0, 1, kXyzw)});
    for (u32 o = 1; o < 5; ++o) p.op(kMov, {dst(kOutput, o, 0xF), src(kInput, o, kXyzw)});
    p.op(kMov, {dst(kOutput, 5, 0xF), src(kTemp, 0, kXxxx)});
    if (cull) p.op(kMov, {dst(kOutput, 6, 0x1), sel(kInput, 1, 0)});
    p.ret();
    std::vector<SignatureElement> inputs, outputs{{"SV_Position", 0, 1, 3, 0, 0xF}};
    for (u32 i = 0; i < 5; ++i) inputs.push_back({"ATTRIBUTE", i, 0, 3, i, 0xF});
    for (u32 o = 1; o < 6; ++o) outputs.push_back({"TEXCOORD", o - 1, 0, 3, o, 0xF});
    if (cull) outputs.push_back({"SV_CullDistance", 0, 3, 3, 6, 0x1});
    return container(inputs, outputs, p.finish());
}

/// A material's pixel shader: four constant buffers, twelve textures, six
/// samplers, @p steps of arithmetic, two targets.
std::vector<u8> pixel_shader(u32 seed, u32 steps) {
    using namespace sm5;
    Program p(kPs50);
    p.global_flags_refactoring_allowed();
    for (u32 c = 0; c < 4; ++c) p.dcl_constant_buffer(c, 8);
    for (u32 s = 0; s < 6; ++s) p.dcl_sampler(s);
    for (u32 t = 0; t < 12; ++t) p.dcl_texture2d(t);
    for (u32 i = 1; i < 6; ++i) p.dcl_input_ps(i, 0xF, kInterpolationLinear);
    for (u32 o = 0; o < 2; ++o) p.dcl_output(o, 0xF);
    p.dcl_temps(2);
    p.op(kMov, {dst(kTemp, 0, 0x1), sel(kInput, 5, 0)});
    for (u32 t = 0; t < 12; ++t) {
        p.sample(dst(kTemp, 1, 0xF), src(kInput, 1 + t % 4, swizzle(0, 1, 0, 0)), t, t % 6);
        p.op(kMad, {dst(kTemp, 0, 0x1), sel(kTemp, 1, 0), cbc(t % 4, t % 8, 0),
                    sel(kTemp, 0, 0)});
    }
    mads(p, seed, steps);
    for (u32 o = 0; o < 2; ++o) p.op(kMov, {dst(kOutput, o, 0xF), src(kTemp, 0, kXxxx)});
    p.ret();
    std::vector<SignatureElement> inputs{{"SV_Position", 0, 1, 3, 0, 0x0}};
    for (u32 i = 1; i < 6; ++i) inputs.push_back({"TEXCOORD", i - 1, 0, 3, i, 0xF});
    return container(inputs, {{"SV_Target", 0, 0, 3, 0, 0xF}, {"SV_Target", 1, 0, 3, 1, 0xF}},
                     p.finish());
}

/// A pass's compute shader: one constant buffer, four textures, a raw UAV.
std::vector<u8> compute_shader(u32 seed, u32 steps) {
    using namespace sm5;
    Program p(kCs50);
    p.global_flags_refactoring_allowed();
    p.dcl_constant_buffer(0, 8);
    for (u32 t = 0; t < 4; ++t) p.dcl_texture2d(t);
    p.dcl_uav_raw(0);
    p.dcl_temps(2);
    p.raw({0x0400009Bu, 8u, 8u, 1u});  // dcl_thread_group 8, 8, 1
    p.op(kMov, {dst(kTemp, 0, 0x1), cbc(0, 0, 0)});
    for (u32 t = 0; t < 4; ++t) {
        p.op(kLd, {dst(kTemp, 1, 0xF), imm4(0, 0, 0, 0), src(kResource, t, kXyzw)});
        p.op(kMad, {dst(kTemp, 0, 0x1), sel(kTemp, 1, 0), cbc(0, t, 1), sel(kTemp, 0, 0)});
    }
    mads(p, seed, steps);
    p.raw({0x070000A6u, 0x0011E012u, 0u, 0x00004001u, 0u, 0x0010000Au, 0u});  // store_raw
    p.ret();
    return container({}, {}, p.finish());
}

/// Bytes and blocks in use over every malloc zone, and the footprint.
struct Heap {
    i64 bytes{0};
    i64 blocks{0};
    i64 footprint{0};
};

Heap heap_now() {
    malloc_zone_pressure_relief(nullptr, 0);
    malloc_statistics_t stats{};
    malloc_zone_statistics(nullptr, &stats);
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    (void)task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count);
    return {static_cast<i64>(stats.size_in_use), static_cast<i64>(stats.blocks_in_use),
            static_cast<i64>(info.phys_footprint)};
}

class D3D12PsoMemoryTest : public ::testing::Test {
protected:
    static constexpr u32 kShadersPerStage = 24;
    static constexpr u32 kSteps = 300;

    void SetUp() override {
        if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
        std::string error;
        replayer = std::make_unique<pso_replay::Replayer>(error);
        if (!d3d12_enabled()) GTEST_SKIP() << "the D3D12 gate is off";
        ASSERT_TRUE(error.empty()) << error;
        h = replayer->h.get();
        f = h->frame(0);
        for (u32 k = 0; k < 4; ++k) roots.push_back(root(k));
    }

    /// A graphics root signature in an engine's shape: a texture, sampler,
    /// constant and UAV table for each stage; @p extra varies the counts.
    GuestAddr root(u32 extra) {
        RootSignatureDesc rs;
        rs.flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        const auto table = [&](u32 type, u32 count, u32 visibility) {
            RootParameter p;
            p.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.shader_visibility = visibility;
            RootDescriptorRange r;
            r.range_type = type;
            r.num_descriptors = count;
            p.ranges.push_back(r);
            rs.parameters.push_back(p);
        };
        for (const u32 visibility : {D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_PIXEL}) {
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 16 + extra, visibility);
            table(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 8, visibility);
            table(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 6, visibility);
        }
        table(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, D3D12_SHADER_VISIBILITY_PIXEL);
        return make_root(rs);
    }

    GuestAddr compute_root() {
        RootSignatureDesc rs;
        for (const auto& [type, count] :
             {std::pair{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 16u},
              std::pair{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 6u},
              std::pair{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 8u}}) {
            RootParameter p;
            p.parameter_type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            RootDescriptorRange r;
            r.range_type = type;
            r.num_descriptors = count;
            p.ranges.push_back(r);
            rs.parameters.push_back(p);
        }
        return make_root(rs);
    }

    GuestAddr make_root(const RootSignatureDesc& rs) {
        std::vector<u8> blob;
        std::string error;
        EXPECT_EQ(serialize_root_signature(rs, ROOT_SIGNATURE_VERSION_1_0, blob, error), S_OK)
            << error;
        const GuestAddr at = f.base + 0x30000;
        (void)h->memory.write_bytes(at, blob.data(), blob.size());
        const GuestAddr made = h->made(
            f, h->com(f, h->device, DeviceSlot::CreateRootSignature,
                      {0, at, blob.size(), h->iid(f, IID_ID3D12ROOTSIGNATURE), f.out()}));
        EXPECT_NE(made, 0u);
        return made;
    }

    /// The graphics pipeline of @p vs, @p ps and state @p variant.
    GuestAddr graphics(const std::vector<u8>& vs, const std::vector<u8>& ps, GuestAddr root,
                       u32 variant) {
        static constexpr u32 kFormats[] = {
            DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT,
            DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R11G11B10_FLOAT};
        auto& memory = h->memory;
        const GuestAddr vs_at = f.base + 0x2000, ps_at = f.base + 0x12000;
        const GuestAddr elements = f.base + 0xC00, name = f.base + 0xF00, d = f.base + 0x400;
        (void)memory.write_bytes(vs_at, vs.data(), vs.size());
        (void)memory.write_bytes(ps_at, ps.data(), ps.size());
        (void)memory.write_bytes(name, reinterpret_cast<const u8*>("ATTRIBUTE"), 10);
        const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[true];
        const std::vector<u8> zero(0x800, 0);
        (void)memory.write_bytes(elements, zero.data(), il.size * 5u);
        for (u32 i = 0; i < 5; ++i) {
            const GuestAddr e = elements + il.size * i;
            (void)memory.write_u64(e + il.SemanticName, name);
            (void)memory.write_u32(e + il.SemanticIndex, i);
            (void)memory.write_u32(e + il.Format, DXGI_FORMAT_R32G32B32A32_FLOAT);
            (void)memory.write_u32(e + il.InputSlot, i);
        }
        const auto& gl = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[true];
        const auto& blend = layout::D3D12_RENDER_TARGET_BLEND_DESC[true];
        (void)memory.write_bytes(d, zero.data(), gl.size);
        (void)memory.write_u64(d + gl.pRootSignature, root);
        (void)memory.write_u64(d + gl.VS_pShaderBytecode, vs_at);
        (void)memory.write_u64(d + gl.VS_BytecodeLength, vs.size());
        (void)memory.write_u64(d + gl.PS_pShaderBytecode, ps_at);
        (void)memory.write_u64(d + gl.PS_BytecodeLength, ps.size());
        const GuestAddr rt0 = d + gl.BlendState_RenderTarget;
        const bool blended = (variant & 4u) != 0;
        (void)memory.write_u32(rt0 + blend.BlendEnable, blended ? 1u : 0u);
        (void)memory.write_u32(rt0 + blend.SrcBlend,
                               blended ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_ONE);
        (void)memory.write_u32(rt0 + blend.DestBlend,
                               blended ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ZERO);
        (void)memory.write_u32(rt0 + blend.BlendOp, D3D12_BLEND_OP_ADD);
        (void)memory.write_u32(rt0 + blend.SrcBlendAlpha, D3D12_BLEND_ONE);
        (void)memory.write_u32(rt0 + blend.DestBlendAlpha, D3D12_BLEND_ZERO);
        (void)memory.write_u32(rt0 + blend.BlendOpAlpha, D3D12_BLEND_OP_ADD);
        (void)memory.write_u32(rt0 + blend.RenderTargetWriteMask, D3D12_COLOR_WRITE_ENABLE_ALL);
        (void)memory.write_u32(d + gl.SampleMask, 0xFFFFFFFFu);
        (void)memory.write_u32(d + gl.RasterizerState_FillMode, D3D12_FILL_MODE_SOLID);
        (void)memory.write_u32(d + gl.RasterizerState_CullMode,
                               D3D12_CULL_MODE_NONE + (variant >> 3) % 3u);
        (void)memory.write_u32(d + gl.RasterizerState_DepthClipEnable, 1);
        (void)memory.write_u32(d + gl.RasterizerState_DepthBias, variant >> 5);
        (void)memory.write_u64(d + gl.InputLayout_pInputElementDescs, elements);
        (void)memory.write_u32(d + gl.InputLayout_NumElements, 5);
        (void)memory.write_u32(d + gl.PrimitiveTopologyType,
                               D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        (void)memory.write_u32(d + gl.NumRenderTargets, 2);
        (void)memory.write_u32(d + gl.RTVFormats, kFormats[variant % 4u]);
        (void)memory.write_u32(d + gl.RTVFormats + 4, DXGI_FORMAT_R8G8B8A8_UNORM);
        (void)memory.write_u32(d + gl.SampleDesc_Count, 1);
        return h->made(f, h->com(f, h->device, DeviceSlot::CreateGraphicsPipelineState,
                                 {d, h->iid(f, IID_ID3D12PIPELINESTATE), f.out()}));
    }

    GuestAddr compute(const std::vector<u8>& cs, GuestAddr root) {
        const GuestAddr cs_at = f.base + 0x2000, d = f.base + 0x400;
        const auto& cl = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[true];
        (void)h->memory.write_bytes(cs_at, cs.data(), cs.size());
        const std::vector<u8> zero(cl.size, 0);
        (void)h->memory.write_bytes(d, zero.data(), zero.size());
        (void)h->memory.write_u64(d + cl.pRootSignature, root);
        (void)h->memory.write_u64(d + cl.CS_pShaderBytecode, cs_at);
        (void)h->memory.write_u64(d + cl.CS_BytecodeLength, cs.size());
        return h->made(f, h->com(f, h->device, DeviceSlot::CreateComputePipelineState,
                                 {d, h->iid(f, IID_ID3D12PIPELINESTATE), f.out()}));
    }

    /// Every pipeline's Metal compile has run, as some minutes after creation.
    void finish_builds(const std::vector<GuestAddr>& pipelines) {
        Frontend& frontend = h->manager->frontend();
        for (const GuestAddr address : pipelines) {
            FrontendLock lock(frontend);
            PipelineState* pso = frontend.find<PipelineState>(address, Kind::PipelineState);
            ASSERT_NE(pso, nullptr);
            frontend.ensure_backend_built(*pso);
        }
        finish_background();
    }

    static void finish_background() {
#ifdef VITREO_BACKGROUND_WORK
        ::vitreo::graphics::finish_background_work();
#endif
    }

    /// The cost of each pipeline @p make creates past the first round of
    /// them, which brings the shaders in.
    template <typename Make>
    Heap marginal(const char* name, u32 warm, u32 count, Make make,
                  void (*first_use)(Frontend&, PipelineState&) = nullptr) {
        std::vector<GuestAddr> made;
        made.reserve(warm + count);
        for (u32 i = 0; i < warm; ++i) made.push_back(make(i));
        for (const GuestAddr pso : made) EXPECT_NE(pso, 0u);
        finish_builds(made);
        const Heap before = heap_now();
        const auto start = std::chrono::steady_clock::now();
        for (u32 i = 0; i < count; ++i) made.push_back(make(warm + i));
        const double us = std::chrono::duration<double, std::micro>(
                              std::chrono::steady_clock::now() - start).count() / count;
        for (const GuestAddr pso : made) EXPECT_NE(pso, 0u);
        finish_builds(made);
        const Heap after = heap_now();
        const Heap each{(after.bytes - before.bytes) / count,
                        (after.blocks - before.blocks) / count,
                        (after.footprint - before.footprint) / count};
        std::fprintf(stderr,
                     "[pso-memory] %-34s %6u pipelines: %7lld bytes %5lld blocks each, footprint "
                     "%7lld, %.0f us a creation; first %u: %lld KB in %lld blocks in use before\n",
                     name, count, static_cast<long long>(each.bytes),
                     static_cast<long long>(each.blocks), static_cast<long long>(each.footprint),
                     us, warm, static_cast<long long>(before.bytes / 1024),
                     static_cast<long long>(before.blocks));
        if (const char* census = std::getenv("VITREO_PSO_MEMORY_CENSUS")) {
            const std::string command = "/usr/bin/heap -s " + std::to_string(::getpid()) + " > '" +
                                        census + "-" + name + ".txt' 2>&1";
            (void)std::system(command.c_str());
        }
        if (first_use != nullptr) {
            // The oldest ones: their Metal functions have left the caches.
            Frontend& frontend = h->manager->frontend();
            FrontendLock lock(frontend);
            double worst = 0, total = 0;
            const u32 uses = std::min<u32>(100u, static_cast<u32>(made.size()));
            const Heap unused = heap_now();
            for (u32 i = 0; i < uses; ++i) {
                PipelineState* pso = frontend.find<PipelineState>(made[i], Kind::PipelineState);
                const auto begin = std::chrono::steady_clock::now();
                first_use(frontend, *pso);
                const double ms = std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - begin).count();
                total += ms;
                worst = std::max(worst, ms);
            }
            const Heap used = heap_now();
            std::fprintf(stderr,
                         "[pso-memory] %-34s first use: %.2f ms, at most %.2f ms; then %lld bytes "
                         "in %lld blocks more each, footprint %lld\n",
                         name, total / uses, worst,
                         static_cast<long long>((used.bytes - unused.bytes) / uses),
                         static_cast<long long>((used.blocks - unused.blocks) / uses),
                         static_cast<long long>((used.footprint - unused.footprint) / uses));
        }
        for (const GuestAddr pso : made) (void)h->com(f, pso, DeviceSlot::Release, {});
        const Heap released = heap_now();
        std::fprintf(stderr, "[pso-memory] %-34s after release: %lld KB in %lld blocks\n", name,
                     static_cast<long long>(released.bytes / 1024),
                     static_cast<long long>(released.blocks));
        return each;
    }

    static u32 pipelines() {
        const char* text = std::getenv("VITREO_PSO_MEMORY_PIPELINES");
        return text != nullptr ? static_cast<u32>(std::max(1, std::atoi(text))) : 600u;
    }

    /// Distinct for each run, so Metal's own caches do not answer.
    const u32 seed{static_cast<u32>(std::random_device{}())};
    std::unique_ptr<pso_replay::Replayer> replayer;
    Harness* h{nullptr};
    Frame f;
    std::vector<GuestAddr> roots;
};

/// What an ordinary pipeline draws with.
void use_pipeline(Frontend& frontend, PipelineState& pso) {
    std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> strides{};
    strides.fill(16);
    EXPECT_NE(frontend.pipeline_variant(pso, strides), nullptr);
}

TEST_F(D3D12PsoMemoryTest, AFurtherGraphicsPipelineCostsItsDescription) {
    std::vector<std::vector<u8>> vs, ps;
    for (u32 i = 0; i < kShadersPerStage; ++i) {
        vs.push_back(vertex_shader(seed + i, kSteps, false));
        ps.push_back(pixel_shader(seed + i, kSteps));
    }
    const Heap each = marginal(
        "graphics", 600, pipelines(),
        [&](u32 i) {
            const u32 s = i % kShadersPerStage;
            return graphics(vs[s], ps[s], roots[s % 4], i / kShadersPerStage);
        },
        use_pipeline);
    // It names its shaders and holds its own state; what the shaders cost is
    // theirs (AnotherShaderCostsItsPackedTranslation).
    EXPECT_LT(each.bytes, 5 * 1024);
    EXPECT_LE(each.blocks, 9);
}

/// What a one-instance triangle list of a cull-distance pipeline draws with.
void use_cull_index_pipeline(Frontend& frontend, PipelineState& pso) {
    ASSERT_TRUE(pso.vertex_cull.active);
    // Only the first few that a program creates on their own keep it unused.
    EXPECT_TRUE(pso.keep_draw_pipelines || pso.vertex_cull.index_pipeline == nullptr)
        << "kept before any draw";
    if (switches::d3d12::use_cull_index(false)) {
        EXPECT_NE(frontend.cull_index_variant(pso), nullptr);
    }
}

TEST_F(D3D12PsoMemoryTest, AFurtherCullDistancePipelineCostsItsDescription) {
    std::vector<std::vector<u8>> vs, ps;
    for (u32 i = 0; i < kShadersPerStage; ++i) {
        vs.push_back(vertex_shader(seed + i, kSteps, true));
        ps.push_back(pixel_shader(seed + i, kSteps));
    }
    const Heap each = marginal(
        "cull-distance", 600, pipelines(),
        [&](u32 i) {
            const u32 s = i % kShadersPerStage;
            return graphics(vs[s], ps[s], roots[s % 4], i / kShadersPerStage);
        },
        use_cull_index_pipeline);
    // It names its shaders and holds its own state; what the shaders cost is
    // theirs (AnotherShaderCostsItsPackedTranslation).
    EXPECT_LT(each.bytes, 5 * 1024);
    EXPECT_LE(each.blocks, 9);
}

TEST_F(D3D12PsoMemoryTest, AFurtherComputePipelineCostsItsDescription) {
    std::vector<std::vector<u8>> cs;
    for (u32 i = 0; i < kShadersPerStage; ++i) cs.push_back(compute_shader(seed + i, kSteps));
    const GuestAddr root = compute_root();
    (void)marginal("compute", 600, pipelines(),
                   [&](u32 i) { return compute(cs[i % kShadersPerStage], root); });
}

/// What the creating thread spends on a pipeline whose shaders are new, and
/// on one whose translations an earlier start of the program stored.
TEST_F(D3D12PsoMemoryTest, CreationTimeOfNewAndOfStoredShaders) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
                          ("vitreo-pso-creation-" + std::to_string(::getpid()));
    auto& cache = ::vitreo::graphics::TranslationCache::instance();
    cache.reset_for_test(root.string());
    const u32 count = std::max(24u, pipelines() / 6), steps = 4 * kSteps;
    const std::vector<u8> vs = vertex_shader(seed, steps, false);
    std::vector<std::vector<u8>> ps;
    for (u32 i = 0; i < count; ++i) ps.push_back(pixel_shader(seed + 20000 + i, steps));
    std::string first_text;
    for (const char* round : {"new", "stored"}) {
        std::vector<GuestAddr> made;
        std::vector<double> wall;
        const u64 cpu = ::clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        for (u32 i = 0; i < count; ++i) {
            const auto begin = std::chrono::steady_clock::now();
            made.push_back(graphics(vs, ps[i], roots[0], 0));
            wall.push_back(std::chrono::duration<double, std::micro>(
                               std::chrono::steady_clock::now() - begin).count());
        }
        const double each =
            static_cast<double>(::clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - cpu) / 1e3 / count;
        for (const GuestAddr pso : made) ASSERT_NE(pso, 0u);
        finish_builds(made);
        std::sort(wall.begin(), wall.end());
        std::string text;
        {
            Frontend& frontend = h->manager->frontend();
            FrontendLock lock(frontend);
            text = frontend.find<PipelineState>(made[count - 1], Kind::PipelineState)->ps->msl.str();
        }
        const auto usage = ::vitreo::graphics::packed_usage();
        std::fprintf(stderr,
                     "[pso-creation] %-6s shaders: %u pipelines, %.0f us of the thread's CPU each, "
                     "%.0f us median, %.0f us at most; a text of %zu bytes, %llu KB kept\n",
                     round, count, each, wall[count / 2], wall.back(),
                     static_cast<size_t>(text.size()),
                     static_cast<unsigned long long>((usage.memory_bytes + usage.file_bytes) / 1024));
        // The stored translation is the one that was made.
        if (first_text.empty()) first_text = text;
        EXPECT_EQ(text, first_text);
        for (const GuestAddr pso : made) (void)h->com(f, pso, DeviceSlot::Release, {});
    }
    cache.reset_for_test("");
    fs::remove_all(root);
}

/// Pipelines that each bring a pixel shader of their own.
TEST_F(D3D12PsoMemoryTest, AnotherShaderCostsItsPackedTranslation) {
    const std::vector<u8> vs = vertex_shader(seed, kSteps, false);
    (void)marginal("distinct-pixel-shaders", 24, pipelines() / 3, [&](u32 i) {
        return graphics(vs, pixel_shader(seed + 1000 + i, kSteps), roots[0], 0);
    });
}

/// Past the store's memory limit a further shader's text and bytecode are in
/// its file, and a draw still forms the pipeline from them.
TEST_F(D3D12PsoMemoryTest, AnotherShaderPastTheMemoryLimitCostsItsTables) {
    const std::vector<u8> vs = vertex_shader(seed, kSteps, false);
    const u64 limit = ::vitreo::graphics::set_packed_memory_limit_for_test(0);
    const auto before = ::vitreo::graphics::packed_usage();
    (void)marginal(
        "distinct-pixel-shaders-in-file", 24, pipelines() / 3,
        [&](u32 i) { return graphics(vs, pixel_shader(seed + 9000 + i, kSteps), roots[0], 0); },
        use_pipeline);
    const auto after = ::vitreo::graphics::packed_usage();
    EXPECT_GT(after.file_size, before.file_size);
    EXPECT_EQ(after.memory_bytes, before.memory_bytes);
    (void)::vitreo::graphics::set_packed_memory_limit_for_test(limit);
}

TEST_F(D3D12PsoMemoryTest, AnotherCullDistanceShaderKeepsNoMetalPipeline) {
    const std::vector<u8> ps = pixel_shader(seed, kSteps);
    (void)marginal(
        "distinct-cull-vertex-shaders", 24, pipelines() / 3,
        [&](u32 i) { return graphics(vertex_shader(seed + 1000 + i, kSteps, true), ps, roots[0], 0); },
        use_cull_index_pipeline);
}

/// The pipelines made from the same bytecode, root signature and options hold
/// one record of each stage; another option that changes the translation is
/// another record.
TEST_F(D3D12PsoMemoryTest, PipelinesOfOneShaderShareItsRecord) {
    const std::vector<u8> vs = vertex_shader(seed, 20, false);
    const std::vector<u8> ps = pixel_shader(seed, 20);
    const GuestAddr a = graphics(vs, ps, roots[0], 0), b = graphics(vs, ps, roots[0], 1),
                    other_root = graphics(vs, ps, roots[1], 0);
    ASSERT_TRUE(a != 0 && b != 0 && other_root != 0);
    finish_builds({a, b, other_root});
    Frontend& frontend = h->manager->frontend();
    std::string text;
    {
        FrontendLock lock(frontend);
        const auto* pa = frontend.find<PipelineState>(a, Kind::PipelineState);
        const auto* pb = frontend.find<PipelineState>(b, Kind::PipelineState);
        const auto* po = frontend.find<PipelineState>(other_root, Kind::PipelineState);
        EXPECT_EQ(&*pa->vs, &*pb->vs);
        EXPECT_EQ(&*pa->ps, &*pb->ps);
        EXPECT_NE(&*pa->vs, &*po->vs);
        EXPECT_FALSE(pa->cs->present);
        // One input layout, whatever the root signature.
        ASSERT_FALSE(pa->graphics.input_layout.empty());
        EXPECT_EQ(&*pa->graphics.input_layout.begin(), &*po->graphics.input_layout.begin());
        EXPECT_EQ(pa->vs->bytecode.size(), vs.size());
        const std::vector<u8> kept = pa->vs->bytecode;
        EXPECT_EQ(kept, vs);
        text = pb->vs->msl.str();
    }
    // The record outlives the pipeline that brought it in.
    (void)h->com(f, a, DeviceSlot::Release, {});
    {
        FrontendLock lock(frontend);
        const auto* pb = frontend.find<PipelineState>(b, Kind::PipelineState);
        ASSERT_NE(pb, nullptr);
        EXPECT_EQ(pb->vs->msl.str(), text);
        EXPECT_FALSE(text.empty());
    }
    (void)h->com(f, b, DeviceSlot::Release, {});
    (void)h->com(f, other_root, DeviceSlot::Release, {});
}

TEST(D3D12InputLayoutTest, EqualLayoutsAreOneListAndNoneIsEverWritten) {
    const std::vector<InputElement> two = {
        {.semantic = "POSITION", .format = 6}, {.semantic = "COLOR", .format = 28, .aligned_offset = 12}};
    std::vector<InputElement> moved = two;
    moved[1].aligned_offset = 16;
    InputLayout a, b, c, own;
    a.share(two);
    b.share(two);
    c.share(moved);
    own.set(two);
    EXPECT_EQ(&*a.begin(), &*b.begin());
    EXPECT_NE(&*a.begin(), &*c.begin());
    EXPECT_NE(&*a.begin(), &*own.begin());
    EXPECT_EQ(c.begin()[1].aligned_offset, 16u);
    // The list lives as long as any pipeline has it, and a changed layout is
    // another list.
    a.share(moved);
    EXPECT_EQ(&*a.begin(), &*c.begin());
    EXPECT_EQ(b.begin()[1].aligned_offset, 12u);
    b.share({});
    EXPECT_TRUE(b.empty());
    b.share(two);
    ASSERT_EQ(b.size(), 2u);
    EXPECT_EQ(b.begin()[1].semantic, "COLOR");
    EXPECT_TRUE(InputLayout{}.empty());
}

/// malloc has a size class at 2048 bytes and the next at 2560. A program
/// creates tens of thousands of pipelines: put what few of them need behind
/// Rare or RareMap.
static_assert(sizeof(PipelineState) <= 2048);

/// A cull-distance pipeline's vertex capture is one record too, and not the
/// vertex shader's own.
TEST_F(D3D12PsoMemoryTest, CullPipelinesOfOneShaderShareItsCapture) {
    const std::vector<u8> vs = vertex_shader(seed, 20, true);
    const std::vector<u8> ps = pixel_shader(seed, 20);
    const GuestAddr a = graphics(vs, ps, roots[0], 0), b = graphics(vs, ps, roots[0], 1),
                    other_root = graphics(vs, ps, roots[1], 0);
    ASSERT_TRUE(a != 0 && b != 0 && other_root != 0);
    finish_builds({a, b, other_root});
    Frontend& frontend = h->manager->frontend();
    {
        FrontendLock lock(frontend);
        const auto* pa = frontend.find<PipelineState>(a, Kind::PipelineState);
        const auto* pb = frontend.find<PipelineState>(b, Kind::PipelineState);
        const auto* po = frontend.find<PipelineState>(other_root, Kind::PipelineState);
        ASSERT_TRUE(pa->capture->present);
        EXPECT_FALSE(pa->capture->capture_registers.empty());
        EXPECT_EQ(&*pa->capture, &*pb->capture);
        EXPECT_NE(&*pa->capture, &*po->capture);
        EXPECT_NE(&*pa->capture, &*pa->vs);
        EXPECT_FALSE(pa->capture->msl == pa->vs->msl);
    }
    for (const GuestAddr pso : {a, b, other_root}) (void)h->com(f, pso, DeviceSlot::Release, {});
}

}  // namespace
}  // namespace vitreo::winapi
