/// @file test_d3d9_state_block.cpp
/// @brief State block record, capture and apply.
///        Part of the D3D9 frontend contract tests (see test_d3d9.cpp).

#include "d3d9_test_fixture.hpp"

#include <array>
#include <bit>
#include <functional>
#include <string>
#include <tuple>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using vitreo::winapi::d3d9_test::D3D9ManagerTest;

TEST_F(D3D9ManagerTest,
       RecordedStateBlockRestoresTextureCombinerSamplerAndVsConstants) {
    const auto [factory, device] = create_device();
    constexpr u32 D3DVERTEXTEXTURESAMPLER0 = 257;

    const auto create_texture = [&](GuestAddr out) {
        EXPECT_EQ(invoke(D3D9InterfaceId::Device, 23,
                         {device, 4, 4, 1, 0, 21, 1,
                          static_cast<u32>(out), 0}),
                  D3D_OK);
        return memory_.read_u32(out).value();
    };
    const u32 recorded_texture = create_texture(SCRATCH_ADDR + 0x200);
    const u32 replacement_texture = create_texture(SCRATCH_ADDR + 0x204);
    ASSERT_NE(recorded_texture, 0u);
    ASSERT_NE(replacement_texture, 0u);

    const std::array<float, 4> recorded_constant{0.25f, 0.5f, 0.75f, 1.0f};
    const std::array<float, 4> replacement_constant{9.0f, 8.0f, 7.0f, 6.0f};
    ASSERT_TRUE(memory_.write_bytes(
        SCRATCH_ADDR + 0x300,
        reinterpret_cast<const Byte*>(recorded_constant.data()),
        sizeof(recorded_constant)).is_ok());
    ASSERT_TRUE(memory_.write_bytes(
        SCRATCH_ADDR + 0x340,
        reinterpret_cast<const Byte*>(replacement_constant.data()),
        sizeof(replacement_constant)).is_ok());

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 60, {device}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65,
                     {device, 0, recorded_texture}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65,
                     {device, D3DVERTEXTEXTURESAMPLER0, recorded_texture}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 67,
                     {device, 0, 1 /* COLOROP */, 5 /* MODULATE2X */}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69,
                     {device, 0, 6 /* MINFILTER */, 2 /* LINEAR */}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69,
                     {device, D3DVERTEXTEXTURESAMPLER0,
                      6 /* MINFILTER */, 2 /* LINEAR */}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 94,
                     {device, 2, static_cast<u32>(SCRATCH_ADDR + 0x300), 1}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 61,
                     {device, static_cast<u32>(SCRATCH_ADDR + 0x400)}),
              D3D_OK);
    const u32 block = memory_.read_u32(SCRATCH_ADDR + 0x400).value();
    ASSERT_NE(block, 0u);

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65,
                     {device, 0, replacement_texture}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65,
                     {device, D3DVERTEXTEXTURESAMPLER0,
                      replacement_texture}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 67,
                     {device, 0, 1, 2 /* SELECTARG1 */}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69,
                     {device, 0, 6, 1 /* POINT */}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69,
                     {device, D3DVERTEXTEXTURESAMPLER0, 6, 1 /* POINT */}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 94,
                     {device, 2, static_cast<u32>(SCRATCH_ADDR + 0x340), 1}),
              D3D_OK);

    ASSERT_EQ(invoke(D3D9InterfaceId::StateBlock, 5, {block}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 64,
                     {device, 0, static_cast<u32>(SCRATCH_ADDR + 0x500)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x500).value(),
              recorded_texture);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 64,
                     {device, D3DVERTEXTEXTURESAMPLER0,
                      static_cast<u32>(SCRATCH_ADDR + 0x50C)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x50C).value(),
              recorded_texture);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 66,
                     {device, 0, 1, static_cast<u32>(SCRATCH_ADDR + 0x504)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x504).value(), 5u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 68,
                     {device, 0, 6, static_cast<u32>(SCRATCH_ADDR + 0x508)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x508).value(), 2u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 68,
                     {device, D3DVERTEXTEXTURESAMPLER0, 6,
                      static_cast<u32>(SCRATCH_ADDR + 0x510)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x510).value(), 2u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 95,
                     {device, 2, static_cast<u32>(SCRATCH_ADDR + 0x540), 1}),
              D3D_OK);
    std::array<float, 4> restored{};
    ASSERT_TRUE(memory_.read_bytes(
        SCRATCH_ADDR + 0x540, reinterpret_cast<Byte*>(restored.data()),
        sizeof(restored)).is_ok());
    EXPECT_EQ(restored, recorded_constant);
}

