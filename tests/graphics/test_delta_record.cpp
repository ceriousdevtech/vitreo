// SPDX-License-Identifier: LGPL-2.1-only
//
// Track R round 3 (graphics/contracts/delta_record.hpp): the delta draw
// record, native sampler / depth-stencil states and pass-continue.
//
// A draw recorded as a delta must reach the encoder as exactly the state the
// full record carries. The golden test records one seeded random stream of
// draws twice -- every part off, then every part on -- and compares the hash
// of each draw's applied state at the encoder (cs_draw_state_hash) and the
// pixels. Its RED arms remove a keyframe on purpose and must be caught.
// The counter tests check that the parts engage: references taken once per
// recording rather than per draw, one queue op for a run of folded draws,
// EndPass ops never recorded, and buffers stamped once per generation.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/delta_record.hpp"
#include "graphics/contracts/slim_record.hpp"
#include "graphics/metal/metal_buffer.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <array>
#include <memory>
#include <random>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

constexpr u32 kSide = 8;

constexpr const char* kVertex = R"(
    #include <metal_stdlib>
    using namespace metal;
    struct main0_in { float2 position [[attribute(0)]]; };
    struct main0_out { float4 position [[position]]; };
    vertex main0_out main0(main0_in in [[stage_in]]) {
        main0_out out = {};
        out.position = float4(in.position, 0.5, 1.0);
        return out;
    }
)";

constexpr const char* kSolid = R"(
    #include <metal_stdlib>
    using namespace metal;
    fragment float4 main0(constant float4& colour [[buffer(0)]]) {
        return colour;
    }
)";

// The colour, times the 2x2 texture sampled across the target.
constexpr const char* kTextured = R"(
    #include <metal_stdlib>
    using namespace metal;
    fragment float4 main0(float4 position [[position]],
                          constant float4& colour [[buffer(0)]],
                          texture2d<float> t [[texture(0)]],
                          sampler s [[sampler(0)]]) {
        return colour * t.sample(s, position.xy / 8.0);
    }
)";

class DeltaRecordTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!MetalDevice::instance().available()) {
            GTEST_SKIP() << "no Metal device";
        }
        static const float positions[]{-1, -1, 3, -1, -1, 3};
        BackendBufferDesc vb{};
        vb.byte_width = sizeof(positions);
        vb.vertex_buffer = true;
        vertices[0] = device().create_buffer(vb, positions);
        vertices[1] = device().create_buffer(vb, positions);
        BackendTexture2DDesc td{};
        td.width = td.height = kSide;
        td.mip_levels = td.array_size = 1;
        td.pixel_format = PixelFormat::BGRA8Unorm;
        td.render_target = true;
        target = device().create_texture_2d(td, nullptr, 0);
        BackendTexture2DDesc dd{};
        dd.width = dd.height = kSide;
        dd.mip_levels = dd.array_size = 1;
        dd.pixel_format = PixelFormat::D32Float;
        dd.depth_stencil = true;
        depth = device().create_texture_2d(dd, nullptr, 0);
        BackendTexture2DDesc sd{};
        sd.width = sd.height = 2;
        sd.mip_levels = sd.array_size = 1;
        sd.pixel_format = PixelFormat::BGRA8Unorm;
        sd.shader_resource = true;
        const u32 texels[4]{0xFF2040FFu, 0xFFFF8020u, 0xFF80FF10u,
                            0xFF102030u};
        sampled = device().create_texture_2d(sd, texels, 8);
        ASSERT_TRUE(vertices[0] && vertices[1] && target && depth && sampled);
        solid = pipeline(kSolid, 1);
        textured = pipeline(kTextured, 2);
        ASSERT_TRUE(solid && textured);
    }

    void TearDown() override {
        MetalSubmitQueue::set_encode_hash_sink_for_test(nullptr);
        MetalSubmitQueue::set_delta_mutation_for_test(
            MetalSubmitQueue::DeltaMutation::None);
        delta_record::force_all_for_test(delta_record::Force::None);
    }

    static GraphicsBackendDevice& device() { return MetalDevice::instance(); }

    static std::unique_ptr<BackendPipeline> pipeline(const char* fragment,
                                                     u32 key) {
        BackendPipelineDesc pdesc{};
        pdesc.vertex_shader_msl = kVertex;
        pdesc.fragment_shader_msl = fragment;
        pdesc.vertex_entry_point = "main0";
        pdesc.fragment_entry_point = "main0";
        pdesc.vertex_attributes = {{0, 0, BackendVertexFormat::Float2, 0}};
        pdesc.vertex_stride = pdesc.vertex_buffer_strides[0] = 8;
        pdesc.color_format = PixelFormat::BGRA8Unorm;
        pdesc.depth_attachment = true;
        pdesc.depth_format = PixelFormat::D32Float;
        pdesc.cache_key = 0x7233000u + key;
        auto made = device().create_pipeline(pdesc);
        EXPECT_TRUE(made && made->valid());
        return made;
    }

    /// One pass holding one draw, the way the D3D11 frontend records them.
    void pass(BackendDrawCall call, bool clear_depth = false) {
        BackendRenderPassDesc pass_desc{};
        pass_desc.color_targets[0] = target.get();
        pass_desc.color_formats[0] = PixelFormat::BGRA8Unorm;
        pass_desc.preserve_color_contents = true;
        pass_desc.depth_stencil_target = depth.get();
        pass_desc.clear_depth = clear_depth;
        pass_desc.depth_clear_value = 1.0f;
        auto open = device().create_render_pass_standalone(pass_desc);
        ASSERT_TRUE(open && open->valid());
        call.topology = BackendPrimitiveTopology::TriangleList;
        if (call.vertex_count == 0) call.vertex_count = 3;
        if (call.vertex_buffers[0] == nullptr) {
            call.vertex_buffers[0] = vertices[0].get();
        }
        call.vertex_buffer = call.vertex_buffers[0];
        if (call.viewport[2] == 0.0f) {
            call.viewport = {0, 0, static_cast<float>(kSide),
                             static_cast<float>(kSide), 0, 1};
        }
        ASSERT_TRUE(open->draw(call));
        ASSERT_TRUE(open->end());
    }

    BackendDrawCall solid_call(const float* colour) const {
        BackendDrawCall call{};
        call.pipeline = solid.get();
        call.fragment_constants = colour;
        call.fragment_constants_size = 16;
        return call;
    }

    std::vector<u32> pixels() {
        std::vector<u32> out(kSide * kSide, 0xDEADBEEFu);
        EXPECT_TRUE(target->readback(0, out.data(), kSide * 4));
        return out;
    }

    void clear() {
        ASSERT_TRUE(target->clear_render_target_view(
            {0, 0, 0, 1}, PixelFormat::BGRA8Unorm, 0, 0, 1));
        (void)pixels();
    }

    /// The seeded stream: every field class changing at its own rate,
    /// submits cutting it into recordings, full draws breaking the delta
    /// chain, and native states named on some draws only.
    void record_stream(u32 seed, u32 draws, bool full_draws_between) {
        std::mt19937 rng(seed);
        const auto pick = [&](u32 n) {
            return static_cast<u32>(rng() % n);
        };
        static const float colours[4][4]{{1, 0, 0, 1},
                                         {0, 1, 0, 1},
                                         {0.25f, 0.5f, 1, 1},
                                         {0.5f, 0.5f, 0.5f, 0.5f}};
        BackendSamplerDesc samplers[2]{};
        samplers[0].min_filter = samplers[0].mag_filter = BackendFilter::Nearest;
        samplers[1].min_filter = samplers[1].mag_filter = BackendFilter::Linear;
        samplers[1].address_u = samplers[1].address_v =
            BackendAddressMode::Clamp;
        if (!native_samplers[0]) {
            for (int i = 0; i < 2; ++i) {
                native_samplers[i] = device().create_sampler_state(samplers[i]);
            }
        }
        float colour_storage[4];
        bool first = true;
        for (u32 n = 0; n < draws; ++n) {
            const bool textured_draw = pick(3) == 0;
            BackendDrawCall call{};
            // Known read-only shaders: exercise true -> false -> true, on
            // full draws, delta draws and recording/chain keyframes alike.
            call.indirect_resources_read_only = n % 3 != 1;
            BackendNativeStates states{};
            call.native_states = &states;
            call.pipeline = textured_draw ? textured.get() : solid.get();
            // The caller's bytes change under the next draw: the record
            // must have copied them.
            std::memcpy(colour_storage, colours[pick(4)], 16);
            call.fragment_constants = colour_storage;
            call.fragment_constants_size = 16;
            call.vertex_buffers[0] = vertices[pick(2)].get();
            if (pick(5) == 0) {
                call.viewport = {0, 0, kSide / 2.0f, static_cast<float>(kSide),
                                 0, 1};
            }
            if (pick(4) == 0) {
                call.scissor_enabled = true;
                call.scissor = {static_cast<int>(pick(4)),
                                static_cast<int>(pick(4)), 4, 4};
            }
            if (pick(6) == 0) call.blend_color = {0.5f, 0.5f, 0.5f, 1.0f};
            if (pick(2) == 0) call.instance_count = 2;
            const u32 s = pick(2);
            if (textured_draw) {
                call.textures[0] = sampled.get();
                call.samplers[0] = samplers[s];
                if (pick(2) == 0) states.samplers[0] = native_samplers[s].get();
            }
            BackendDepthStencilDesc dss{};
            dss.depth_test_enabled = pick(2) == 0;
            dss.depth_write_enabled = pick(2) == 0;
            dss.depth_compare =
                pick(2) == 0 ? BackendCompare::LessEqual : BackendCompare::Always;
            apply_depth_stencil_desc(call, dss);
            if (pick(2) == 0) {
                auto state = device().create_depth_stencil_state(dss);
                states.depth_stencil = state.get();
                pass(call, first);
                native_dss.push_back(std::move(state));
            } else {
                const bool full = full_draws_between && pick(23) == 0;
                if (full) {
                    delta_record::force_for_test(delta_record::Part::DeltaRecord,
                                                 delta_record::Force::Off);
                }
                pass(call, first);
                if (full) {
                    delta_record::force_for_test(delta_record::Part::DeltaRecord,
                                                 forced_delta);
                }
            }
            first = false;
            std::memset(colour_storage, 0xCD, sizeof(colour_storage));
            if (pick(17) == 0) (void)MetalSubmitQueue::instance().submit();
        }
    }

    struct Run {
        std::vector<u64> hashes;
        std::vector<u32> image;
    };
    Run run_arm(delta_record::Force arm, u32 seed, u32 draws,
                bool full_draws_between,
                MetalSubmitQueue::DeltaMutation mutation =
                    MetalSubmitQueue::DeltaMutation::None) {
        Run run;
        clear();
        forced_delta = arm;
        delta_record::force_all_for_test(arm);
        MetalSubmitQueue::set_delta_mutation_for_test(mutation);
        MetalSubmitQueue::set_encode_hash_sink_for_test(&run.hashes);
        record_stream(seed, draws, full_draws_between);
        run.image = pixels();  // drains: the sink is complete
        MetalSubmitQueue::set_encode_hash_sink_for_test(nullptr);
        MetalSubmitQueue::set_delta_mutation_for_test(
            MetalSubmitQueue::DeltaMutation::None);
        delta_record::force_all_for_test(delta_record::Force::None);
        return run;
    }

    std::array<std::unique_ptr<BackendBuffer>, 2> vertices;
    std::unique_ptr<BackendTexture2D> target;
    std::unique_ptr<BackendTexture2D> depth;
    std::unique_ptr<BackendTexture2D> sampled;
    std::unique_ptr<BackendPipeline> solid;
    std::unique_ptr<BackendPipeline> textured;
    std::array<std::unique_ptr<BackendSamplerState>, 2> native_samplers;
    std::vector<std::unique_ptr<BackendDepthStencilState>> native_dss;
    delta_record::Force forced_delta{delta_record::Force::None};
};

