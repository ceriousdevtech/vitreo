/// @file test_d3d9_shaders.cpp
/// @brief Programmable vertex and pixel shaders.
///        Part of the D3D9 frontend contract tests (see test_d3d9.cpp).

#include "d3d9_test_fixture.hpp"

#include <array>
#include <cstring>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using vitreo::winapi::d3d9_test::D3D9ManagerTest;

// =============================================================================
// Programmable shaders
// =============================================================================

TEST_F(D3D9ManagerTest, SetShaderRejectsAPointerItDidNotHandOut) {
    const auto [factory, device] = create_device();
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 92, {device, 0x1234}),
              D3DERR_INVALIDCALL);
    // Unbinding always succeeds and reads back as null.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 92, {device, 0}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 93,
                     {device, static_cast<u32>(SCRATCH_ADDR + 0x400)}),
              D3D_OK);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x400).value(), 0u);
}

TEST_F(D3D9ManagerTest, CreateVertexShaderTranslatesAndRoundTripsItsFunction) {
    const auto [factory, device] = create_device();
    const std::vector<u32> tokens = simple_vertex_shader_tokens();
    write_shader_bytecode(SHADER_ADDR, tokens);

    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 91,
                     {device, static_cast<u32>(SHADER_ADDR),
                      static_cast<u32>(SCRATCH_ADDR)}),
              D3D_OK);
    const u32 shader = memory_.read_u32(SCRATCH_ADDR).value();
    ASSERT_NE(shader, 0u);

    // GetFunction with a null buffer is the documented size query.
    ASSERT_TRUE(memory_.write_u32(SCRATCH_ADDR + 0x100, 0).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::VertexShader, 4,
                     {shader, 0, static_cast<u32>(SCRATCH_ADDR + 0x100)}),
              D3D_OK);
    const u32 size = memory_.read_u32(SCRATCH_ADDR + 0x100).value();
    EXPECT_EQ(size, tokens.size() * sizeof(u32));

    // And with a buffer, it returns exactly what the guest supplied.
    EXPECT_EQ(invoke(D3D9InterfaceId::VertexShader, 4,
                     {shader, static_cast<u32>(SCRATCH_ADDR + 0x200),
                      static_cast<u32>(SCRATCH_ADDR + 0x100)}),
              D3D_OK);
    for (usize i = 0; i < tokens.size(); ++i) {
        EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR + 0x200 + i * 4).value(),
                  tokens[i])
            << "token " << i;
    }

    // A buffer too small for the function is rejected rather than truncated.
    ASSERT_TRUE(memory_.write_u32(SCRATCH_ADDR + 0x100, 4).is_ok());
    EXPECT_EQ(invoke(D3D9InterfaceId::VertexShader, 4,
                     {shader, static_cast<u32>(SCRATCH_ADDR + 0x200),
                      static_cast<u32>(SCRATCH_ADDR + 0x100)}),
              D3DERR_INVALIDCALL);
}

TEST_F(D3D9ManagerTest, CreateShaderRejectsBytecodeForTheOtherStage) {
    const auto [factory, device] = create_device();
    write_shader_bytecode(SHADER_ADDR, simple_vertex_shader_tokens());
    // A vertex shader handed to CreatePixelShader.
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 106,
                     {device, static_cast<u32>(SHADER_ADDR),
                      static_cast<u32>(SCRATCH_ADDR)}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR).value(), 0u);
}

TEST_F(D3D9ManagerTest, CreateShaderRefusesBytecodeItCannotTranslate) {
    const auto [factory, device] = create_device();
    // vs_3_0 with an `if` -- flow control has no translation.
    const std::vector<u32> tokens{
        0xFFFE0300u,
        31u | (2u << 24), 0u, 0x80000000u,          // dcl_position v0
        40u | (1u << 24), 0x80000000u | (2u << 11), // if c0
        0x0000FFFFu,
    };
    write_shader_bytecode(SHADER_ADDR, tokens);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 91,
                     {device, static_cast<u32>(SHADER_ADDR),
                      static_cast<u32>(SCRATCH_ADDR)}),
              E_NOTIMPL_D3D);
    EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR).value(), 0u);
}