TEST_F(D3D9ManagerTest,
       StateBlockCaptureUpdatesOnlyStatesOriginallyIncluded) {
    const auto [factory, device] = create_device();

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 60, {device}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 67,
                     {device, 0, 1 /* COLOROP */, 5 /* MODULATE2X */}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 61,
                     {device, static_cast<u32>(SCRATCH_ADDR + 0x400)}),
              D3D_OK);
    const u32 block = memory_.read_u32(SCRATCH_ADDR + 0x400).value();
    ASSERT_NE(block, 0u);

    // Capture changes the value of stage 0 already represented by the block.
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 67,
                     {device, 0, 1, 2 /* SELECTARG1 */}),
              D3D_OK);
    // Stage 1 was never represented and therefore must not be added by
    // Capture or later modified by Apply.
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 67,
                     {device, 1, 1, 4 /* ADD */}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::StateBlock, 4, {block}), D3D_OK);

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 67,
                     {device, 0, 1, 1 /* DISABLE */}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 67,
                     {device, 1, 1, 6 /* MODULATE4X */}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::StateBlock, 5, {block}), D3D_OK);

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 66,
                     {device, 0, 1,
                      static_cast<u32>(SCRATCH_ADDR + 0x500)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x500).value(), 2u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 66,
                     {device, 1, 1,
                      static_cast<u32>(SCRATCH_ADDR + 0x504)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x504).value(), 6u);
}

TEST_F(D3D9ManagerTest, StateBlockCaptureFailsDuringRecordMode) {
    const auto [factory, device] = create_device();

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 60, {device}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 57,
                     {device, 7 /* ZENABLE */, 0}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 61,
                     {device, static_cast<u32>(SCRATCH_ADDR + 0x400)}),
              D3D_OK);
    const u32 block = memory_.read_u32(SCRATCH_ADDR + 0x400).value();
    ASSERT_NE(block, 0u);

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 60, {device}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::StateBlock, 4, {block}),
              D3DERR_INVALIDCALL);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 61,
                     {device, static_cast<u32>(SCRATCH_ADDR + 0x404)}),
              D3D_OK);
}

// =============================================================================
// What each block holds, and what recording does to the device
// =============================================================================
//
// Expected values: Microsoft Learn ("State Blocks Save and Restore State",
// "Saving All / Pixel / Vertex States with a StateBlock", BeginStateBlock) and,
// where Learn says nothing or something else, Windows itself:
// tools/oracle_probe/d3d9_state_block_contract_probe.expected.

namespace {

constexpr u32 kAll = 1;     // D3DSBT_ALL
constexpr u32 kPixel = 2;   // D3DSBT_PIXELSTATE
constexpr u32 kVertex = 3;  // D3DSBT_VERTEXSTATE

using Words = std::vector<u32>;

[[nodiscard]] u32 bits(float value) { return std::bit_cast<u32>(value); }

}  // namespace

class D3D9StateBlockTest : public D3D9ManagerTest {
protected:
    static constexpr u32 IN = static_cast<u32>(SCRATCH_ADDR + 0x1000);
    static constexpr u32 OUT = static_cast<u32>(SCRATCH_ADDR + 0x1400);
    static constexpr u32 FILL = 0x55555555u;

    void SetUp() override {
        D3D9ManagerTest::SetUp();
        device_ = create_device().second;
        for (u32 n = 0; n < 2; ++n) {
            textures_[n] = made(23, {4, 4, 1, 0, 21, 1, OUT, 0});
            vertex_buffers_[n] = made(26, {256, 0, 0, 1, OUT, 0});
            index_buffers_[n] = made(27, {64, 0, 101 /* INDEX16 */, 1, OUT, 0});
            vertex_shaders_[n] = create_vertex_shader(device_);
            pixel_shaders_[n] = create_pixel_shader(device_);
            // POSITION as FLOAT3 or FLOAT4, then D3DDECL_END.
            write({0x00000000u, 0x00000002u + n, 0x000000FFu, 0x00000011u});
            declarations_[n] = made(86, {IN, OUT});
        }
    }