TEST_F(DeltaRecordTest, DeltaDrawsEncodeExactlyTheFullRecordsState) {
    for (const u32 seed : {1u, 7u, 1234u}) {
        SCOPED_TRACE(seed);
        const Run full = run_arm(delta_record::Force::Off, seed, 240, true);
        const u64 before = MetalSubmitQueue::instance().delta_counters().draws;
        const Run delta = run_arm(delta_record::Force::On, seed, 240, true);
        const auto counters = MetalSubmitQueue::instance().delta_counters();
        ASSERT_EQ(full.hashes.size(), 240u);
        EXPECT_EQ(delta.hashes, full.hashes)
            << "a delta draw reached the encoder with other state";
        EXPECT_EQ(delta.image, full.image);
        EXPECT_GT(counters.draws - before, 150u) << "the delta arm engaged";
    }
}

// RED: without the keyframe at the start of a recording, the first draw of
// each recording after a submit is relative to a state its list never had.
TEST_F(DeltaRecordTest, TheGoldenCatchesAMissingRecordingKeyframe) {
    const Run full = run_arm(delta_record::Force::Off, 7, 240, false);
    const Run broken =
        run_arm(delta_record::Force::On, 7, 240, false,
                MetalSubmitQueue::DeltaMutation::NoRecordingKeyframe);
    EXPECT_NE(broken.hashes, full.hashes);
}