TEST_F(D3D9ManagerTest, ProgrammableDrawUsesTheTranslatedShaderPair) {
    const auto [factory, device] = create_device();
    const u32 vertex_shader = create_vertex_shader(device);
    const u32 pixel_shader = create_pixel_shader(device);
    ASSERT_NE(vertex_shader, 0u);
    ASSERT_NE(pixel_shader, 0u);

    // The shader declares position at v0 and texcoord0 at v3, so the layout
    // must follow the shader's register numbers, not the FVF's element order.
    (void)bind_triangle_stream(device, 0x002 | 0x100);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 92, {device, vertex_shader}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 107, {device, pixel_shader}),
              D3D_OK);

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}), D3D_OK);
    ASSERT_EQ(backend_.record.draws, 1u);

    const auto& desc = backend_.record.last_pipeline_desc;
    EXPECT_EQ(desc.vertex_entry_point, "sm3_vertex");
    EXPECT_EQ(desc.fragment_entry_point, "sm3_fragment");
    ASSERT_EQ(desc.vertex_attributes.size(), 2u);
    EXPECT_EQ(desc.vertex_attributes[0].shader_location, 0u);
    EXPECT_EQ(desc.vertex_attributes[0].offset, 0u);
    EXPECT_EQ(desc.vertex_attributes[1].shader_location, 3u);
    EXPECT_EQ(desc.vertex_attributes[1].offset, 12u);
    // Neither generated shader is the fixed-function one.
    EXPECT_EQ(desc.vertex_shader_msl.find("ff_vertex"), std::string::npos);
}

TEST_F(D3D9ManagerTest, ProgrammableVsWithFfPsKeepsDeclarationRegisterSlots) {
    // Learn: a VS input register is bound through the vertex declaration, not
    // remapped to sequential FVF order. A declaration + vs without a PS still
    // uses the dcl vn indices (here v0 and v3) on the Metal descriptor.
    const auto [factory, device] = create_device();
    const u32 vertex_shader = create_vertex_shader(device);
    ASSERT_NE(vertex_shader, 0u);

    struct Element {
        u16 stream;
        u16 offset;
        u8 type;
        u8 method;
        u8 usage;
        u8 usage_index;
    };
    const Element elements[] = {
        {0, 0, 2, 0, 0, 0},   // FLOAT3 POSITION0
        {0, 12, 1, 0, 5, 0},  // FLOAT2 TEXCOORD0
        {0xFF, 0, 0, 0, 0, 0},
    };
    ASSERT_TRUE(memory_.write_bytes(
        SCRATCH_ADDR + 0x700, reinterpret_cast<const Byte*>(elements),
        sizeof(elements)).is_ok());
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 86,
                     {device, static_cast<u32>(SCRATCH_ADDR + 0x700),
                      static_cast<u32>(SCRATCH_ADDR + 0x780)}), D3D_OK);
    const u32 declaration = memory_.read_u32(SCRATCH_ADDR + 0x780).value();
    ASSERT_NE(declaration, 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 26,
                     {device, 20u * 3u, 0, 0, 0,
                      static_cast<u32>(SCRATCH_ADDR + 0x784), 0}), D3D_OK);
    const u32 buffer = memory_.read_u32(SCRATCH_ADDR + 0x784).value();
    ASSERT_NE(buffer, 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 87, {device, declaration}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 100,
                     {device, 0, buffer, 0, 20}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 92, {device, vertex_shader}),
              D3D_OK);

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}), D3D_OK);
    ASSERT_EQ(backend_.record.draws, 1u);

    const auto& desc = backend_.record.last_pipeline_desc;
    EXPECT_EQ(desc.vertex_entry_point, "sm3_vertex");
    EXPECT_EQ(desc.fragment_entry_point, "ff_fragment");
    ASSERT_EQ(desc.vertex_attributes.size(), 2u);
    EXPECT_EQ(desc.vertex_attributes[0].shader_location, 0u);
    EXPECT_EQ(desc.vertex_attributes[0].offset, 0u);
    EXPECT_EQ(desc.vertex_attributes[1].shader_location, 3u);
    EXPECT_EQ(desc.vertex_attributes[1].offset, 12u);
}