    u32 call(usize slot, std::initializer_list<u32> args) {
        // The fixture takes the list itself, so the device goes in front here.
        write_arguments({device_});
        u32 position = 1;
        for (const u32 argument : args) {
            EXPECT_TRUE(memory_.write_u32(cpu_.gpr.rsp + 4 + position++ * 4,
                                          argument).is_ok());
        }
        const DirectHandler& direct = export_named(
            d3d9_method_export_name(D3D9InterfaceId::Device, slot)).direct;
        if (direct.brief == nullptr ||
            !direct.brief(direct.context, marshaler_, direct.slot)) {
            call_export(export_named(d3d9_method_export_name(
                            D3D9InterfaceId::Device, slot)),
                        marshaler_);
        }
        return static_cast<u32>(cpu_.gpr.rax);
    }
    void ok(usize slot, std::initializer_list<u32> args) {
        EXPECT_EQ(call(slot, args), D3D_OK) << "device slot " << slot;
    }
    /// The object a Create method writes to OUT.
    u32 made(usize slot, std::initializer_list<u32> args) {
        ok(slot, args);
        const u32 object = word(OUT);
        EXPECT_NE(object, 0u);
        return object;
    }
    void write(const Words& words) {
        for (usize n = 0; n < words.size(); ++n) {
            ASSERT_TRUE(memory_.write_u32(IN + n * 4, words[n]).is_ok());
        }
    }
    [[nodiscard]] u32 word(GuestAddr where) {
        return memory_.read_u32(where).value();
    }
    /// The @p count words at OUT after a successful Get method.
    Words got(usize slot, std::initializer_list<u32> args, usize count) {
        for (usize n = 0; n < count; ++n) {
            EXPECT_TRUE(memory_.write_u32(OUT + n * 4, FILL).is_ok());
        }
        ok(slot, args);
        Words words;
        for (usize n = 0; n < count; ++n) words.push_back(word(OUT + n * 4));
        return words;
    }

    void begin() { ok(60, {}); }
    u32 end() { return made(61, {OUT}); }
    u32 create(u32 type) { return made(59, {type, OUT}); }
    u32 capture(u32 block) {
        return invoke(D3D9InterfaceId::StateBlock, 4, {block});
    }
    u32 apply(u32 block) {
        return invoke(D3D9InterfaceId::StateBlock, 5, {block});
    }

    /// One recordable state: put its first or its second value on the device,
    /// and read it back.
    struct State {
        std::string name;
        std::function<void(u32 variant)> set;
        std::function<Words()> get;
        bool pixel{false};   ///< D3DSBT_PIXELSTATE holds it.
        bool vertex{false};  ///< D3DSBT_VERTEXSTATE holds it.
    };