// RED: without the keyframe after a full draw joined the stream, the next
// delta applies to a state the encoder dropped.
TEST_F(DeltaRecordTest, TheGoldenCatchesAMissingChainKeyframe) {
    const Run full = run_arm(delta_record::Force::Off, 7, 240, true);
    const Run broken = run_arm(delta_record::Force::On, 7, 240, true,
                               MetalSubmitQueue::DeltaMutation::NoChainKeyframe);
    EXPECT_NE(broken.hashes, full.hashes);
}

// One recording of folded same-attachment draws with unchanged bindings:
// one keyframe, every later draw carrying only its colour, the handles
// referenced once, one DrawRun op, and no EndPass recorded between them.
TEST_F(DeltaRecordTest, ARunOfDrawsTakesItsReferencesOnceAndOneOp) {
    clear();
    delta_record::force_all_for_test(delta_record::Force::On);
    auto& q = MetalSubmitQueue::instance();
    (void)q.submit();
    const auto before = q.delta_counters();
    const u64 elided = q.ends_elided();
    static const float colours[2][4]{{1, 0, 0, 1}, {0, 0, 1, 1}};
    constexpr u32 kDraws = 64;
    for (u32 n = 0; n < kDraws; ++n) pass(solid_call(colours[n & 1]));
    const std::vector<u32> image = pixels();
    const auto after = q.delta_counters();
    EXPECT_EQ(after.draws - before.draws, kDraws);
    EXPECT_EQ(after.keyframes - before.keyframes, 1u);
    EXPECT_EQ(after.runs - before.runs, 1u) << "one DrawRun op for the run";
    EXPECT_LE(after.retains - before.retains, 4u)
        << "pipeline and vertex buffer, once each";
    EXPECT_LT(after.bytes - before.bytes, kDraws * 160u);
    EXPECT_EQ(q.ends_elided() - elided, kDraws - 1)
        << "pass-continue: every EndPass but the last never recorded";
    for (const u32 pixel : image) EXPECT_EQ(pixel, 0xFF0000FFu);  // blue last
}