TEST_F(D3D9ManagerTest, ProgrammableDrawDisablesStaticallyAbsentMrtOutputs) {
    const auto [factory, device] = create_device();
    const u32 vertex_shader = create_vertex_shader(device);
    const u32 pixel_shader = create_pixel_shader(device);
    (void)factory;
    (void)bind_triangle_stream(device, 0x002 | 0x100);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 92, {device, vertex_shader}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 107, {device, pixel_shader}),
              D3D_OK);

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}), D3D_OK);

    const auto& masks = backend_.record.last_pipeline_desc.color_write_masks;
    EXPECT_EQ(masks[0], 0xFu);
    EXPECT_EQ(masks[1], 0u);
    EXPECT_EQ(masks[2], 0u);
    EXPECT_EQ(masks[3], 0u);
}

TEST_F(D3D9ManagerTest, ProgrammableDrawUploadsTheShaderConstantFile) {
    const auto [factory, device] = create_device();
    const u32 vertex_shader = create_vertex_shader(device);
    const u32 pixel_shader = create_pixel_shader(device);
    (void)bind_triangle_stream(device, 0x002 | 0x100);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 92, {device, vertex_shader}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 107, {device, pixel_shader}),
              D3D_OK);

    // The vertex shader reads c0..c3 for its m4x4.
    const std::array<float, 16> constants{
        1, 0, 0, 0, 0, 2, 0, 0, 0, 0, 3, 0, 4, 5, 6, 1};
    ASSERT_TRUE(memory_.write_bytes(
        SCRATCH_ADDR + 0x700,
        reinterpret_cast<const Byte*>(constants.data()),
        sizeof(constants)).is_ok());
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 94,
                     {device, 0, static_cast<u32>(SCRATCH_ADDR + 0x700), 4}),
              D3D_OK);

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}), D3D_OK);

    const std::vector<u8>& uploaded =
        backend_.record.draw_vertex_constants.front();
    ASSERT_EQ(uploaded.size(), sizeof(constants));
    std::array<float, 16> read_back{};
    std::memcpy(read_back.data(), uploaded.data(), sizeof(read_back));
    EXPECT_EQ(read_back, constants);
}

TEST_F(D3D9ManagerTest, ProgrammableDrawRejectsAnFvfMissingADeclaredInput) {
    const auto [factory, device] = create_device();
    const u32 vertex_shader = create_vertex_shader(device);
    const u32 pixel_shader = create_pixel_shader(device);
    // No texture coordinate, but the shader declares one.
    (void)bind_triangle_stream(device, 0x002 | 0x040);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 92, {device, vertex_shader}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 107, {device, pixel_shader}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}),
              D3DERR_INVALIDCALL);
    EXPECT_EQ(backend_.record.draws, 0u);
}

TEST_F(D3D9ManagerTest, DrawWithVertexShaderUsesFixedFunctionPixel) {
    const auto [factory, device] = create_device();
    const u32 vertex_shader = create_vertex_shader(device);
    ASSERT_NE(vertex_shader, 0u);
    (void)bind_triangle_stream(device, 0x002 | 0x100);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 92, {device, vertex_shader}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    EXPECT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}), D3D_OK);
    EXPECT_EQ(backend_.record.draws, 1u);
    EXPECT_NE(backend_.record.last_pipeline_desc.vertex_shader_msl.find(
                  "Sm3Varyings"),
              std::string::npos);
    EXPECT_NE(backend_.record.last_pipeline_desc.fragment_shader_msl.find(
                  "ff_fragment"),
              std::string::npos);
}