    std::vector<State> states() {
        constexpr bool P = true;
        constexpr bool V = true;
        std::vector<State> all;
        // A state set by value from a structure at IN.
        const auto structure = [&](std::string name, usize set, usize get,
                                   std::vector<u32> selector, Words first,
                                   Words second, bool pixel, bool vertex) {
            all.push_back(
                {std::move(name),
                 [=, this](u32 variant) {
                     write(variant == 0 ? first : second);
                     if (selector.empty()) {
                         ok(set, {IN});
                     } else {
                         ok(set, {selector[0], IN});
                     }
                 },
                 [=, this] {
                     return selector.empty()
                                ? got(get, {OUT}, first.size())
                                : got(get, {selector[0], OUT}, first.size());
                 },
                 pixel, vertex});
        };
        const auto matrix = [](float scale) {
            Words words(16, 0u);
            for (const usize n : {0u, 5u, 10u, 15u}) words[n] = bits(scale);
            return words;
        };
        const auto light = [](u32 type, float range) {
            Words words(26, 0u);
            words[0] = type;
            words[19] = bits(range);
            return words;
        };
        const auto material = [](float power) {
            Words words(17, bits(0.5f));
            words[16] = bits(power);
            return words;
        };
        // D3DTS_VIEW, TEXTURE0, WORLD.
        for (const u32 transform : {2u, 16u, 256u}) {
            structure("transform " + std::to_string(transform), 44, 45,
                      {transform}, matrix(2.0f), matrix(3.0f), !P, !V);
        }
        structure("viewport", 47, 48, {},
                  {1, 2, 100, 90, bits(0.0f), bits(1.0f)},
                  {3, 4, 50, 40, bits(0.25f), bits(0.5f)}, !P, !V);
        structure("scissor", 75, 76, {}, {1, 2, 30, 40}, {5, 6, 70, 80}, !P, !V);
        structure("material", 49, 50, {}, material(1.0f), material(2.0f), !P, !V);
        structure("light", 51, 52, {3}, light(1, 5.0f), light(2, 6.0f), !P, V);
        structure("clip plane", 55, 56, {5}, {bits(1.0f), 0, 0, 0},
                  {0, bits(1.0f), 0, bits(2.0f)}, !P, !V);

        const auto value = [&](std::string name, std::vector<u32> selector,
                               usize set, usize get, u32 first, u32 second,
                               bool pixel, bool vertex) {
            all.push_back(
                {std::move(name),
                 [=, this](u32 variant) {
                     const u32 v = variant == 0 ? first : second;
                     if (selector.size() == 2) {
                         ok(set, {selector[0], selector[1], v});
                     } else if (selector.size() == 1) {
                         ok(set, {selector[0], v});
                     } else {
                         ok(set, {v});
                     }
                 },
                 [=, this] {
                     if (selector.size() == 2) {
                         return got(get, {selector[0], selector[1], OUT}, 1);
                     }
                     return selector.size() == 1
                                ? got(get, {selector[0], OUT}, 1)
                                : got(get, {OUT}, 1);
                 },
                 pixel, vertex});
        };
        // One of each: only pixel, only vertex, both, and the two that Learn's
        // lists leave out (vertex states in Direct3D 7).
        value("ZFUNC", {23}, 57, 58, 2, 3, P, !V);
        value("SRCBLEND", {19}, 57, 58, 5, 6, P, !V);
        value("COLORWRITEENABLE3", {192}, 57, 58, 1, 2, P, !V);
        value("CULLMODE", {22}, 57, 58, 1, 2, !P, V);
        value("AMBIENT", {139}, 57, 58, 1, 2, !P, V);
        value("FOGSTART", {36}, 57, 58, 1, 2, P, V);
        value("FOGENABLE", {28}, 57, 58, 0, 1, !P, V);
        value("NORMALIZENORMALS", {143}, 57, 58, 0, 1, !P, V);
        value("COLOROP of stage 7", {7, 1}, 67, 66, 4, 5, P, !V);
        value("CONSTANT of stage 0", {0, 32}, 67, 66, 4, 5, P, !V);
        value("TEXCOORDINDEX of stage 1", {1, 11}, 67, 66, 2, 3, P, V);
        value("MINFILTER of sampler 15", {15, 6}, 69, 68, 1, 2, P, !V);
        value("DMAPOFFSET of sampler 0", {0, 13}, 69, 68, 1, 2, !P, V);
        value("MINFILTER of a vertex sampler", {257, 6}, 69, 68, 1, 2, P, !V);
        value("current palette", {}, 73, 74, 1, 2, !P, !V);
        value("stream frequency", {1}, 102, 103, 0x80000001u, 0x80000002u, !P,
              !V);
        value("texture 15", {15}, 65, 64, textures_[0], textures_[1], !P, !V);
        value("vertex texture", {260}, 65, 64, textures_[0], textures_[1], !P,
              !V);
        value("vertex shader", {}, 92, 93, vertex_shaders_[0],
              vertex_shaders_[1], !P, V);
        value("pixel shader", {}, 107, 108, pixel_shaders_[0],
              pixel_shaders_[1], P, !V);
        value("indices", {}, 104, 105, index_buffers_[0], index_buffers_[1], !P,
              !V);
        value("declaration", {}, 87, 88, declarations_[0], declarations_[1], !P,
              V);
        value("FVF", {}, 89, 90, 0x42, 0x142, !P, V);
        all.push_back({"light enable",
                       [this](u32 variant) { ok(53, {4, variant}); },
                       [this] { return got(54, {4, OUT}, 1); }, !P, V});
        all.push_back({"N-patch mode",
                       [this](u32 variant) {
                           ok(79, {bits(static_cast<float>(variant) + 1.0f)});
                       },
                       [this] { return Words{call(80, {})}; }, !P, V});
        all.push_back({"stream source",
                       [this](u32 variant) {
                           ok(100, {2, vertex_buffers_[variant], 8,
                                    16 + 4 * variant});
                       },
                       [this] {
                           return got(101, {2, OUT, OUT + 4, OUT + 8}, 3);
                       },
                       !P, !V});
        // Two registers from 5 on.
        const auto constants = [&](std::string name, usize set, usize get,
                                   usize words, bool pixel) {
            all.push_back({std::move(name),
                           [=, this](u32 variant) {
                               write(Words(words, variant + 1));
                               ok(set, {5, IN, 2});
                           },
                           [=, this] { return got(get, {5, OUT, 2}, words); },
                           pixel, !pixel});
        };
        constants("vertex shader float constants", 94, 95, 8, false);
        constants("vertex shader integer constants", 96, 97, 8, false);
        constants("vertex shader boolean constants", 98, 99, 2, false);
        constants("pixel shader float constants", 109, 110, 8, true);
        constants("pixel shader integer constants", 111, 112, 8, true);
        constants("pixel shader boolean constants", 113, 114, 2, true);
        return all;
    }