TEST_F(DeltaRecordTest, OffsetOnlyChangesReuseRecordingReferences) {
    delta_record::force_all_for_test(delta_record::Force::On);
    auto& q = MetalSubmitQueue::instance();
    constexpr u32 kDraws = 64;
    constexpr u32 kStride = 256;
    constexpr const char* fragment = R"(
        #include <metal_stdlib>
        using namespace metal;
        fragment float4 main0(constant float4& colour [[buffer(2)]]) {
            return colour;
        }
    )";
    auto buffered = pipeline(fragment, 3);
    ASSERT_TRUE(buffered && buffered->valid());
    for (const bool interrupt_chain : {false, true}) {
        SCOPED_TRACE(interrupt_chain);
        clear();
        std::vector<float> positions(kDraws * 6);
        std::vector<float> colours(kDraws * kStride / sizeof(float));
        for (u32 n = 0; n < kDraws; ++n) {
            const std::array<float, 6> triangle{-1, -1, 3, -1, -1, 3};
            std::copy(triangle.begin(), triangle.end(), positions.begin() + n * 6);
            colours[n * kStride / sizeof(float) + (n & 1)] = 1.0f;
            colours[n * kStride / sizeof(float) + 3] = 1.0f;
        }
        BackendBufferDesc vb{};
        vb.byte_width = static_cast<u32>(positions.size() * sizeof(float));
        vb.vertex_buffer = true;
        auto streams = device().create_buffer(vb, positions.data());
        BackendBufferDesc cb{};
        cb.byte_width = kDraws * kStride;
        cb.constant_buffer = true;
        auto constants = device().create_buffer(cb, colours.data());
        ASSERT_TRUE(streams && constants);
        const auto record = [&](delta_record::Force arm) {
            delta_record::force_all_for_test(arm);
            for (u32 n = 0; n < kDraws; ++n) {
                if (interrupt_chain && n == kDraws / 2) {
                    delta_record::force_for_test(delta_record::Part::DeltaRecord,
                                                 delta_record::Force::Off);
                    static const float blue[4]{0, 0, 1, 1};
                    pass(solid_call(blue));
                    delta_record::force_for_test(delta_record::Part::DeltaRecord,
                                                 arm);
                }
                BackendDrawCall call{};
                call.pipeline = buffered.get();
                call.vertex_buffers[0] = streams.get();
                call.vertex_buffer_offsets[0] = n * 6 * sizeof(float);
                call.vertex_buffer_offset = call.vertex_buffer_offsets[0];
                call.fragment_constant_buffers[0] = constants.get();
                call.fragment_constant_buffer_offsets[0] = n * kStride;
                pass(call);
            }
        };
        std::vector<u64> full_hashes, delta_hashes;
        MetalSubmitQueue::set_encode_hash_sink_for_test(&full_hashes);
        record(delta_record::Force::Off);
        const auto full_image = pixels();
        MetalSubmitQueue::set_encode_hash_sink_for_test(nullptr);
        clear();
        MetalSubmitQueue::set_encode_hash_sink_for_test(&delta_hashes);
        const auto before = q.delta_counters();
        record(delta_record::Force::On);
        // Only the recorded stream now owns the buffers needed by the GPU.
        streams.reset();
        constants.reset();
        const auto after = q.delta_counters();
        const u64 keyframes = interrupt_chain ? 2u : 1u;
        EXPECT_EQ(after.draws - before.draws, kDraws);
        EXPECT_EQ(after.keyframes - before.keyframes, keyframes);
        EXPECT_EQ(after.retains - before.retains, 3u * keyframes)
            << "pipeline, vertex buffer and constant buffer once per keyframe";
        const auto image = pixels();
        MetalSubmitQueue::set_encode_hash_sink_for_test(nullptr);
        EXPECT_EQ(delta_hashes, full_hashes);
        EXPECT_EQ(full_hashes.size(), kDraws + (interrupt_chain ? 1u : 0u));
        EXPECT_EQ(image, full_image);
        for (const u32 pixel : image) EXPECT_EQ(pixel, 0xFF00FF00u);
    }
}

