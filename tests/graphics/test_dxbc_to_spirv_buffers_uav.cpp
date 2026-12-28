// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_dxbc_to_spirv_buffers_uav.cpp
/// @brief Raw, typed and structured UAVs, groupshared memory, atomics.

#include <gtest/gtest.h>

#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "graphics/shaders/dxbc_parser.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "graphics/contracts/backend_device.hpp"

#include "dxbc_to_spirv_test_shaders.h"
#include "dxbc_to_spirv_test_spirv.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <tuple>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;
using namespace vitreo::graphics::dxbc_spirv_test;

TEST(DxbcToSpirvTest, TranslatesRawBufferLoadAsAStorageBuffer) {
    DxbcContainer container{};
    container.shader_model_major = 5;
    container.shader_model_minor = 0;
    container.stage = ShaderStage::Vertex;
    container.input_signature.push_back({"POSITION", 0, 0, 0xFu, 1});
    container.output_signature.push_back({"SV_Position", 0, 0, 0xFu, 3});

    const auto append_word = [&](u32 word) {
        const auto* bytes = reinterpret_cast<const u8*>(&word);
        container.bytecode.insert(container.bytecode.end(), bytes, bytes + 4);
    };
    append_word(0x00010050u);                    // vs_5_0
    append_word(11u);                            // total length in DWORDs
    append_word(161u | (3u << 24));              // dcl_resource_raw t0
    append_word(0x00107000u); append_word(0u);
    append_word(165u | (7u << 24));              // ld_raw
    append_word(0x001020F2u); append_word(0u);   // dst o0.xyzw
    append_word(0x001010E4u); append_word(0u);   // byte offset from v0
    append_word(0x001070E4u); append_word(0u);   // t0.xyzw
    append_word(62u | (1u << 24));               // ret

    const auto result = translate_dxbc_to_spirv(container);
    ASSERT_TRUE(result.valid()) << result.failure;
    MslCompileOptions msl_options{};
    msl_options.argument_buffers = false;
    const auto compiled = compile_spirv_to_msl(
        result.spirv.data(), result.spirv.size(), ShaderStage::Vertex,
        msl_options);
    ASSERT_TRUE(compiled.valid());
    const std::string msl(compiled.msl_text());
    // Same binding window as a StructuredBuffer SRV: a read-only Metal device
    // buffer at 2 + the four constant-buffer slots.
    EXPECT_NE(msl.find("buffer(6)"), std::string::npos) << msl;
    EXPECT_NE(msl.find("const device"), std::string::npos) << msl;
    EXPECT_EQ(msl.find("texture"), std::string::npos) << msl;
}

// Microsoft Learn (RWStructuredBuffer): like its read-only counterpart, the
// element type is opaque to the shader ISA -- store_structured addresses the
// buffer as elementIndex * stride + byteOffset -- so a UAV declared with
// dcl_uav_structured is a writable storage buffer, not a storage image. Compute
// shaders use this constantly, and refusing the declaration makes
// CreateComputeShader fail, which a program can treat as fatal.
// Microsoft Learn (RWBuffer): a typed buffer UAV is dimension 1 (BUFFER). It
// is the writable counterpart of a Buffer<T> SRV -- a texture addressed by one
// element index whose format decode lives in the view, not the shader -- so it
// is a Dim=Buffer storage image (Metal texture_buffer), never a storage
// buffer. Refusing it makes CreateComputeShader fail.
TEST(DxbcToSpirvTest, TranslatesTypedBufferUavAsAStorageTextureBuffer) {
    // Resource return type 0x3333 is SINT on all four components: an
    // RWBuffer<int>. An integer view is a distinct family from the float one,
    // so the image's sampled type has to be an integer too.
    auto container = create_synthetic_typed_uav_store_compute_shader(
        /*resource_dimension=*/1u, /*packed_return_type=*/0x00003333u);
    const auto result = translate_dxbc_to_spirv(container);
    ASSERT_TRUE(result.valid()) << result.failure;
    MslCompileOptions msl_options{};
    msl_options.argument_buffers = false;
    const auto compiled = compile_spirv_to_msl(
        result.spirv.data(), result.spirv.size(), ShaderStage::Compute,
        msl_options);
    ASSERT_TRUE(compiled.valid());
    const std::string msl(compiled.msl_text());
    // A writable texture buffer of ints, written through one element index.
    EXPECT_NE(msl.find("texture_buffer<int"), std::string::npos) << msl;
    EXPECT_NE(msl.find(".write("), std::string::npos) << msl;
    // Learn: an out-of-bounds UAV store is a no-op, so the guard survives.
    EXPECT_NE(msl.find("get_width()"), std::string::npos) << msl;

    // The float form is the same shape with a float sampled type.
    auto floats = create_synthetic_typed_uav_store_compute_shader(
        1u, 0x00005555u);
    const auto float_result = translate_dxbc_to_spirv(floats);
    ASSERT_TRUE(float_result.valid()) << float_result.failure;
    const auto float_msl = compile_spirv_to_msl(
        float_result.spirv.data(), float_result.spirv.size(),
        ShaderStage::Compute, msl_options);
    ASSERT_TRUE(float_msl.valid());
    EXPECT_NE(std::string(float_msl.msl_text()).find("texture_buffer<float"),
              std::string::npos);

    // A mixed return type is not a real DXGI view and stays diagnostic.
    auto mixed = create_synthetic_typed_uav_store_compute_shader(
        1u, 0x00005543u);
    EXPECT_FALSE(translate_dxbc_to_spirv(mixed).valid());
}