    u32 device_{0};
    std::array<u32, 2> textures_{};
    std::array<u32, 2> vertex_buffers_{};
    std::array<u32, 2> index_buffers_{};
    std::array<u32, 2> vertex_shaders_{};
    std::array<u32, 2> pixel_shaders_{};
    std::array<u32, 2> declarations_{};
};

TEST_F(D3D9StateBlockTest, RecordingWritesTheBlockAndNotTheDevice) {
    for (const State& state : states()) {
        SCOPED_TRACE(state.name);
        state.set(1);
        const Words second = state.get();
        state.set(0);
        const Words first = state.get();
        ASSERT_NE(first, second);
        begin();
        state.set(0);
        state.set(1);  // The last value counts.
        EXPECT_EQ(state.get(), first);
        const u32 block = end();
        EXPECT_EQ(state.get(), first);
        EXPECT_EQ(apply(block), D3D_OK);
        EXPECT_EQ(state.get(), second);
        // Capture takes the device's present value into the same states.
        state.set(0);
        EXPECT_EQ(capture(block), D3D_OK);
        state.set(1);
        EXPECT_EQ(apply(block), D3D_OK);
        EXPECT_EQ(state.get(), first);
        EXPECT_EQ(invoke(D3D9InterfaceId::StateBlock, 2, {block}), 0u);
        EXPECT_EQ(state.get(), first);
    }
}

TEST_F(D3D9StateBlockTest, EachTypeHoldsItsOwnStates) {
    for (const State& state : states()) {
        for (const u32 type : {0u, kAll, kPixel, kVertex}) {
            SCOPED_TRACE(state.name + ", type " + std::to_string(type));
            state.set(0);
            const Words first = state.get();
            const u32 block = create(type);
            state.set(1);
            const Words second = state.get();
            EXPECT_EQ(apply(block), D3D_OK);
            const bool held = type == kAll || (type == kPixel && state.pixel) ||
                              (type == kVertex && state.vertex);
            EXPECT_EQ(state.get(), held ? first : second);
            EXPECT_EQ(invoke(D3D9InterfaceId::StateBlock, 2, {block}), 0u);
        }
    }
}

TEST_F(D3D9StateBlockTest, AStateNeverSetHasItsDefaultInTheBlock) {
    const std::array<u32, 3> blocks{create(kAll), create(kPixel),
                                    create(kVertex)};
    begin();
    ok(57, {27 /* ALPHABLENDENABLE */, 1});
    write(Words(16, bits(3.0f)));
    ok(44, {2 /* VIEW */, IN});
    const u32 recorded = end();
    EXPECT_EQ(capture(recorded), D3D_OK);

    const auto change = [&] {
        ok(57, {27, 1});
        ok(57, {22 /* CULLMODE */, 1});
        ok(67, {1, 11 /* TEXCOORDINDEX */, 0});
        ok(69, {0, 1 /* ADDRESSU */, 3});
        write(Words(16, bits(3.0f)));
        ok(44, {2, IN});
    };
    const auto is = [&](u32 blend, u32 cull, u32 index, u32 address,
                        float view) {
        EXPECT_EQ(got(58, {27, OUT}, 1), Words{blend});
        EXPECT_EQ(got(58, {22, OUT}, 1), Words{cull});
        EXPECT_EQ(got(66, {1, 11, OUT}, 1), Words{index});
        EXPECT_EQ(got(68, {0, 1, OUT}, 1), Words{address});
        EXPECT_EQ(got(45, {2, OUT}, 1), Words{bits(view)});
    };
    change();
    EXPECT_EQ(apply(blocks[0]), D3D_OK);
    is(0, 3 /* CULL_CCW */, 1, 1 /* WRAP */, 1.0f);
    change();
    EXPECT_EQ(apply(blocks[1]), D3D_OK);
    is(0, 1, 1, 1, 3.0f);
    change();
    EXPECT_EQ(apply(blocks[2]), D3D_OK);
    is(1, 3, 1, 3, 3.0f);
    change();
    EXPECT_EQ(apply(recorded), D3D_OK);
    is(0, 1, 0, 3, 1.0f);
}