// Codec-only records need no rasterization: the encoder hash observes the
// decoded bindings before draw validation. Exercise every stage/slot and
// offset-only resets with null handles, so no synthetic native pointer exists.
TEST_F(DeltaRecordTest, DescriptorTableOffsetsSurviveDeltaEncoding) {
    auto& q = MetalSubmitQueue::instance();
    q.drain();
    std::vector<u64> expected, full, delta;
    const u64 empty = cs_draw_state_hash(CsDraw{});
    struct ResetSink {
        ~ResetSink() {
            MetalSubmitQueue::instance().drain();
            MetalSubmitQueue::set_encode_hash_sink_for_test(nullptr);
        }
    } reset_sink;
    for (bool packed : {false, true}) {
        delta_record::force_all_for_test(packed ? delta_record::Force::On
                                              : delta_record::Force::Off);
        auto& observed = packed ? delta : full;
        MetalSubmitQueue::set_encode_hash_sink_for_test(&observed);
        for (unsigned stage = 0; stage < 3; ++stage) {
            for (usize slot = 0; slot < BACKEND_MAX_DESCRIPTOR_SETS; ++slot) {
                CsDraw draw{};
                auto& offsets = stage == 0 ? draw.vs_descriptor_offsets
                    : stage == 1 ? draw.ps_descriptor_offsets : draw.os_descriptor_offsets;
                offsets[slot] = (slot + 1) * 256;
                const u64 hash = cs_draw_state_hash(draw);
                EXPECT_NE(hash, empty);
                if (!packed) expected.push_back(hash);
                if (packed) {
                    q.delta_scratch() = std::move(draw);
                    ASSERT_TRUE(q.record_draw_delta(q.recording_generation(), 0));
                } else {
                    q.record_draw(std::move(draw), 0);
                }
            }
        }
        q.drain();
        MetalSubmitQueue::set_encode_hash_sink_for_test(nullptr);
    }
    EXPECT_EQ(full, expected);
    EXPECT_EQ(delta, expected);
}

TEST_F(DeltaRecordTest, ReplacingABufferRetainsItsNewStorage) {
    clear();
    delta_record::force_all_for_test(delta_record::Force::On);
    auto& q = MetalSubmitQueue::instance();
    static const float positions[]{-1, -1, 3, -1, -1, 3};
    BackendBufferDesc vb{};
    vb.byte_width = sizeof(positions);
    vb.vertex_buffer = true;
    std::array<std::unique_ptr<BackendBuffer>, 2> streams{
        device().create_buffer(vb, positions),
        device().create_buffer(vb, positions)};
    ASSERT_TRUE(streams[0] && streams[1]);
    (void)q.submit();
    const auto before = q.delta_counters();
    static const float green[4]{0, 1, 0, 1};
    for (auto& stream : streams) {
        BackendDrawCall call = solid_call(green);
        call.vertex_buffers[0] = stream.get();
        pass(call);
        stream.reset();
    }
    const auto after = q.delta_counters();
    EXPECT_EQ(after.draws - before.draws, 2u);
    EXPECT_EQ(after.keyframes - before.keyframes, 1u);
    EXPECT_EQ(after.retains - before.retains, 3u);
    for (const u32 pixel : pixels()) EXPECT_EQ(pixel, 0xFF00FF00u);
}