// Windows SDK D3D10_SB_RESOURCE_RETURN_TYPE: UNORM (1) and SNORM (2) views
// are the float family -- normalisation is the view format's job, done by the
// texture unit, so the shader reads and writes floats exactly as for FLOAT.
// GPU skinning, for example, writes tangents to an RWBuffer<snorm float4>;
// refusing the declaration makes CreateComputeShader fail.
TEST(DxbcToSpirvTest, TranslatesSnormAndUnormTypedUavsAsTheFloatFamily) {
    MslCompileOptions msl_options{};
    msl_options.argument_buffers = false;
    for (const u32 packed : {0x00002222u, 0x00001111u}) {
        auto buffer = create_synthetic_typed_uav_store_compute_shader(1u, packed);
        const auto buffer_result = translate_dxbc_to_spirv(buffer);
        ASSERT_TRUE(buffer_result.valid()) << buffer_result.failure;
        const auto buffer_msl = compile_spirv_to_msl(
            buffer_result.spirv.data(), buffer_result.spirv.size(),
            ShaderStage::Compute, msl_options);
        ASSERT_TRUE(buffer_msl.valid());
        EXPECT_NE(std::string(buffer_msl.msl_text()).find("texture_buffer<float"),
                  std::string::npos);

        auto texture = create_synthetic_typed_uav_store_compute_shader(3u, packed);
        const auto texture_result = translate_dxbc_to_spirv(texture);
        ASSERT_TRUE(texture_result.valid()) << texture_result.failure;
        const auto texture_msl = compile_spirv_to_msl(
            texture_result.spirv.data(), texture_result.spirv.size(),
            ShaderStage::Compute, msl_options);
        ASSERT_TRUE(texture_msl.valid());
        EXPECT_NE(std::string(texture_msl.msl_text()).find("texture2d<float"),
                  std::string::npos);
    }
}

// Microsoft Learn (RWTexture3D): a typed UAV of dimension TEXTURE3D (5) is
// addressed by an (x, y, z) texel position and bounded on all three axes.
// Compute shaders fill R8 volumes (distance fields, lookup tables) through one.
TEST(DxbcToSpirvTest, TranslatesTypedVolumeUavAsAStorageTexture3D) {
    auto container = create_synthetic_typed_uav_store_compute_shader(
        /*resource_dimension=*/5u, /*packed_return_type=*/0x00005555u);
    const auto result = translate_dxbc_to_spirv(container);
    ASSERT_TRUE(result.valid()) << result.failure;
    MslCompileOptions msl_options{};
    msl_options.argument_buffers = false;
    const auto compiled = compile_spirv_to_msl(
        result.spirv.data(), result.spirv.size(), ShaderStage::Compute,
        msl_options);
    ASSERT_TRUE(compiled.valid());
    const std::string msl(compiled.msl_text());
    EXPECT_NE(msl.find("texture3d<float"), std::string::npos) << msl;
    EXPECT_NE(msl.find(".write("), std::string::npos) << msl;
    // The out-of-bounds guard now covers depth as well.
    EXPECT_NE(msl.find("get_depth()"), std::string::npos) << msl;
}