TEST_F(D3D9ManagerTest, ADepthWritingPixelShaderDrawsWithoutADepthSurface) {
    // Learn, SetDepthStencilSurface: null disables the depth-stencil
    // operation. The shader still draws its color.
    const auto reg = [](u32 type) {
        return ((type & 0x7u) << 28) | (((type >> 3) & 0x3u) << 11);
    };
    constexpr u32 DST_MASK = 0x80000000u | (0xFu << 16);
    constexpr u32 SRC = 0x80000000u | (0xE4u << 16);
    const std::vector<u32> tokens{
        0xFFFF0300u,
        1u | (2u << 24), DST_MASK | reg(0), SRC | reg(2),              // mov r0, c0
        5u | (3u << 24), DST_MASK | reg(9), SRC | reg(0), SRC | reg(0), // mul oDepth, r0, r0
        1u | (2u << 24), DST_MASK | reg(8), SRC | reg(0),              // mov oC0, r0
        0x0000FFFFu,
    };
    for (const bool depth : {false, true}) {
        const auto [factory, device] = create_device(depth);
        write_shader_bytecode(SHADER_ADDR, tokens);
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 106,
                         {device, static_cast<u32>(SHADER_ADDR),
                          static_cast<u32>(SCRATCH_ADDR + 0x820)}),
                  D3D_OK);
        const u32 shader = memory_.read_u32(SCRATCH_ADDR + 0x820).value();
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 107, {device, shader}),
                  D3D_OK);
        ASSERT_NE(bind_triangle_stream(device, 0x002), 0u);
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}),
                  D3D_OK);
        const auto& pipeline = backend_.record.last_pipeline_desc;
        const std::string& msl = pipeline.fragment_shader_msl;
        EXPECT_EQ(pipeline.depth_attachment, depth);
        EXPECT_EQ(msl.find("[[depth(any)]]") != std::string::npos, depth)
            << msl;
        EXPECT_EQ(msl.find("out.depth = ") != std::string::npos, depth) << msl;
        EXPECT_NE(msl.find("out.color = "), std::string::npos) << msl;
    }
}

TEST_F(D3D9ManagerTest, ALodBiasThatIsNoNumberIsNoBias) {
    // SetSamplerState takes MIPMAPLODBIAS as the bits of a float and refuses
    // none: -1 stored as an integer is a NaN, and an infinity is as valid.
    const auto [factory, device] = create_device();
    (void)bind_triangle_stream(device, 0x002 | 0x040 | 0x100);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 23,
                     {device, 4, 4, 1, 0, 21, 1,
                      static_cast<u32>(SCRATCH_ADDR + 0x500), 0}),
              D3D_OK);
    const u32 texture = memory_.read_u32(SCRATCH_ADDR + 0x500).value();
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65, {device, 0, texture}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    const std::array<std::pair<u32, float>, 4> cases{{
        {0xFFFFFFFFu, 0.0f},   // NaN
        {0x7F800000u, 16.0f},  // +infinity
        {0xFF800000u, -16.0f}, // -infinity
        {0xBF800000u, -1.0f},
    }};
    for (const auto& [bits, bias] : cases) {
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69,
                         {device, 0, 8 /* MIPMAPLODBIAS */, bits}),
                  D3D_OK);
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}),
                  D3D_OK);
        EXPECT_EQ(backend_.record.draw_calls.back().samplers[0].lod_bias, bias)
            << std::hex << bits;
        // The guest reads back what it stored.
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 68,
                         {device, 0, 8, static_cast<u32>(SCRATCH_ADDR)}),
                  D3D_OK);
        EXPECT_EQ(memory_.read_u32(SCRATCH_ADDR).value(), bits);
    }
}