// A draw's residency list (what its descriptor tables reach) is owned like
// its bindings: one reference per handle per recording. A list that changes
// by one handle takes a reference on that handle alone, and every reference
// taken is returned once the list is encoded.
TEST_F(DeltaRecordTest, AResidencyChangeRetainsOnlyItsNewHandles) {
    auto& q = MetalSubmitQueue::instance();
    q.drain();
    delta_record::force_all_for_test(delta_record::Force::On);
    constexpr u32 kShared = 7;
    constexpr u32 kDraws = 16;
    std::vector<std::unique_ptr<MetalBuffer>> buffers;
    std::vector<void*> handles;
    for (u32 i = 0; i < kShared + kDraws; ++i) {
        buffers.push_back(std::make_unique<MetalBuffer>(
            MetalDevice::instance().native_device(), 64u * 1024u,
            BufferUsage::Storage));
        handles.push_back(buffers.back()->handle());
        ASSERT_NE(handles.back(), nullptr);
    }
    std::vector<void*> distinct = handles;
    std::sort(distinct.begin(), distinct.end());
    ASSERT_EQ(std::unique(distinct.begin(), distinct.end()), distinct.end());
    std::vector<CFIndex> counts;
    for (void* handle : handles) counts.push_back(CFGetRetainCount(handle));
    struct ResetSink {
        ~ResetSink() {
            MetalSubmitQueue::instance().drain();
            MetalSubmitQueue::set_encode_hash_sink_for_test(nullptr);
        }
    } reset_sink;
    std::vector<u64> expected, observed;
    (void)q.submit();
    const auto before = q.delta_counters();
    MetalSubmitQueue::set_encode_hash_sink_for_test(&observed);
    for (u32 n = 0; n < kDraws; ++n) {
        CsDraw& draw = q.delta_scratch();
        draw.resident.assign(handles.begin(), handles.begin() + kShared);
        draw.resident.push_back(handles[kShared + n]);
        draw.resident_read_count = static_cast<u32>(draw.resident.size());
        expected.push_back(cs_draw_state_hash(draw));
        ASSERT_TRUE(q.record_draw_delta(q.recording_generation(), 0));
    }
    const auto after = q.delta_counters();
    EXPECT_EQ(after.draws - before.draws, kDraws);
    EXPECT_EQ(after.keyframes - before.keyframes, 1u);
    EXPECT_EQ(after.retains - before.retains, kShared + kDraws)
        << "every handle once for the recording";
    q.drain();
    MetalSubmitQueue::set_encode_hash_sink_for_test(nullptr);
    EXPECT_EQ(observed, expected);
    for (usize i = 0; i < handles.size(); ++i) {
        EXPECT_EQ(CFGetRetainCount(handles[i]), counts[i]) << "handle " << i;
    }
}

// The same run with pass-continue off records (and the fold drops) every
// EndPass, and the pixels agree.
TEST_F(DeltaRecordTest, PassContinueOffRecordsEveryEndPass) {
    clear();
    delta_record::force_all_for_test(delta_record::Force::On);
    delta_record::force_for_test(delta_record::Part::PassContinue,
                                 delta_record::Force::Off);
    auto& q = MetalSubmitQueue::instance();
    const u64 elided = q.ends_elided();
    static const float red[4]{1, 0, 0, 1};
    for (u32 n = 0; n < 16; ++n) pass(solid_call(red));
    const std::vector<u32> image = pixels();
    EXPECT_EQ(q.ends_elided(), elided);
    for (const u32 pixel : image) EXPECT_EQ(pixel, 0xFFFF0000u);  // red
}

// A buffer the application frees after its draw was recorded stays alive
// until that draw is encoded: the delta took a reference on it.
TEST_F(DeltaRecordTest, AFreedVertexBufferOutlivesItsRecordedDraw) {
    clear();
    delta_record::force_all_for_test(delta_record::Force::On);
    static const float positions[]{-1, -1, 3, -1, -1, 3};
    BackendBufferDesc vb{};
    vb.byte_width = sizeof(positions);
    vb.vertex_buffer = true;
    auto doomed = device().create_buffer(vb, positions);
    static const float green[4]{0, 1, 0, 1};
    BackendDrawCall call = solid_call(green);
    call.vertex_buffers[0] = doomed.get();
    pass(call);
    doomed.reset();
    for (const u32 pixel : pixels()) EXPECT_EQ(pixel, 0xFF00FF00u);
}