// Microsoft Learn (RWByteAddressBuffer / dcl_uav_raw): a raw UAV has no
// element type and no format -- byte-addressed, read and written as 32-bit
// words -- so it is a writable storage buffer, the twin of dcl_resource_raw.
// Microsoft Learn (InterlockedAdd / atomic_iadd, imm_atomic_iadd): the atomic_
// forms are a read-modify-write with no result; the imm_atomic_ forms also
// return the value held *before* the operation. Both address a UAV or
// groupshared memory as 32-bit words. Compute shaders use these for counters and
// histograms, and an unimplemented opcode fails the whole shader.
TEST(DxbcToSpirvTest, TranslatesAtomicsOnARawUavAndGroupsharedMemory) {
    // The opcode numbers below are measured, not recalled: see
    // tools/oracle_probe/dxbc_opcode_probe.hlsl and its .expected table,
    // produced by fxc plus a token-stream decode. An earlier revision of this
    // test hand-assembled imm_atomic_iadd as 179 -- the same off-by-one the
    // translator had -- so the test agreed with the bug instead of catching
    // it. The signed/unsigned assertions below exist to catch the
    // transposition that accompanied it.
    DxbcContainer container{};
    container.shader_model_major = 5;
    container.stage = ShaderStage::Compute;
    const auto append_word = [&](u32 word) {
        const auto* bytes = reinterpret_cast<const u8*>(&word);
        container.bytecode.insert(container.bytecode.end(), bytes, bytes + 4);
    };
    append_word(0x00050050u); append_word(53u);
    append_word(0x0100086Au);
    append_word(0x02000068u); append_word(1u);      // dcl_temps 1
    append_word(0x0400009Bu); append_word(1u);
    append_word(1u); append_word(1u);               // dcl_thread_group 1,1,1
    append_word(0x0300009Du);                       // dcl_uav_raw u0
    append_word(0x0011E000u); append_word(0u);
    // atomic_iadd u0, l(0), vThreadID  (no returned value)
    append_word(173u | (6u << 24));
    append_word(0x0011E012u); append_word(0u);
    append_word(0x00004001u); append_word(0u);
    append_word(0x00020E46u);
    // imm_atomic_iadd r0.x, u0, l(0), vThreadID  (returns the prior value)
    append_word(180u | (8u << 24));
    append_word(0x00100012u); append_word(0u);
    append_word(0x0011E012u); append_word(0u);
    append_word(0x00004001u); append_word(0u);
    append_word(0x00020E46u);
    // imm_atomic_imax r0.x, u0, l(0), vThreadID  -- signed
    append_word(186u | (8u << 24));
    append_word(0x00100012u); append_word(0u);
    append_word(0x0011E012u); append_word(0u);
    append_word(0x00004001u); append_word(0u);
    append_word(0x00020E46u);
    // imm_atomic_umax r0.x, u0, l(0), vThreadID  -- unsigned
    append_word(188u | (8u << 24));
    append_word(0x00100012u); append_word(0u);
    append_word(0x0011E012u); append_word(0u);
    append_word(0x00004001u); append_word(0u);
    append_word(0x00020E46u);
    // imm_atomic_cmp_exch r0.x, u0, l(0), l(1), vThreadID
    // src0 is the comparand and src1 the value stored on a match.
    append_word(185u | (10u << 24));
    append_word(0x00100012u); append_word(0u);
    append_word(0x0011E012u); append_word(0u);
    append_word(0x00004001u); append_word(0u);
    append_word(0x00004001u); append_word(1u);
    append_word(0x00020E46u);
    append_word(0x0100003Eu);                       // ret

    const auto result = translate_dxbc_to_spirv(container);
    ASSERT_TRUE(result.valid()) << result.failure;

    // The signed and unsigned forms must reach DIFFERENT SPIR-V opcodes.
    // Transposing them is silent everywhere else: the MSL still compiles and
    // the result is only wrong for negative operands.
    // These numbers are the SPIR-V header's, verified by
    // tools/audit_spirv_constants.py. They were previously off by one here
    // because OpAtomicISub (235) was missing from the translator's table.
    EXPECT_TRUE(spirv_contains_opcode(result.spirv, 234u));  // OpAtomicIAdd
    EXPECT_TRUE(spirv_contains_opcode(result.spirv, 238u));  // OpAtomicSMax
    EXPECT_TRUE(spirv_contains_opcode(result.spirv, 239u));  // OpAtomicUMax
    EXPECT_TRUE(spirv_contains_opcode(result.spirv, 230u));  // OpAtomicCompareExchange
    // Nothing here is an atomic subtract or an unsigned MIN; seeing either
    // would mean the table had slipped again.
    EXPECT_FALSE(spirv_contains_opcode(result.spirv, 235u));  // OpAtomicISub
    EXPECT_FALSE(spirv_contains_opcode(result.spirv, 237u));  // OpAtomicUMin

    MslCompileOptions msl_options{};
    msl_options.argument_buffers = false;
    const auto compiled = compile_spirv_to_msl(
        result.spirv.data(), result.spirv.size(), ShaderStage::Compute,
        msl_options);
    ASSERT_TRUE(compiled.valid());
    const std::string msl(compiled.msl_text());
    // Both forms lower to a real atomic, not a plain read-modify-write.
    EXPECT_NE(msl.find("atomic_fetch_add_explicit"), std::string::npos) << msl;
    EXPECT_NE(msl.find("atomic_compare_exchange_weak_explicit"),
              std::string::npos) << msl;
}