TEST_F(D3D9ManagerTest, MaxAnisotropyLimitsOnlyTheAnisotropicFilter) {
    // Learn, D3DSAMP_MAXANISOTROPY: the limit of D3DTEXF_ANISOTROPIC. A
    // sampler that keeps it from another texture still filters linearly.
    const auto [factory, device] = create_device();
    (void)bind_triangle_stream(device, 0x002 | 0x040 | 0x100);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 23,
                     {device, 4, 4, 1, 0, 21, 1,
                      static_cast<u32>(SCRATCH_ADDR + 0x500), 0}),
              D3D_OK);
    const u32 texture = memory_.read_u32(SCRATCH_ADDR + 0x500).value();
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65, {device, 0, texture}),
              D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    constexpr u32 kPoint = 1, kLinear = 2, kAnisotropic = 3;
    struct Case {
        u32 min_filter, mag_filter, limit, expected;
    };
    for (const Case& c : {Case{kLinear, kLinear, 16, 1},
                          Case{kPoint, kPoint, 16, 1},
                          Case{kAnisotropic, kLinear, 16, 16},
                          Case{kAnisotropic, kAnisotropic, 4, 4},
                          Case{kLinear, kAnisotropic, 8, 1},
                          Case{kAnisotropic, kLinear, 0, 1}}) {
        const std::array<std::pair<u32, u32>, 3> states{{
            {6 /* MINFILTER */, c.min_filter},
            {5 /* MAGFILTER */, c.mag_filter},
            {10 /* MAXANISOTROPY */, c.limit},
        }};
        for (const auto& [state, value] : states) {
            ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69,
                             {device, 0, state, value}),
                      D3D_OK);
        }
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}),
                  D3D_OK);
        EXPECT_EQ(backend_.record.draw_calls.back().samplers[0].max_anisotropy,
                  c.expected)
            << c.min_filter << ' ' << c.mag_filter << ' ' << c.limit;
    }
}

TEST_F(D3D9ManagerTest, EveryPassComputesTheSameVertexPosition) {
    // A game draws geometry again with another shader and D3DCMP_LESSEQUAL or
    // D3DCMP_EQUAL against the depth of the first pass, fixed function and
    // shaders mixed. Each pipeline computes the position to the same bits.
    const auto [factory, device] = create_device();
    const u32 vertex_shader = create_vertex_shader(device);
    const u32 pixel_shader = create_pixel_shader(device);
    (void)bind_triangle_stream(device, 0x002 | 0x100);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    for (const u32 vs : {0u, vertex_shader}) {
        for (const u32 ps : {0u, pixel_shader}) {
            ASSERT_EQ(invoke(D3D9InterfaceId::Device, 92, {device, vs}), D3D_OK);
            ASSERT_EQ(invoke(D3D9InterfaceId::Device, 107, {device, ps}), D3D_OK);
            ASSERT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}), D3D_OK);
            const auto& desc = backend_.record.last_pipeline_desc;
            EXPECT_TRUE(desc.preserve_invariance) << vs << " " << ps;
            EXPECT_NE(desc.vertex_shader_msl.find("float4 position [[position, invariant]];"),
                      std::string::npos)
                << vs << " " << ps << "\n" << desc.vertex_shader_msl;
        }
    }
}