TEST_F(D3D9StateBlockTest, ImmediateCallsChangeTheDeviceWhileRecording) {
    begin();
    Words twice(16, 0u);
    for (const usize n : {0u, 5u, 10u, 15u}) twice[n] = bits(2.0f);
    write(twice);
    ok(46, {2 /* VIEW */, IN});  // MultiplyTransform
    EXPECT_EQ(got(45, {2, OUT}, 16), twice);
    ok(77, {1});  // SetSoftwareVertexProcessing
    EXPECT_EQ(call(78, {}), 1u);
    write({1, 2});
    ok(62, {IN});  // SetClipStatus
    EXPECT_EQ(got(63, {OUT}, 2), (Words{1, 2}));
    const u32 block = end();
    Words identity(16, 0u);
    for (const usize n : {0u, 5u, 10u, 15u}) identity[n] = bits(1.0f);
    write(identity);
    ok(44, {2, IN});
    ok(77, {0});
    EXPECT_EQ(apply(block), D3D_OK);
    EXPECT_EQ(got(45, {2, OUT}, 16), identity);
    EXPECT_EQ(call(78, {}), 0u);
}

TEST_F(D3D9StateBlockTest, AViewportIsRecordedWithoutLookingAtTheTarget) {
    const Words large{0, 0, 4000, 3000, bits(0.0f), bits(1.0f)};
    const Words before = got(48, {OUT}, 6);
    begin();
    write(large);
    ok(47, {IN});
    EXPECT_EQ(got(48, {OUT}, 6), before);
    const u32 block = end();
    EXPECT_EQ(apply(block), D3D_OK);
    EXPECT_EQ(got(48, {OUT}, 6), large);
}

TEST_F(D3D9StateBlockTest, RefusalsAndWhatTheyLeaveInTheOutput) {
    const auto refused = [&](usize slot, std::initializer_list<u32> args,
                             u32 left) {
        ASSERT_TRUE(memory_.write_u32(OUT, FILL).is_ok());
        EXPECT_EQ(call(slot, args), D3DERR_INVALIDCALL);
        EXPECT_EQ(word(OUT), left);
    };
    refused(61, {OUT}, FILL);  // EndStateBlock without BeginStateBlock
    refused(59, {4, OUT}, 0u);
    refused(59, {5, OUT}, 0u);
    refused(59, {kAll, 0}, FILL);
    const u32 block = create(kAll);
    begin();
    EXPECT_EQ(call(60, {}), D3DERR_INVALIDCALL);
    refused(59, {kAll, OUT}, FILL);
    EXPECT_EQ(capture(block), D3DERR_INVALIDCALL);
    EXPECT_EQ(apply(block), D3DERR_INVALIDCALL);
    // Without a place for the block the recording ends all the same.
    refused(61, {0}, FILL);
    refused(61, {OUT}, FILL);
    // A block that nothing was recorded into works.
    begin();
    const u32 empty = end();
    EXPECT_EQ(capture(empty), D3D_OK);
    EXPECT_EQ(apply(empty), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::StateBlock, 2, {empty}), 0u);
}

TEST_F(D3D9StateBlockTest, StreamsKeepOffsetAndStrideWithoutABuffer) {
    const u32 a = vertex_buffers_[0];
    const u32 b = vertex_buffers_[1];
    const auto stream = [&] {
        return got(101, {1, OUT, OUT + 4, OUT + 8}, 3);
    };
    begin();
    ok(100, {1, b, 8, 20});
    const u32 recorded = end();
    ok(100, {1, a, 4, 16});
    EXPECT_EQ(apply(recorded), D3D_OK);
    EXPECT_EQ(stream(), (Words{b, 8, 20}));
    // Capture takes the buffer and the stride; the offset stays the block's.
    ok(100, {1, a, 4, 16});
    EXPECT_EQ(capture(recorded), D3D_OK);
    ok(100, {1, b, 12, 24});
    EXPECT_EQ(apply(recorded), D3D_OK);
    EXPECT_EQ(stream(), (Words{a, 8, 16}));

    begin();
    ok(100, {1, 0, 8, 20});
    const u32 null = end();
    ok(100, {1, a, 4, 16});
    EXPECT_EQ(apply(null), D3D_OK);
    EXPECT_EQ(stream(), (Words{0, 4, 16}));
    ok(100, {1, a, 4, 16});
    ok(100, {1, 0, 0, 0});
    EXPECT_EQ(stream(), (Words{0, 4, 16}));

    ok(100, {1, b, 8, 20});
    const u32 all = create(kAll);
    ok(100, {1, a, 4, 16});
    EXPECT_EQ(capture(all), D3D_OK);
    ok(100, {1, b, 12, 24});
    EXPECT_EQ(apply(all), D3D_OK);
    EXPECT_EQ(stream(), (Words{a, 8, 16}));
}