TEST(DxbcToSpirvTest, TranslatesAtomicsOnTypedUavs) {
    // Byte-for-byte the SHEX chunk of a real fxc /Fo of
    //   RWBuffer<uint> buf; RWTexture2D<uint> tex;
    //   InterlockedAdd(buf[tid.x], 1u, prev);
    //   InterlockedMax(tex[tid.xy], prev);
    // which is the shape behind RV There Yet's "ATOMIC: undeclared u0/u3".
    // Using the real container means the resource-declaration tokens, the
    // operand encodings and the opcode numbers are all measured.
    DxbcContainer container{};
    container.shader_model_major = 5;
    container.stage = ShaderStage::Compute;
    const auto append_word = [&](u32 word) {
        const auto* bytes = reinterpret_cast<const u8*>(&word);
        container.bytecode.insert(container.bytecode.end(), bytes, bytes + 4);
    };
    append_word(0x00050050u); append_word(0x00000027u); append_word(0x0100886Au); append_word(0x0400089Cu);
    append_word(0x0011E000u); append_word(0x00000000u); append_word(0x00004444u); append_word(0x0400189Cu);
    append_word(0x0011E000u); append_word(0x00000001u); append_word(0x00004444u); append_word(0x0200005Fu);
    append_word(0x00020032u); append_word(0x02000068u); append_word(0x00000001u); append_word(0x0400009Bu);
    append_word(0x00000001u); append_word(0x00000001u); append_word(0x00000001u); append_word(0x080000B4u);
    append_word(0x00100012u); append_word(0x00000000u); append_word(0x0011E000u); append_word(0x00000000u);
    append_word(0x0002000Au); append_word(0x00004001u); append_word(0x00000001u); append_word(0x05000036u);
    append_word(0x00100012u); append_word(0x00000000u); append_word(0x0010000Au); append_word(0x00000000u);
    append_word(0x060000B0u); append_word(0x0011E000u); append_word(0x00000001u); append_word(0x00020046u);
    append_word(0x0010000Au); append_word(0x00000000u); append_word(0x0100003Eu);

    const auto result = translate_dxbc_to_spirv(container);
    ASSERT_TRUE(result.valid()) << result.failure;
    // The consumer has to raise its MSL version off this flag, so a shader
    // that needs it must actually set it.
    EXPECT_TRUE(result.uses_typed_uav_atomics);
    // OpImageTexelPointer is what makes a texel addressable by an atomic.
    EXPECT_TRUE(spirv_contains_opcode(result.spirv, 60u));
    EXPECT_TRUE(spirv_contains_opcode(result.spirv, 234u));  // OpAtomicIAdd
    EXPECT_TRUE(spirv_contains_opcode(result.spirv, 239u));  // OpAtomicUMax
    // The shader's max is UNSIGNED, so the signed opcode next door must not
    // appear. This is what caught the off-by-one SPIR-V table: OpAtomicUMax
    // was emitting 238, and SPIRV-Cross faithfully produced a signed
    // spvTextureCast<texture2d<int>> max for it.
    EXPECT_FALSE(spirv_contains_opcode(result.spirv, 238u));  // OpAtomicSMax

    // SPIRV-Cross lowers an image atomic to a NATIVE Metal texture atomic
    // only from MSL 3.1; below that it emulates it with a side buffer that
    // nothing in the backend binds, so the MSL would compile and the atomic
    // would go to an unbound allocation.
    MslCompileOptions msl_options{};
    msl_options.argument_buffers = false;
    msl_options.msl_version = 30100;
    const auto compiled = compile_spirv_to_msl(
        result.spirv.data(), result.spirv.size(), ShaderStage::Compute,
        msl_options);
    ASSERT_TRUE(compiled.valid());
    const std::string msl(compiled.msl_text());
    // Metal's texture atomics are members, with no _explicit suffix.
    EXPECT_NE(msl.find("atomic_fetch_add("), std::string::npos) << msl;
    EXPECT_NE(msl.find("atomic_fetch_max("), std::string::npos) << msl;
    // The emulation path names a "<texture>_atomic" helper buffer. Seeing it
    // here would mean the native path was not taken.
    EXPECT_EQ(msl.find("_atomic["), std::string::npos) << msl;
    // An UNSIGNED max must not be lowered through a signed texture view.
    // SPIRV-Cross casts the texture when the atomic's signedness disagrees
    // with the image's, which is exactly how the off-by-one SPIR-V opcode
    // table showed itself: OpAtomicUMax was emitting OpAtomicSMax, and the
    // MSL came out as spvTextureCast<texture2d<int>>(...).atomic_fetch_max.
    EXPECT_EQ(msl.find("spvTextureCast"), std::string::npos) << msl;

    // The GPU is not asked about texture atomics past the view: their check
    // stays when the loads and stores leave theirs to the hardware.
    DxbcTranslationOptions hardware{};
    hardware.uav_texture_bounds_in_hardware = true;
    EXPECT_EQ(translate_dxbc_to_spirv(container, hardware).spirv, result.spirv);

    DxbcTranslationOptions legacy{};
    legacy.typed_buffer_bias = true;
    legacy.legacy_typed_buffer_atomics = true;
    const auto image_not_supported = translate_dxbc_to_spirv(container, legacy);
    EXPECT_FALSE(image_not_supported.valid());
    EXPECT_NE(image_not_supported.failure.find("u1 requires native texture atomics"),
              std::string::npos);

    // Adapt the measured declarations to R32_SINT u0 and R32_UINT u1
    // buffer views. The encoded iadd is sign independent.
    const u32 sint_return_token = 0x3333u;
    const u32 buffer_decl_token = 0x0400089Cu;
    std::memcpy(container.bytecode.data() + 6 * sizeof(u32),
                &sint_return_token, sizeof(u32));
    std::memcpy(container.bytecode.data() + 7 * sizeof(u32),
                &buffer_decl_token, sizeof(u32));
    const auto lowered = translate_dxbc_to_spirv(container, legacy);
    ASSERT_TRUE(lowered.valid()) << lowered.failure;
    EXPECT_EQ(lowered.legacy_sint_uavs, 1u);
    EXPECT_EQ(lowered.legacy_uint_uavs, 2u);
    EXPECT_FALSE(lowered.uses_typed_uav_atomics);
    EXPECT_FALSE(spirv_contains_opcode(lowered.spirv, 60u));
    EXPECT_TRUE(spirv_contains_opcode(lowered.spirv, 234u));
    EXPECT_TRUE(spirv_contains_opcode(lowered.spirv, 239u));

    msl_options.msl_version = 30000;
    for (const bool tables : {false, true}) {
        msl_options.argument_buffers = tables;
        if (tables) {
            msl_options.argument_buffer_sets[3] =
                {64u, BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + 3u,
                 MslDescriptorClass::Texture};
        }
        const auto legacy_msl = compile_spirv_to_msl(
            lowered.spirv.data(), lowered.spirv.size(), ShaderStage::Compute,
            msl_options);
        ASSERT_TRUE(legacy_msl.valid()) << legacy_msl.failure;
        const std::string text(legacy_msl.msl_text());
        EXPECT_NE(text.find("atomic_fetch_add_explicit("), std::string::npos)
            << text;
        EXPECT_NE(text.find("atomic_fetch_max_explicit("), std::string::npos)
            << text;
        EXPECT_EQ(text.find("texture_buffer"), std::string::npos) << text;
    }
}