TEST_F(D3D9ManagerTest, AShaderAtAReleasedShadersAddressIsItsOwn) {
    // COM: a pointer is an object's identity only while the object lives. A
    // scene that releases its shaders and creates others gets the addresses
    // back, and each draw runs the shader that is there now.
    const auto [factory, device] = create_device();
    (void)bind_triangle_stream(device, 0x002 | 0x100);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    const std::vector<u32> vertex = simple_vertex_shader_tokens();
    const std::vector<u32> pixel = simple_pixel_shader_tokens();
    std::vector<u32> other_vertex = vertex, other_pixel = pixel;
    other_vertex[other_vertex.size() - 2] ^= 0xE4u << 16;  // mov oT0, v3.x
    other_pixel[other_pixel.size() - 2] ^= 0xE4u << 16;    // mov oC0, v0.x
    const auto draw_with = [&](const std::vector<u32>& vs, const std::vector<u32>& ps,
                               std::array<u32, 2>& objects) {
        const std::array<const std::vector<u32>*, 2> tokens{&vs, &ps};
        for (u32 i = 0; i < 2; ++i) {
            const u32 create = i == 0 ? 91 : 106, set = i == 0 ? 92 : 107;
            write_shader_bytecode(SHADER_ADDR, *tokens[i]);
            ASSERT_EQ(invoke(D3D9InterfaceId::Device, create,
                             {device, static_cast<u32>(SHADER_ADDR),
                              static_cast<u32>(SCRATCH_ADDR + 0x820)}),
                      D3D_OK);
            objects[i] = memory_.read_u32(SCRATCH_ADDR + 0x820).value();
            ASSERT_EQ(invoke(D3D9InterfaceId::Device, set, {device, objects[i]}), D3D_OK);
        }
        ASSERT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}), D3D_OK);
        mgr_.d3d9_cs_drain();
        for (u32 i = 0; i < 2; ++i) {
            ASSERT_EQ(invoke(D3D9InterfaceId::Device, i == 0 ? 92 : 107, {device, 0}), D3D_OK);
        }
        // Last created, first released: the next pair takes the same places.
        ASSERT_EQ(invoke(D3D9InterfaceId::PixelShader, 2, {objects[1]}), 0u);
        ASSERT_EQ(invoke(D3D9InterfaceId::VertexShader, 2, {objects[0]}), 0u);
    };
    std::array<u32, 2> first{}, second{}, third{};
    draw_with(vertex, pixel, first);
    const u32 created = backend_.record.pipelines_created;
    const auto before = backend_.record.last_pipeline_desc;
    draw_with(other_vertex, pixel, second);
    ASSERT_EQ(second, first) << "the test needs the addresses to be reused";
    EXPECT_EQ(backend_.record.pipelines_created, created + 1);
    EXPECT_NE(backend_.record.last_pipeline_desc.vertex_shader_msl, before.vertex_shader_msl);
    EXPECT_NE(backend_.record.last_pipeline_desc.cache_key, before.cache_key);
    draw_with(vertex, other_pixel, second);
    EXPECT_EQ(backend_.record.pipelines_created, created + 2);
    EXPECT_NE(backend_.record.last_pipeline_desc.fragment_shader_msl, before.fragment_shader_msl);
    // The first pair again: the same code is the same pipeline.
    draw_with(vertex, pixel, third);
    EXPECT_EQ(backend_.record.pipelines_created, created + 2);
}

TEST_F(D3D9ManagerTest, AChangingLodBiasIsNotAnotherShader) {
    // Learn, D3DSAMP_MIPMAPLODBIAS: a state of the sampler. A texture that
    // fades in a newly loaded mip changes it for every draw, so the shader
    // reads it with its constants.
    const auto reg = [](u32 type) {
        return ((type & 0x7u) << 28) | (((type >> 3) & 0x3u) << 11);
    };
    constexpr u32 DST_MASK = 0x80000000u | (0xFu << 16);
    constexpr u32 SRC = 0x80000000u | (0xE4u << 16);
    const std::vector<u32> tokens{
        0xFFFF0300u,
        31u | (2u << 24), 0x80000000u | (2u << 27), DST_MASK | reg(10) | 6u, // dcl_2d s6
        66u | (3u << 24), DST_MASK | reg(0), SRC | reg(2), SRC | reg(10) | 6u, // texld r0, c0, s6
        1u | (2u << 24), DST_MASK | reg(8), SRC | reg(0),                      // mov oC0, r0
        0x0000FFFFu,
    };
    const auto [factory, device] = create_device();
    write_shader_bytecode(SHADER_ADDR, tokens);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 106,
                     {device, static_cast<u32>(SHADER_ADDR),
                      static_cast<u32>(SCRATCH_ADDR + 0x820)}),
              D3D_OK);
    const u32 shader = memory_.read_u32(SCRATCH_ADDR + 0x820).value();
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 107, {device, shader}), D3D_OK);
    ASSERT_NE(bind_triangle_stream(device, 0x002), 0u);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    const auto draw_with = [&](u32 sampler, float bias) {
        EXPECT_EQ(invoke(D3D9InterfaceId::Device, 69,
                         {device, sampler, 8 /* MIPMAPLODBIAS */,
                          vitreo::winapi::d3d9_test::test_f32_bits(bias)}),
                  D3D_OK);
        EXPECT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}),
                  D3D_OK);
    };
    draw_with(6, 0.0f);
    draw_with(3, 0.75f);  // a sampler the shader does not read
    EXPECT_EQ(backend_.record.pipelines_created, 1u);
    EXPECT_EQ(backend_.record.last_pipeline_desc.fragment_shader_msl.find(
                  "sampler_lod_biases"),
              std::string::npos);
    const usize unbiased = backend_.record.draw_fragment_constants.back().size();

    for (const float bias : {2.0f, 1.5f, 1.25f, -0.5f}) {
        draw_with(6, bias);
        const std::vector<u8>& constants =
            backend_.record.draw_fragment_constants.back();
        ASSERT_EQ(constants.size(), unbiased + 16 * sizeof(float));
        std::array<float, 16> biases{};
        std::memcpy(biases.data(), constants.data() + unbiased, sizeof(biases));
        EXPECT_EQ(biases[6], bias);
        EXPECT_EQ(biases[0], 0.0f);
    }
    EXPECT_EQ(backend_.record.pipelines_created, 2u);
    EXPECT_NE(backend_.record.last_pipeline_desc.fragment_shader_msl.find(
                  "cb.sampler_lod_biases[1].z"),
              std::string::npos);
}

