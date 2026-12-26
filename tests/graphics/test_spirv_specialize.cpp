// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_spirv_specialize.cpp
/// @brief VkSpecializationInfo applied to SPIR-V (Vulkan spec "Specialization
/// Constants"): mapped SpecIds take the given bytes, unmapped ones keep their
/// default, a VkBool32 selects true or false, and a size mismatch is refused.

#include <gtest/gtest.h>

#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/glsl_to_spirv.hpp"
#include "graphics/shaders/spirv_specialize.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"

#include <spirv.hpp>

#include <cstring>
#include <map>
#include <vector>

using namespace vitreo::graphics;
using vitreo::u32;
using vitreo::u8;
using vitreo::usize;

namespace {

std::vector<u8> bytes_of(const void* data, usize size) {
    std::vector<u8> out(size);
    std::memcpy(out.data(), data, size);
    return out;
}

struct SpecConstant {
    spv::Op op;
    std::vector<u32> literal;
};

/// SpecId -> the instruction that declares it.
std::map<u32, SpecConstant> spec_constants(const std::vector<u32>& words) {
    std::map<u32, u32> spec_of_id;
    std::map<u32, SpecConstant> out;
    for (usize at = 5; at < words.size(); at += words[at] >> 16) {
        const auto op = static_cast<spv::Op>(words[at] & 0xffff);
        const u32 count = words[at] >> 16;
        if (op == spv::OpDecorate && words[at + 2] == spv::DecorationSpecId) spec_of_id[words[at + 1]] = words[at + 3];
        if (op == spv::OpSpecConstant || op == spv::OpSpecConstantTrue || op == spv::OpSpecConstantFalse) {
            SpecConstant c{op, {words.begin() + at + 3, words.begin() + at + count}};
            out[spec_of_id.at(words[at + 2])] = c;
        }
    }
    return out;
}

std::vector<u32> compile(const char* source) {
    glsl_compiler_init();
    GlslCompileOptions options{};
    options.vulkan_semantics = true;
    std::vector<u32> spirv;
    EXPECT_TRUE(compile_glsl_to_spirv(source, ShaderStage::Compute, options, spirv));
    return spirv;
}

constexpr auto kSource = R"(
#version 450
#extension GL_EXT_shader_explicit_arithmetic_types : require
layout(local_size_x = 1) in;
layout(constant_id = 0) const int a = 7;
layout(constant_id = 1) const float b = 1.5;
layout(constant_id = 2) const bool c = false;
layout(constant_id = 3) const double d = 2.0;
layout(constant_id = 4) const uint e = 9u;
layout(constant_id = 5) const int16_t f = int16_t(3);
layout(std430, binding = 0) buffer Out { double values[]; } o;
void main() {
    o.values[0] = double(a); o.values[1] = double(b); o.values[2] = c ? 1.0 : 0.0;
    o.values[3] = d; o.values[4] = double(e); o.values[5] = double(f);
}
)";

} // namespace

TEST(SpirvSpecialize, MappedConstantsTakeTheirBytesAndOthersKeepDefaults) {
    const auto spirv = compile(kSource);
    ASSERT_FALSE(spirv.empty());
    const int a = -42;
    const float b = 0.25f;
    const u32 c = 5;  // any non-zero VkBool32 is true
    const double d = -3.5;
    const short f = -2;
    const std::vector<Specialization> values{{0, bytes_of(&a, 4)}, {1, bytes_of(&b, 4)}, {2, bytes_of(&c, 4)},
                                             {3, bytes_of(&d, 8)}, {5, bytes_of(&f, 2)}};
    const auto result = apply_specialization(spirv, values);
    ASSERT_TRUE(result.valid()) << result.failure;
    const auto consts = spec_constants(result.words);
    ASSERT_EQ(consts.size(), 6u);
    EXPECT_EQ(static_cast<int>(consts.at(0).literal.at(0)), -42);
    float bf;
    std::memcpy(&bf, &consts.at(1).literal.at(0), 4);
    EXPECT_EQ(bf, 0.25f);
    EXPECT_EQ(consts.at(2).op, spv::OpSpecConstantTrue);
    ASSERT_EQ(consts.at(3).literal.size(), 2u);
    double df;
    std::memcpy(&df, consts.at(3).literal.data(), 8);
    EXPECT_EQ(df, -3.5);
    EXPECT_EQ(consts.at(4).literal.at(0), 9u);  // unmapped keeps its default
    EXPECT_EQ(consts.at(5).literal.at(0), 0xfffffffeu);  // 16-bit signed sign-extends
}

TEST(SpirvSpecialize, ZeroBoolIsFalseAndSizeMismatchIsRefused) {
    const auto spirv = compile(kSource);
    ASSERT_FALSE(spirv.empty());
    const u32 zero = 0;
    const u32 one = 1;
    auto result = apply_specialization(spirv, std::vector<Specialization>{{2, bytes_of(&zero, 4)}});
    ASSERT_TRUE(result.valid());
    EXPECT_EQ(spec_constants(result.words).at(2).op, spv::OpSpecConstantFalse);
    result = apply_specialization(spirv, std::vector<Specialization>{{3, bytes_of(&one, 4)}});
    EXPECT_FALSE(result.valid());
    EXPECT_FALSE(result.failure.empty());
}

TEST(SpirvSpecialize, ASpecializedShaderIsAWholeMetalFunction) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    // A scalar, an array length, a composite and an operation of them.
    const auto spirv = compile(R"(
#version 450
layout(local_size_x = 1) in;
layout(constant_id = 0) const uint count = 2u;
layout(constant_id = 1) const float scale = 1.5;
layout(constant_id = 2) const bool on = false;
const vec2 pair = vec2(scale, 2.0);
const uint twice = count * 2u;
layout(std430, binding = 0) buffer Out { float values[]; } o;
void main() {
    float local[count];
    for (uint i = 0u; i < count; ++i) local[i] = pair.x * float(i);
    o.values[0] = on ? local[count - 1u] : float(twice);
}
)");
    MslCompileOptions options{};
    options.specialized = true;
    const u32 count = 4;
    for (const auto& values : {std::vector<Specialization>{}, std::vector<Specialization>{{0, bytes_of(&count, 4)}}}) {
        const auto specialized = apply_specialization(spirv, values);
        ASSERT_TRUE(specialized.valid()) << specialized.failure;
        BackendComputePipelineDesc desc;
        const auto msl = compile_spirv_to_msl(specialized.words.data(), specialized.words.size(), ShaderStage::Compute,
                                              options, "main", &desc.compute_entry_point);
        ASSERT_TRUE(msl.valid()) << msl.failure;
        desc.compute_shader_msl = msl.msl_text();
        EXPECT_EQ(desc.compute_shader_msl.find("function_constant"), std::string::npos) << desc.compute_shader_msl;
        const auto pipeline = device.create_compute_pipeline(desc);
        EXPECT_TRUE(pipeline && pipeline->valid()) << desc.compute_shader_msl;
    }
    // Without it the pipeline gives the values, as D3D's sampler features
    // need: they stay Metal function constants.
    const auto open = compile_spirv_to_msl(spirv.data(), spirv.size(), ShaderStage::Compute, MslCompileOptions{}, "main");
    ASSERT_TRUE(open.valid()) << open.failure;
    EXPECT_NE(std::string(open.msl_text()).find("function_constant(1)"), std::string::npos) << open.msl_text();
}