TEST(DxbcToSpirvTest, RefusesAHiddenCounterOnARawUav) {
    // imm_atomic_alloc (178) and imm_atomic_consume (179) occupy the two slots
    // the imm_atomic_ arithmetic forms used to be misnumbered into. They are
    // translated now (UavCounterTest, on real fxc output) -- but Learn gives
    // the hidden counter to a STRUCTURED buffer UAV with the Count or Append
    // flag, and this shader aims them at a raw one. Refusing it, for that
    // reason, is the check that they are neither decoded as arithmetic nor
    // accepted on a UAV that cannot have a counter.
    for (const u32 opcode : {178u, 179u}) {
        DxbcContainer container{};
        container.shader_model_major = 5;
        container.stage = ShaderStage::Compute;
        const auto append_word = [&](u32 word) {
            const auto* bytes = reinterpret_cast<const u8*>(&word);
            container.bytecode.insert(container.bytecode.end(), bytes,
                                      bytes + 4);
        };
        append_word(0x00050050u); append_word(20u);
        append_word(0x0100086Au);
        append_word(0x02000068u); append_word(1u);
        append_word(0x0400009Bu); append_word(1u);
        append_word(1u); append_word(1u);
        append_word(0x0300009Du);                   // dcl_uav_raw u0
        append_word(0x0011E000u); append_word(0u);
        append_word(opcode | (5u << 24));           // imm_atomic_alloc/consume
        append_word(0x00100012u); append_word(0u);
        append_word(0x0011E012u); append_word(0u);
        append_word(0x0100003Eu);                   // ret

        const auto result = translate_dxbc_to_spirv(container);
        EXPECT_FALSE(result.valid())
            << "opcode " << opcode << " translated instead of being refused";
        EXPECT_NE(result.failure.find("not a structured UAV"),
                  std::string::npos)
            << "opcode " << opcode << " failure was: " << result.failure;
    }
}

TEST(DxbcToSpirvTest, TranslatesRawUavStoreAsAWritableStorageBuffer) {
    DxbcContainer container{};
    container.shader_model_major = 5;
    container.stage = ShaderStage::Compute;
    const auto append_word = [&](u32 word) {
        const auto* bytes = reinterpret_cast<const u8*>(&word);
        container.bytecode.insert(container.bytecode.end(), bytes, bytes + 4);
    };
    append_word(0x00050050u); append_word(24u);
    append_word(0x0100086Au);
    append_word(0x02000068u); append_word(1u);      // dcl_temps 1
    append_word(0x0400009Bu); append_word(1u);
    append_word(1u); append_word(1u);               // dcl_thread_group 1,1,1
    append_word(0x0300009Du);                       // dcl_uav_raw u0
    append_word(0x0011E000u); append_word(0u);
    append_word(0x070000A5u);                       // ld_raw r0.x, l(0), u0.x
    append_word(0x00100012u); append_word(0u);
    append_word(0x00004001u); append_word(0u);
    append_word(0x0011E00Au); append_word(0u);
    append_word(0x070000A6u);                       // store_raw u0.x, l(0), r0
    append_word(0x0011E012u); append_word(0u);
    append_word(0x00004001u); append_word(0u);
    append_word(0x00100006u); append_word(0u);
    append_word(0x0100003Eu);                       // ret

    const auto result = translate_dxbc_to_spirv(container);
    ASSERT_TRUE(result.valid()) << result.failure;
    MslCompileOptions msl_options{};
    msl_options.argument_buffers = false;
    const auto compiled = compile_spirv_to_msl(
        result.spirv.data(), result.spirv.size(), ShaderStage::Compute,
        msl_options);
    ASSERT_TRUE(compiled.valid());
    const std::string msl(compiled.msl_text());
    EXPECT_NE(msl.find("u0_raw"), std::string::npos) << msl;
    // Writable, so not a read-only binding and not a texture.
    EXPECT_EQ(msl.find("const device"), std::string::npos) << msl;
    EXPECT_EQ(msl.find("texture"), std::string::npos) << msl;
    // Metal has one buffer namespace. Keep u# above b# [2,5] and
    // structured-buffer t# [6,13], preserving D3D's independent registers.
    EXPECT_NE(msl.find("buffer(14)"), std::string::npos) << msl;
}