TEST_F(D3D9ManagerTest, TexturedDrawBindsTheTextureAndItsSamplerState) {
    const auto [factory, device] = create_device();
    const u32 vertex_buffer = bind_triangle_stream(device, 0x002 | 0x040 | 0x100);
    (void)vertex_buffer;
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 23,
                     {device, 4, 4, 1, 0, 21, 1,
                      static_cast<u32>(SCRATCH_ADDR + 0x500), 0}),
              D3D_OK);
    const u32 texture = memory_.read_u32(SCRATCH_ADDR + 0x500).value();
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 65, {device, 0, texture}),
              D3D_OK);
    // ADDRESSU = MIRRORONCE, ADDRESSW = CLAMP, MAGFILTER = LINEAR,
    // BORDERCOLOR = opaque white, MIPMAPLODBIAS = 2.25f.
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69, {device, 0, 1, 5}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69, {device, 0, 3, 3}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69, {device, 0, 5, 2}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69,
                     {device, 0, 4, 0xFFFFFFFFu}),
              D3D_OK);
    const float lod_bias = 2.25f;
    u32 lod_bias_bits = 0;
    std::memcpy(&lod_bias_bits, &lod_bias, sizeof(lod_bias_bits));
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 69,
                     {device, 0, 8 /* MIPMAPLODBIAS */, lod_bias_bits}),
              D3D_OK);

    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 41, {device}), D3D_OK);
    ASSERT_EQ(invoke(D3D9InterfaceId::Device, 81, {device, 4, 0, 1}), D3D_OK);

    ASSERT_EQ(backend_.record.draws, 1u);
    const ::vitreo::graphics::BackendDrawCall& call = backend_.record.draw_calls.front();
    EXPECT_NE(call.textures[0], nullptr);
    EXPECT_EQ(call.samplers[0].address_u,
              ::vitreo::graphics::BackendAddressMode::MirrorOnce);
    EXPECT_EQ(call.samplers[0].address_w, ::vitreo::graphics::BackendAddressMode::Clamp);
    EXPECT_EQ(call.samplers[0].mag_filter, ::vitreo::graphics::BackendFilter::Linear);
    EXPECT_EQ(call.samplers[0].border_color, 0xFFFFFFFFu);
    EXPECT_FLOAT_EQ(call.samplers[0].lod_bias, lod_bias);
    // The generated fragment shader samples the stage.
    EXPECT_NE(backend_.record.last_pipeline_desc.fragment_shader_msl.find(
                  "tex0.sample"),
              std::string::npos);
    EXPECT_NE(backend_.record.last_pipeline_desc.fragment_shader_msl.find(
                  "bias(cb.lod_biases[0])"),
              std::string::npos);
}