TEST_F(D3D9StateBlockTest, FvfAndDeclarationAreOneState) {
    const u32 decl = declarations_[1];
    const auto format = [&] {
        const u32 fvf = got(90, {OUT}, 1)[0];
        return Words{fvf, got(88, {OUT}, 1)[0]};
    };
    // Recorded: the last of the two calls counts.
    begin();
    ok(89, {0x42});
    ok(87, {decl});
    const u32 ends_with_declaration = end();
    begin();
    ok(87, {decl});
    ok(89, {0x42});
    const u32 ends_with_fvf = end();
    EXPECT_EQ(apply(ends_with_declaration), D3D_OK);
    EXPECT_EQ(format()[1], decl);
    EXPECT_EQ(apply(ends_with_fvf), D3D_OK);
    EXPECT_EQ(format()[0], 0x42u);
    EXPECT_NE(format()[1], decl);
    // A null declaration and FVF 0 are recorded and then not applied.
    begin();
    ok(87, {0});
    const u32 null_declaration = end();
    begin();
    ok(89, {0});
    const u32 no_fvf = end();
    EXPECT_EQ(apply(null_declaration), D3D_OK);
    EXPECT_EQ(format()[0], 0x42u);
    ok(87, {decl});
    EXPECT_EQ(apply(no_fvf), D3D_OK);
    EXPECT_EQ(format()[1], decl);
    // Set directly, a null declaration leaves neither.
    ok(89, {0x42});
    ok(87, {0});
    EXPECT_EQ(format(), (Words{0, 0}));
}

TEST_F(D3D9StateBlockTest, ConstantsAreHeldRegisterByRegister) {
    const auto fill = [&](u32 value) {
        write(Words(24, value));
        ok(94, {4, IN, 6});
    };
    const auto first_of_each = [&] {
        const Words all = got(95, {4, OUT, 6}, 24);
        Words firsts;
        for (usize reg = 0; reg < 6; ++reg) firsts.push_back(all[reg * 4]);
        return firsts;
    };
    fill(2);
    begin();
    write(Words(12, 3));
    ok(94, {5, IN, 3});
    write(Words(4, 5));
    ok(94, {6, IN, 1});
    const u32 block = end();
    EXPECT_EQ(first_of_each(), Words(6, 2));
    EXPECT_EQ(apply(block), D3D_OK);
    EXPECT_EQ(first_of_each(), (Words{2, 3, 5, 3, 2, 2}));
    fill(8);
    EXPECT_EQ(capture(block), D3D_OK);
    fill(11);
    EXPECT_EQ(apply(block), D3D_OK);
    EXPECT_EQ(first_of_each(), (Words{11, 8, 8, 8, 11, 11}));
}

TEST_F(D3D9StateBlockTest, NullObjectsAreAppliedAsWell) {
    struct Binding {
        const char* name;
        usize set;
        usize get;
        u32 object;
    };
    for (const Binding& binding :
         {Binding{"vertex shader", 92, 93, vertex_shaders_[0]},
          Binding{"pixel shader", 107, 108, pixel_shaders_[0]},
          Binding{"indices", 104, 105, index_buffers_[0]}}) {
        SCOPED_TRACE(binding.name);
        ok(binding.set, {0});
        const u32 created = create(kAll);
        begin();
        ok(binding.set, {0});
        const u32 recorded = end();
        for (const u32 block : {created, recorded}) {
            ok(binding.set, {binding.object});
            EXPECT_EQ(apply(block), D3D_OK);
            EXPECT_EQ(got(binding.get, {OUT}, 1), Words{0u});
        }
    }
}