TEST(DxbcToSpirvTest, TranslatesStructuredUavStoreAsAWritableStorageBuffer) {
    DxbcContainer container{};
    container.shader_model_major = 5;
    container.stage = ShaderStage::Compute;
    const auto append_word = [&](u32 word) {
        const auto* bytes = reinterpret_cast<const u8*>(&word);
        container.bytecode.insert(container.bytecode.end(), bytes, bytes + 4);
    };
    append_word(0x00050050u); append_word(30u);
    append_word(0x0100086Au);                       // dcl_globalFlags
    append_word(0x02000068u); append_word(1u);      // dcl_temps 1
    append_word(0x0400009Bu); append_word(1u);
    append_word(1u); append_word(1u);               // dcl_thread_group 1,1,1
    append_word(0x0400009Eu);                       // dcl_uav_structured u0
    append_word(0x0011E000u); append_word(0u);
    append_word(16u);                               // structure stride 16
    append_word(0x080000A7u);                       // ld_structured
    append_word(0x001000F2u); append_word(0u);      // dst r0.xyzw
    append_word(0x00020E46u);                       // element = vThreadID
    append_word(0x00004001u); append_word(0u);      // byte offset l(0)
    append_word(0x0011EE46u); append_word(0u);      // u0.xyzw
    append_word(0x080000A8u);                       // store_structured
    append_word(0x0011E0F2u); append_word(0u);      // dst u0.xyzw
    append_word(0x00020E46u);                       // element = vThreadID
    append_word(0x00004001u); append_word(0u);      // byte offset l(0)
    append_word(0x00100E46u); append_word(0u);      // src r0
    append_word(0x0100003Eu);                       // ret

    const auto result = translate_dxbc_to_spirv(container);
    ASSERT_TRUE(result.valid()) << result.failure;
    MslCompileOptions msl_options{};
    msl_options.argument_buffers = false;
    const auto compiled = compile_spirv_to_msl(
        result.spirv.data(), result.spirv.size(), ShaderStage::Compute,
        msl_options);
    ASSERT_TRUE(compiled.valid());
    const std::string msl(compiled.msl_text());
    // A writable device buffer, not a texture and not a read-only binding.
    EXPECT_NE(msl.find("u0_structured"), std::string::npos) << msl;
    EXPECT_EQ(msl.find("const device"), std::string::npos) << msl;
    EXPECT_EQ(msl.find("texture"), std::string::npos) << msl;
    EXPECT_NE(msl.find("buffer(14)"), std::string::npos) << msl;
    // The address is elementIndex * stride + offset, counted in words: a
    // stride of 16 bytes is 4 of them.
    EXPECT_NE(msl.find("* 4u"), std::string::npos) << msl;
    EXPECT_EQ(msl.find("* 16u"), std::string::npos) << msl;
}

// Microsoft Learn (dcl_tgsm_structured): groupshared memory has no element
// type either, so a structured declaration describes the same word array a
// raw one does -- only the address arithmetic at the use site differs.
TEST(DxbcToSpirvTest, TranslatesStructuredGroupsharedMemoryAsAWordArray) {
    DxbcContainer container{};
    container.shader_model_major = 5;
    container.stage = ShaderStage::Compute;
    const auto append_word = [&](u32 word) {
        const auto* bytes = reinterpret_cast<const u8*>(&word);
        container.bytecode.insert(container.bytecode.end(), bytes, bytes + 4);
    };
    append_word(0x00050050u); append_word(43u);
    append_word(0x0100086Au);
    append_word(0x02000068u); append_word(1u);      // dcl_temps 1
    append_word(0x0400009Bu); append_word(4u);
    append_word(1u); append_word(1u);               // dcl_thread_group 4,1,1
    append_word(0x050000A0u);                       // dcl_tgsm_structured g0
    append_word(0x0011F000u); append_word(0u);
    append_word(4u);                                // structure stride 4
    append_word(8u);                                // structure count 8
    append_word(0x0400009Eu);                       // dcl_uav_structured u0
    append_word(0x0011E000u); append_word(0u);
    append_word(4u);
    append_word(0x070000A8u);                       // store_structured g0.x
    append_word(0x0011F012u); append_word(0u);
    append_word(0x00020E46u);                       // element = vThreadID
    append_word(0x00004001u); append_word(0u);      // byte offset l(0)
    append_word(0x00020E46u);                       // src = vThreadID
    append_word(0x010018BEu);                       // sync_g_t
    append_word(0x080000A7u);                       // ld_structured r0, g0
    append_word(0x001000F2u); append_word(0u);
    append_word(0x00020E46u);
    append_word(0x00004001u); append_word(0u);
    append_word(0x0011FE46u); append_word(0u);      // g0.xyzw
    append_word(0x080000A8u);                       // store_structured u0
    append_word(0x0011E0F2u); append_word(0u);
    append_word(0x00020E46u);
    append_word(0x00004001u); append_word(0u);
    append_word(0x00100E46u); append_word(0u);      // src r0
    append_word(0x0100003Eu);                       // ret

    const auto result = translate_dxbc_to_spirv(container);
    ASSERT_TRUE(result.valid()) << result.failure;
    MslCompileOptions msl_options{};
    msl_options.argument_buffers = false;
    const auto compiled = compile_spirv_to_msl(
        result.spirv.data(), result.spirv.size(), ShaderStage::Compute,
        msl_options);
    ASSERT_TRUE(compiled.valid());
    const std::string msl(compiled.msl_text());
    // stride 4 * count 8 = 32 bytes = 8 words of threadgroup storage, and the
    // barrier between the write and the read survives.
    EXPECT_NE(msl.find("threadgroup uint g0[8]"), std::string::npos) << msl;
    EXPECT_NE(msl.find("threadgroup_barrier"), std::string::npos) << msl;
}