// A buffer stays bound across a submit: its stamp must reach the second
// generation too, or NO_OVERWRITE / DISCARD reclaim would treat it as idle.
TEST_F(DeltaRecordTest, ABufferBoundAcrossASubmitIsStampedPerGeneration) {
    auto& q = MetalSubmitQueue::instance();
    MetalBuffer buffer(MetalDevice::instance().native_device(), 256,
                       BufferUsage::Storage);
    const u64 gen = q.recording_generation();
    buffer.note_gpu_bind_once(gen);
    EXPECT_EQ(buffer.storage_gen_for_test(), gen);
    buffer.note_gpu_bind_once(gen);  // the same generation: nothing new
    EXPECT_EQ(buffer.storage_gen_for_test(), gen);
    q.record_debug_marker(MetalSubmitQueue::DebugMarker::Signpost, "r3-stamp");
    (void)q.submit();
    const u64 next = q.recording_generation();
    ASSERT_GT(next, gen);
    buffer.note_gpu_bind_once(next);
    EXPECT_EQ(buffer.storage_gen_for_test(), next);
    q.wait_encoded();
}

// R3c in the backend: a draw naming native states draws what the same draw
// naming only the descs draws.
TEST_F(DeltaRecordTest, NativeStatesDrawWhatTheirDescsDraw) {
    BackendSamplerDesc linear{};
    linear.address_u = linear.address_v = BackendAddressMode::Clamp;
    auto sampler = device().create_sampler_state(linear);
    BackendDepthStencilDesc dss{};
    dss.depth_test_enabled = true;
    dss.depth_compare = BackendCompare::LessEqual;
    auto depth_state = device().create_depth_stencil_state(dss);
    ASSERT_TRUE(sampler && depth_state);
    EXPECT_TRUE(same_sampler_desc(sampler->desc(), linear));
    static const float white[4]{1, 1, 1, 1};
    std::vector<u32> image[2];
    for (int named = 0; named < 2; ++named) {
        clear();
        delta_record::force_all_for_test(delta_record::Force::On);
        BackendDrawCall call{};
        call.pipeline = textured.get();
        call.fragment_constants = white;
        call.fragment_constants_size = 16;
        call.textures[0] = sampled.get();
        call.samplers[0] = linear;
        apply_depth_stencil_desc(call, dss);
        BackendNativeStates states{};
        if (named != 0) {
            states.samplers[0] = sampler.get();
            states.depth_stencil = depth_state.get();
            call.native_states = &states;
        }
        pass(call, true);
        image[named] = pixels();
    }
    EXPECT_EQ(image[1], image[0]);
}

}  // namespace

TEST(IndirectResourceCertificateState, DefaultsConservativeAndChangesHash) {
    BackendDrawCall backend{};
    EXPECT_FALSE(backend.indirect_resources_read_only);
    CsDraw draw{};
    EXPECT_FALSE(draw.indirect_resources_read_only);
    const auto original = cs_draw_state_hash(draw);
    draw.indirect_resources_read_only = true;
    EXPECT_NE(cs_draw_state_hash(draw), original);
    draw.indirect_resources_read_only = false;
    EXPECT_EQ(cs_draw_state_hash(draw), original);
}

TEST_F(DeltaRecordTest, CapturedFullDrawKeepsResourceCertificate) {
    clear();
    auto* queue = &MetalSubmitQueue::instance();
    ASSERT_NE(queue, nullptr);
    const auto list = queue->create_command_list();
    ASSERT_NE(list, 0u);
    ASSERT_TRUE(queue->begin_capture(list));
    const float colour[4] = {1, 0, 0, 1};
    auto call = solid_call(colour);
    call.indirect_resources_read_only = true;
    pass(call, true);
    ASSERT_TRUE(queue->end_capture(list));
    std::vector<u64> hashes;
    MetalSubmitQueue::set_encode_hash_sink_for_test(&hashes);
    ASSERT_TRUE(queue->submit_command_list(list));
    (void)pixels();
    ASSERT_EQ(hashes.size(), 1u);
    const auto certified = hashes.front();
    hashes.clear();
    call.indirect_resources_read_only = false;
    pass(call, true);
    (void)pixels();
    ASSERT_EQ(hashes.size(), 1u);
    EXPECT_NE(hashes.front(), certified);
    MetalSubmitQueue::set_encode_hash_sink_for_test(nullptr);
    queue->destroy_command_list(list);
}