TEST_F(D3D9StateBlockTest, ABlockKeepsItsObjects) {
    // Release of what only the block holds, and Apply binds it again.
    begin();
    ok(65, {0, textures_[0]});
    const u32 block = end();
    EXPECT_EQ(invoke(D3D9InterfaceId::Texture, 2, {textures_[0]}), 1u);
    ok(65, {0, textures_[1]});
    EXPECT_EQ(apply(block), D3D_OK);
    EXPECT_EQ(got(64, {0, OUT}, 1), Words{textures_[0]});
    EXPECT_EQ(invoke(D3D9InterfaceId::Texture, 2, {textures_[0]}), 2u);
    ok(65, {0, 0});
    // The block's was the last reference: the texture goes with it.
    EXPECT_EQ(invoke(D3D9InterfaceId::StateBlock, 2, {block}), 0u);
    EXPECT_EQ(call(65, {0, textures_[0]}), D3DERR_INVALIDCALL);

    // Recording another object over the first gives the first one up.
    const u32 texture = made(23, {4, 4, 1, 0, 21, 1, OUT, 0});
    begin();
    ok(65, {0, texture});
    EXPECT_EQ(invoke(D3D9InterfaceId::Texture, 2, {texture}), 1u);
    ok(65, {0, textures_[1]});
    EXPECT_EQ(call(65, {0, texture}), D3DERR_INVALIDCALL);
    (void)end();
}

TEST_F(D3D9StateBlockTest, TheDeviceGivesUpAnUnfinishedRecording) {
    begin();
    ok(65, {0, textures_[0]});
    EXPECT_EQ(invoke(D3D9InterfaceId::Texture, 1, {textures_[0]}), 3u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 2, {device_}), 0u);
    EXPECT_EQ(invoke(D3D9InterfaceId::Texture, 1, {textures_[0]}), 3u);
}

TEST_F(D3D9StateBlockTest, GettingAShaderAddsAReference) {
    for (const auto& [set, get, iface, shader] :
         {std::tuple{92u, 93u, D3D9InterfaceId::VertexShader,
                     vertex_shaders_[0]},
          std::tuple{107u, 108u, D3D9InterfaceId::PixelShader,
                     pixel_shaders_[0]}}) {
        ok(set, {shader});
        const u32 before = invoke(iface, 1, {shader});
        EXPECT_EQ(got(get, {OUT}, 1), Words{shader});
        EXPECT_EQ(invoke(iface, 1, {shader}), before + 2);
    }
}

TEST_F(D3D9StateBlockTest, RecordingALightCreatesItOnTheDevice) {
    // No light yet: both getters refuse and leave the output alone.
    for (const usize slot : {52u, 54u}) {
        ASSERT_TRUE(memory_.write_u32(OUT, FILL).is_ok());
        EXPECT_EQ(call(slot, {7, OUT}), D3DERR_INVALIDCALL);
        EXPECT_EQ(word(OUT), FILL);
    }
    begin();
    Words light(26, 0u);
    light[0] = 1;  // D3DLIGHT_POINT
    light[19] = bits(5.0f);
    write(light);
    ok(51, {7, IN});
    ok(53, {8, 1});
    const u32 block = end();
    for (const u32 index : {7u, 8u}) {
        const Words now = got(52, {index, OUT}, 26);
        EXPECT_EQ(now[0], 3u);  // D3DLIGHT_DIRECTIONAL
        EXPECT_EQ(now[1], bits(1.0f));
        EXPECT_EQ(now[18], bits(1.0f));  // Direction.z
        EXPECT_EQ(now[19], bits(0.0f));
        EXPECT_EQ(got(54, {index, OUT}, 1), Words{0u});
    }
    EXPECT_EQ(apply(block), D3D_OK);
    EXPECT_EQ(got(52, {7, OUT}, 26), light);
    EXPECT_EQ(got(54, {7, OUT}, 1), Words{0u});
    EXPECT_EQ(got(54, {8, OUT}, 1), Words{128u});
    // Learn (Capture): a light made after the block is not added to it.
    const u32 all = create(kAll);
    ok(53, {9, 1});
    EXPECT_EQ(capture(all), D3D_OK);
    ok(53, {9, 0});
    EXPECT_EQ(apply(all), D3D_OK);
    EXPECT_EQ(got(54, {9, OUT}, 1), Words{0u});
}

TEST_F(D3D9StateBlockTest, ResetLeavesBlocksAndARecordingAlone) {
    ok(57, {27 /* ALPHABLENDENABLE */, 1});
    const u32 all = create(kAll);
    begin();
    ok(57, {27, 1});
    write_present_parameters(320, 240);
    ok(16, {static_cast<u32>(PRESENT_ADDR)});
    EXPECT_EQ(got(58, {27, OUT}, 1), Words{0u});
    const u32 recorded = end();
    for (const u32 block : {all, recorded}) {
        ok(57, {27, 0});
        EXPECT_EQ(apply(block), D3D_OK);
        EXPECT_EQ(got(58, {27, OUT}, 1), Words{1u});
    }
}