namespace {

struct SpvInst {
    u32 block = 0;
    std::vector<u32> words;
};

std::vector<SpvInst> spirv_instructions(const std::vector<u32>& spirv) {
    std::vector<SpvInst> out;
    u32 block = 0;
    for (usize i = 5; i < spirv.size();) {
        const u32 word_count = spirv[i] >> 16;
        if (word_count == 0 || i + word_count > spirv.size()) break;
        SpvInst inst;
        inst.words.assign(spirv.begin() + static_cast<std::ptrdiff_t>(i),
                          spirv.begin() + static_cast<std::ptrdiff_t>(i + word_count));
        const u32 op = inst.words[0] & 0xFFFFu;
        if (op == 248u && inst.words.size() >= 2u) block = inst.words[1];
        inst.block = block;
        out.push_back(std::move(inst));
        i += word_count;
    }
    return out;
}

bool is_memory_atomic(u32 op) {
    // SPIR-V opcodes audited in dxbc_to_spirv_spv_defs.hpp.
    return op == 229u || op == 230u || (op >= 234u && op <= 242u);
}

// Every atomic stands in the true arm of a word < view-size compare, and the
// false arm does not form a pointer or run an atomic. D3D11.3 22.17.8:
// out-of-bounds addressing on u# writes nothing.
bool atomics_are_bounds_guarded(const std::vector<u32>& spirv) {
    const auto insts = spirv_instructions(spirv);
    std::set<u32> less_than;
    for (const auto& inst : insts) {
        if ((inst.words[0] & 0xFFFFu) == 176u && inst.words.size() >= 3u) {
            less_than.insert(inst.words[2]);
        }
    }
    u32 atomics = 0;
    u32 guarded = 0;
    for (const auto& atomic : insts) {
        const u32 op = atomic.words[0] & 0xFFFFu;
        if (!is_memory_atomic(op)) continue;
        ++atomics;
        for (const auto& branch : insts) {
            if ((branch.words[0] & 0xFFFFu) != 250u || branch.words.size() < 4u) {
                continue;
            }
            if (!less_than.contains(branch.words[1]) ||
                branch.words[2] != atomic.block) {
                continue;
            }
            const u32 outside = branch.words[3];
            bool clean = true;
            for (const auto& other : insts) {
                if (other.block != outside) continue;
                const u32 other_op = other.words[0] & 0xFFFFu;
                if (is_memory_atomic(other_op) || other_op == 65u) clean = false;
            }
            if (clean) ++guarded;
            break;
        }
    }
    return atomics > 0 && guarded == atomics;
}

// Push-block bounds compare word < select(size == 0, 0xFFFFFFFF, size):
// a stored 0 means the size is unknown. A descriptor-table compare is
// word < load(view size), and a loaded 0 is an empty view.
bool bounds_limit_is_select_of_all_ones(const std::vector<u32>& spirv) {
    std::set<u32> all_ones;
    std::set<u32> selects_all_ones;
    for (const auto& inst : spirv_instructions(spirv)) {
        const u32 op = inst.words[0] & 0xFFFFu;
        if (op == 43u && inst.words.size() >= 4u && inst.words[3] == 0xFFFFFFFFu) {
            all_ones.insert(inst.words[2]);
        }
    }
    for (const auto& inst : spirv_instructions(spirv)) {
        const u32 op = inst.words[0] & 0xFFFFu;
        // OpSelect: type, result, cond, a, b.
        if (op != 169u || inst.words.size() < 6u) continue;
        if (all_ones.contains(inst.words[4]) || all_ones.contains(inst.words[5])) {
            selects_all_ones.insert(inst.words[2]);
        }
    }
    for (const auto& inst : spirv_instructions(spirv)) {
        const u32 op = inst.words[0] & 0xFFFFu;
        if (op != 176u || inst.words.size() < 5u) continue;
        if (selects_all_ones.contains(inst.words[3]) ||
            selects_all_ones.contains(inst.words[4])) {
            return true;
        }
    }
    return false;
}

bool bounds_limit_is_loaded_size(const std::vector<u32>& spirv) {
    std::set<u32> loads;
    std::set<u32> selects;
    for (const auto& inst : spirv_instructions(spirv)) {
        const u32 op = inst.words[0] & 0xFFFFu;
        if (op == 61u && inst.words.size() >= 3u) loads.insert(inst.words[2]);
        if (op == 169u && inst.words.size() >= 3u) selects.insert(inst.words[2]);
    }
    bool saw = false;
    for (const auto& inst : spirv_instructions(spirv)) {
        const u32 op = inst.words[0] & 0xFFFFu;
        if (op != 176u || inst.words.size() < 5u) continue;
        const bool loaded = loads.contains(inst.words[3]) ||
                            loads.contains(inst.words[4]);
        const bool selected = selects.contains(inst.words[3]) ||
                              selects.contains(inst.words[4]);
        if (!loaded || selected) return false;
        saw = true;
    }
    return saw;
}

bool spirv_names(const std::vector<u32>& spirv, const char* text) {
    const std::string bytes(reinterpret_cast<const char*>(spirv.data()),
                            spirv.size() * sizeof(u32));
    return bytes.find(text) != std::string::npos;
}

void expect_spirv_valid(const std::vector<u32>& spirv, const char* name) {
    if (std::system("command -v spirv-val >/dev/null 2>&1") != 0) {
        ADD_FAILURE() << "spirv-val not on PATH";
        return;
    }
    const auto path =
        std::filesystem::temp_directory_path() / (std::string(name) + ".spv");
    {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(spirv.data()),
                  static_cast<std::streamsize>(spirv.size() * sizeof(u32)));
    }
    const std::string command =
        "spirv-val --target-env spv1.6 '" + path.string() + "'";
    EXPECT_EQ(std::system(command.c_str()), 0) << "spirv-val rejects " << name;
}

DxbcContainer raw_and_structured_atomic_shader() {
    // Opcode numbers 173 (atomic_iadd) and 180 (imm_atomic_iadd) are the
    // measured values cited by TranslatesAtomicsOnARawUavAndGroupsharedMemory.
    DxbcContainer container{};
    container.shader_model_major = 5;
    container.stage = ShaderStage::Compute;
    const auto append_word = [&](u32 word) {
        const auto* bytes = reinterpret_cast<const u8*>(&word);
        container.bytecode.insert(container.bytecode.end(), bytes, bytes + 4);
    };
    append_word(0x00050050u);
    append_word(31u);
    append_word(0x0100086Au);
    append_word(0x02000068u);
    append_word(1u);
    append_word(0x0400009Bu);
    append_word(1u);
    append_word(1u);
    append_word(1u);
    append_word(0x0300009Du);  // dcl_uav_raw u0
    append_word(0x0011E000u);
    append_word(0u);
    append_word(0x0400009Eu);  // dcl_uav_structured u1, stride 16
    append_word(0x0011E000u);
    append_word(1u);
    append_word(16u);
    // atomic_iadd u0, vThreadID, l(1) -- nothing returned to the shader.
    append_word(173u | (6u << 24));
    append_word(0x0011E012u);
    append_word(0u);
    append_word(0x00020E46u);
    append_word(0x00004001u);
    append_word(1u);
    // imm_atomic_iadd r0.x, u1, vThreadID, l(1) -- returns the prior value.
    append_word(180u | (8u << 24));
    append_word(0x00100012u);
    append_word(0u);
    append_word(0x0011E012u);
    append_word(1u);
    append_word(0x00020E46u);
    append_word(0x00004001u);
    append_word(1u);
    append_word(0x0100003Eu);
    return container;
}

}  // namespace

// D3D11.3 22.17.8–22.17.16 and 22.17.19–22.17.28: an atomic whose word is
// past a raw or structured view writes nothing. An immediate atomic's
// destination is undefined ("an undefined result to be returned to the
// shader in dst0"), so the out-of-range value is OpUndef. Push-block size
// 0 means the size is unknown; a descriptor-table size of 0 is an empty
// view (view_size_buffer). An in-bounds atomic still performs the operation.
TEST(DxbcToSpirvTest, RawAndStructuredAtomicsStayInsideTheView) {
    const auto container = raw_and_structured_atomic_shader();
    const auto plain = translate_dxbc_to_spirv(container);
    ASSERT_TRUE(plain.valid()) << plain.failure;
    EXPECT_FALSE(atomics_are_bounds_guarded(plain.spirv));

    DxbcTranslationOptions push{};
    push.guard_buffer_bounds = true;
    const auto pushed = translate_dxbc_to_spirv(container, push);
    ASSERT_TRUE(pushed.valid()) << pushed.failure;
    EXPECT_TRUE(atomics_are_bounds_guarded(pushed.spirv));
    // buffer_word_in_bounds: a push-block 0 selects 0xFFFFFFFF, "size unknown".
    EXPECT_TRUE(bounds_limit_is_select_of_all_ones(pushed.spirv));
    EXPECT_FALSE(spirv_names(pushed.spirv, "vitreo_uav_view_sizes"));
    EXPECT_TRUE(spirv_contains_opcode(pushed.spirv, /*OpUndef=*/1u));
    EXPECT_TRUE(spirv_contains_opcode(pushed.spirv, /*OpAtomicIAdd=*/234u));
    expect_spirv_valid(pushed.spirv, "raw_structured_atomic_push");

    DxbcTranslationOptions table{};
    table.register_remap.push_back(
        {DxbcRegisterClass::UnorderedAccess, 0u, 0u, 2u, 3u, 0u});
    table.view_size_buffer.enabled = true;
    table.view_size_buffer.uav = true;
    table.view_size_buffer.uav_set = 0;
    table.view_size_buffer.uav_binding = 97;
    const auto descriptor = translate_dxbc_to_spirv(container, table);
    ASSERT_TRUE(descriptor.valid()) << descriptor.failure;
    EXPECT_TRUE(atomics_are_bounds_guarded(descriptor.spirv));
    // A descriptor-table 0 is an empty view, not "size unknown".
    EXPECT_TRUE(bounds_limit_is_loaded_size(descriptor.spirv));
    EXPECT_FALSE(bounds_limit_is_select_of_all_ones(descriptor.spirv));
    EXPECT_TRUE(spirv_names(descriptor.spirv, "vitreo_uav_view_sizes"));
    EXPECT_TRUE(spirv_contains_opcode(descriptor.spirv, /*OpUndef=*/1u));
    EXPECT_TRUE(spirv_contains_opcode(descriptor.spirv, /*OpAtomicIAdd=*/234u));
    expect_spirv_valid(descriptor.spirv, "raw_structured_atomic_table");

    const auto count_atomic_add = [](const std::vector<u32>& spirv) {
        u32 n = 0;
        for (const auto& inst : spirv_instructions(spirv)) {
            if ((inst.words[0] & 0xFFFFu) == 234u) ++n;
        }
        return n;
    };
    EXPECT_EQ(count_atomic_add(plain.spirv), 2u);
    EXPECT_EQ(count_atomic_add(pushed.spirv), 2u);
    EXPECT_EQ(count_atomic_add(descriptor.spirv), 2u);
}
