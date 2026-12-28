// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_loop_guard.cpp
/// @brief A runaway shader loop ends at the iteration guard instead of
///        hanging the GPU.
///
/// Windows stops GPU work that runs past ~2 s (Timeout Detection and
/// Recovery). macOS does not stop ours: a shader looping on a runaway count
/// pinned the GPU until the whole Mac froze. Translated loops therefore carry
/// an iteration guard. The shader here loops until a 32-bit counter wraps --
/// four billion iterations -- and must stop after exactly the configured cap.
/// It is safe even if the guard were broken: one thread, finite loop.
///
/// A loop that provably ends after a constant number of iterations has no
/// guard (dxbc_to_spirv_loop_bounds.cpp). Those tests only translate, except
/// for loops of five iterations.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "graphics/shaders/dxbc_vitreo_ext.hpp"
#include "graphics/shaders/dxil_lower_internal.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"

#include <cstring>
#include <regex>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

TEST(LoopGuard, RunawayLoopStopsAtTheCapOnTheGpu) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const u32 cap = shader_loop_iteration_cap();
    ASSERT_NE(cap, 0u) << "guards disabled";

    DxbcContainer container{};
    container.shader_model_major = 5;
    container.stage = ShaderStage::Compute;
    const std::vector<u32> words = {
        0x00050050u, 0u,                             // cs_5_0, length below
        0x0100086Au,
        0x02000068u, 2u,                             // dcl_temps 2
        0x0400009Bu, 1u, 1u, 1u,                     // dcl_thread_group 1,1,1
        0x0300009Du, 0x0011E000u, 0u,                // dcl_uav_raw u0
        0x05000036u, 0x00100012u, 0u, 0x00004001u, 0u,  // mov r0.x, l(0)
        0x01000030u,                                 // loop
        0x0700001Eu, 0x00100012u, 0u, 0x0010000Au, 0u,
            0x00004001u, 1u,                         //   iadd r0.x, r0.x, l(1)
        0x07000020u, 0x00100012u, 1u, 0x0010000Au, 0u,
            0x00004001u, 0u,                         //   ieq r1.x, r0.x, l(0)
        0x03040003u, 0x0010000Au, 1u,                //   breakc_nz r1.x
        0x01000016u,                                 // endloop
        0x070000A6u, 0x0011E012u, 0u, 0x00004001u, 0u,
            0x00100006u, 0u,                         // store_raw u0.x, l(0), r0.x
        0x0100003Eu,                                 // ret
    };
    for (u32 word : words) {
        const auto* bytes = reinterpret_cast<const u8*>(&word);
        container.bytecode.insert(container.bytecode.end(), bytes, bytes + 4);
    }
    const u32 total = static_cast<u32>(words.size());
    std::memcpy(container.bytecode.data() + 4, &total, sizeof(total));

    const auto spirv = translate_dxbc_to_spirv(container);
    ASSERT_TRUE(spirv.valid()) << spirv.failure;
    MslCompileOptions options{};
    options.argument_buffers = false;
    const auto msl = compile_spirv_to_msl(spirv.spirv.data(),
                                          spirv.spirv.size(),
                                          ShaderStage::Compute, options);
    ASSERT_TRUE(msl.valid());
    const std::string text = msl.msl_text();
    std::smatch slot;
    ASSERT_TRUE(std::regex_search(text, slot,
                                  std::regex(R"(u0\w*\s*\[\[buffer\((\d+)\)\]\])")))
        << text;
    const unsigned uav_slot = static_cast<unsigned>(std::stoul(slot[1]));

    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl = text;
    auto pipeline = device.create_compute_pipeline(pd);
    ASSERT_TRUE(pipeline && pipeline->valid()) << text;

    BackendBufferDesc bd{};
    bd.byte_width = 16;
    bd.unordered_access = true;
    bd.shader_resource = true;
    const u32 sentinel[4] = {0xEEEEEEEEu, 0, 0, 0};
    auto buffer = device.create_buffer(bd, sentinel);
    ASSERT_TRUE(buffer);

    BackendDispatchCall call{};
    call.pipeline = pipeline.get();
    call.group_count_x = call.group_count_y = call.group_count_z = 1;
    call.threads_per_group_x = call.threads_per_group_y =
        call.threads_per_group_z = 1;
    call.buffers[uav_slot] = buffer.get();
    ASSERT_TRUE(device.dispatch(call));
    ASSERT_TRUE(device.wait_idle());

    u32 result = 0;
    ASSERT_TRUE(buffer->read(0, &result, sizeof(result)));
    EXPECT_EQ(result, cap)
        << "the loop body runs exactly `cap` times, then the guard breaks";
}

namespace {

using Words = std::vector<u32>;

Words operator+(Words a, const Words& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// Instructions on single lanes: `R` is a temp register, .x of it.
constexpr u32 kDst = 0x00100012u, kSrc = 0x0010000Au, kImm = 0x00004001u;
Words mov(u32 to, u32 literal) { return {0x05000036u, kDst, to, kImm, literal}; }
Words copy(u32 to, u32 from) { return {0x05000036u, kDst, to, kSrc, from}; }
Words with_literal(u32 opcode, u32 to, u32 from, u32 literal) {
    return {0x07000000u | opcode, kDst, to, kSrc, from, kImm, literal};
}
Words iadd(u32 to, u32 from, u32 literal) { return with_literal(30u, to, from, literal); }
Words ieq(u32 to, u32 from, u32 literal) { return with_literal(32u, to, from, literal); }
Words ige(u32 to, u32 from, u32 literal) { return with_literal(33u, to, from, literal); }
Words ilt(u32 to, u32 from, u32 literal) { return with_literal(34u, to, from, literal); }
Words ine(u32 to, u32 from, u32 literal) { return with_literal(39u, to, from, literal); }
Words ult(u32 to, u32 from, u32 literal) { return with_literal(79u, to, from, literal); }
Words uge(u32 to, u32 from, u32 literal) { return with_literal(80u, to, from, literal); }
Words breakc_nz(u32 r) { return {0x03040003u, kSrc, r}; }
Words breakc_z(u32 r) { return {0x03000003u, kSrc, r}; }
Words continuec_nz(u32 r) { return {0x03040008u, kSrc, r}; }
Words if_nz(u32 r) { return {0x0304001Fu, kSrc, r}; }
const Words kLoop = {0x01000030u}, kEndLoop = {0x01000016u}, kBreak = {0x01000002u},
            kContinue = {0x01000007u}, kElse = {0x01000012u}, kEndIf = {0x01000015u},
            kSwitchOnce = {0x0300004Cu, kImm, 0u, 0x0100000Au},  // switch l(0), default
            kEndSwitch = {0x01000017u};
/// r7.x counts iterations.
const Words kWork = iadd(7u, 7u, 1u);

/// A compute shader of one thread with eight temps: r5.x is an input, r7.x
/// is stored to u0 at the end.
DxbcContainer counting_program(const Words& body) {
    const Words words =
        Words{0x00050050u, 0u, 0x0100086Au,
              0x02000068u, 8u,                // dcl_temps 8
              0x0400009Bu, 1u, 1u, 1u,        // dcl_thread_group 1,1,1
              0x0300009Du, 0x0011E000u, 0u,   // dcl_uav_raw u0
              0x0200005Fu, 0x00020012u} +     // dcl_input vThreadID.x
        Words{0x04000036u, kDst, 5u, 0x0002000Au} + mov(7u, 0u) + body +
        Words{0x070000A6u, 0x0011E012u, 0u, kImm, 0u, 0x00100006u, 7u, 0x0100003Eu};
    DxbcContainer container{};
    container.shader_model_major = 5;
    container.stage = ShaderStage::Compute;
    container.bytecode.resize(words.size() * sizeof(u32));
    std::memcpy(container.bytecode.data(), words.data(), container.bytecode.size());
    const u32 total = static_cast<u32>(words.size());
    std::memcpy(container.bytecode.data() + 4, &total, sizeof(total));
    return container;
}

std::string metal_text(const DxbcContainer& container) {
    const auto spirv = translate_dxbc_to_spirv(container);
    EXPECT_TRUE(spirv.valid()) << spirv.failure;
    if (!spirv.valid()) return {};
    MslCompileOptions options{};
    options.argument_buffers = false;
    const auto msl = compile_spirv_to_msl(spirv.spirv.data(), spirv.spirv.size(),
                                          ShaderStage::Compute, options);
    EXPECT_TRUE(msl.valid());
    return msl.valid() ? msl.msl_text() : std::string{};
}

/// How many loops of the program carry the iteration guard.
u32 guards(const Words& body) {
    const std::string text = metal_text(counting_program(body));
    EXPECT_FALSE(text.empty());
    const std::string test = "> " + std::to_string(shader_loop_iteration_cap()) + "u)";
    u32 count = 0;
    for (auto at = text.find(test); at != std::string::npos; at = text.find(test, at + 1u)) ++count;
    return count;
}

/// fxc's `for (i = start; i < limit; i++)`.
Words counted_loop(u32 start, u32 limit) {
    return mov(0u, start) + kLoop + ige(1u, 0u, limit) + breakc_nz(1u) + kWork + iadd(0u, 0u, 1u) +
           kEndLoop;
}
/// The same loop as the DXIL lowering writes it: the next value in a
/// register of its own, copied where the loop goes round again.
Words lowered_loop(u32 start, u32 limit) {
    return mov(0u, start) + kSwitchOnce + kLoop + kWork + iadd(2u, 0u, 1u) + ieq(1u, 2u, limit) +
           if_nz(1u) + kBreak + kElse + copy(0u, 2u) + kContinue + kEndIf + kBreak + kEndLoop +
           kBreak + kEndSwitch;
}

} // namespace

TEST(LoopGuard, LoopsOfAConstantCountHaveNone) {
    const u32 cap = shader_loop_iteration_cap();
    ASSERT_NE(cap, 0u) << "guards disabled";
    EXPECT_EQ(guards(counted_loop(0u, 5u)), 0u);
    EXPECT_EQ(guards(counted_loop(3u, cap)), 0u);
    EXPECT_EQ(guards(lowered_loop(0u, 5u)), 0u);
    const auto with_test = [](const Words& test) {
        return mov(0u, 0u) + kLoop + test + kWork + iadd(0u, 0u, 1u) + kEndLoop;
    };
    EXPECT_EQ(guards(with_test(uge(1u, 0u, 5u) + breakc_nz(1u))), 0u);
    EXPECT_EQ(guards(with_test(ieq(1u, 0u, 5u) + breakc_nz(1u))), 0u);
    EXPECT_EQ(guards(with_test(ilt(1u, 0u, 5u) + breakc_z(1u))), 0u);
    EXPECT_EQ(guards(with_test(ult(1u, 0u, 5u) + breakc_z(1u))), 0u);
    EXPECT_EQ(guards(with_test(ine(1u, 0u, 5u) + breakc_z(1u))), 0u);
    // Another way out, and a continue after the test and the step.
    EXPECT_EQ(guards(mov(0u, 0u) + kLoop + breakc_nz(5u) + ige(1u, 0u, 5u) + breakc_nz(1u) +
                     iadd(0u, 0u, 1u) + continuec_nz(5u) + kWork + kEndLoop),
              0u);
    // A loop in a loop, each with its own counter.
    EXPECT_EQ(guards(mov(3u, 0u) + kLoop + ige(4u, 3u, 5u) + breakc_nz(4u) + counted_loop(0u, 5u) +
                     iadd(3u, 3u, 1u) + kEndLoop),
              0u);
}

// The DXIL lowering counts loops itself and says so before the loop.
TEST(LoopGuard, ACountedLoopHasNone) {
    const u32 cap = shader_loop_iteration_cap();
    ASSERT_NE(cap, 0u) << "guards disabled";
    const auto count = [](u32 most) {
        dxil_lower::Emitter e;
        const dxil_lower::Operand control = dxil_lower::imm4(most, most, most, most);
        e.inst(dxbc_vitreo_ext::kOpLoopCount, {&control});
        return e.code();
    };
    const Words loop = kLoop + breakc_nz(5u) + kWork + kEndLoop;
    EXPECT_EQ(guards(loop), 1u);
    EXPECT_EQ(guards(count(1u) + loop), 0u);
    EXPECT_EQ(guards(count(cap) + loop), 0u);
    EXPECT_EQ(guards(count(cap + 1u) + loop), 1u);
    // It holds for the next loop alone.
    EXPECT_EQ(guards(count(5u) + loop + loop), 1u);
    EXPECT_EQ(guards(count(5u) + kLoop + breakc_nz(5u) + loop + kEndLoop), 1u);
}

// Each of these runs an unknown or unlimited number of times, or could for
// all the translator can tell.
TEST(LoopGuard, EveryOtherLoopKeepsIt) {
    const u32 cap = shader_loop_iteration_cap();
    ASSERT_NE(cap, 0u) << "guards disabled";
    const Words test = ige(1u, 0u, 5u) + breakc_nz(1u);
    const Words step = iadd(0u, 0u, 1u);
    const auto loop = [](const Words& body) { return kLoop + body + kEndLoop; };
    const auto keeps = [](const char* what, const Words& body, u32 count = 1u) {
        EXPECT_EQ(guards(body), count) << what;
    };
    keeps("no exit", mov(0u, 0u) + loop(kWork + step));
    keeps("the start is an input", copy(0u, 5u) + loop(test + kWork + step));
    keeps("the start is written in a branch",
          mov(0u, 0u) + if_nz(5u) + copy(0u, 5u) + kEndIf + loop(test + kWork + step));
    keeps("the start is written in one arm",
          if_nz(5u) + mov(0u, 0u) + kEndIf + loop(test + kWork + step));
    keeps("the limit is above the cap", counted_loop(0u, cap + 1u));
    keeps("the limit is negative", counted_loop(0u, 0xFFFFFFFFu));
    keeps("the start is the limit and the step comes first",
          mov(0u, 5u) + loop(step + ieq(1u, 0u, 5u) + breakc_nz(1u) + kWork));
    keeps("the step passes the limit",
          mov(0u, 0u) + loop(ieq(1u, 0u, 5u) + breakc_nz(1u) + kWork + iadd(0u, 0u, 2u)));
    keeps("two steps",
          mov(0u, 0u) + loop(ieq(1u, 0u, 5u) + breakc_nz(1u) + step + kWork + step));
    keeps("the counter goes down", mov(0u, 0u) + loop(test + kWork + iadd(0u, 0u, 0xFFFFFFFFu)));
    keeps("the counter is set back", mov(0u, 0u) + loop(test + kWork + step + mov(0u, 0u)));
    keeps("the step is in a branch",
          mov(0u, 0u) + loop(test + kWork + if_nz(5u) + step + kEndIf));
    keeps("a continue goes round the step",
          mov(0u, 0u) + loop(test + kWork + continuec_nz(5u) + step));
    keeps("a continue goes round the test",
          mov(0u, 0u) + loop(step + continuec_nz(5u) + ieq(1u, 0u, 5u) + breakc_nz(1u) + kWork));
    keeps("the test is in a branch",
          mov(0u, 0u) + loop(if_nz(5u) + test + kEndIf + kWork + step));
    keeps("the test leaves a switch, not the loop",
          mov(0u, 0u) + loop(kSwitchOnce + test + kBreak + kEndSwitch + kWork + step));
    keeps("the exit is on the other result",
          mov(0u, 0u) + loop(ilt(1u, 0u, 5u) + breakc_nz(1u) + kWork + step));
    keeps("the exit reads another register",
          mov(0u, 0u) + loop(ige(1u, 0u, 5u) + breakc_nz(5u) + kWork + step));
    keeps("an inner loop steps the counter",
          mov(0u, 0u) + mov(3u, 0u) + loop(test + kWork + loop(ige(4u, 3u, 5u) + breakc_nz(4u) + step)),
          2u);
    // The lowered form: the copy has to be on the only way back, and take
    // the value the test saw.
    const auto lowered = [&](const Words& go_round, const Words& end) {
        return mov(0u, 0u) + loop(kWork + iadd(2u, 0u, 1u) + ieq(1u, 2u, 5u) + if_nz(1u) + kBreak +
                                  kElse + go_round + kEndIf + end);
    };
    EXPECT_EQ(guards(lowered(copy(0u, 2u) + kContinue, kBreak)), 0u);
    keeps("the end of the body is reached", lowered(if_nz(5u) + copy(0u, 2u) + kContinue + kEndIf, {}));
    keeps("a second continue",
          lowered(if_nz(5u) + kContinue + kEndIf + copy(0u, 2u) + kContinue, kBreak));
    keeps("another value is copied", lowered(copy(0u, 5u) + kContinue, kBreak));
}

// Both forms run their five iterations.
TEST(LoopGuard, LoopsWithoutAGuardRunTheirCountOnTheGpu) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    for (const Words& body : {counted_loop(0u, 5u), lowered_loop(0u, 5u)}) {
        // Only a loop the text shows to end is run without a guard.
        ASSERT_EQ(guards(body), 0u);
        const std::string text = metal_text(counting_program(body));
        std::smatch slot;
        ASSERT_TRUE(std::regex_search(text, slot, std::regex(R"(u0\w*\s*\[\[buffer\((\d+)\)\]\])")))
            << text;
        BackendComputePipelineDesc pd{};
        pd.compute_entry_point = "main0";
        pd.compute_shader_msl = text;
        pd.cache_key = std::hash<std::string>{}(text);
        auto pipeline = device.create_compute_pipeline(pd);
        ASSERT_TRUE(pipeline && pipeline->valid()) << text;
        BackendBufferDesc bd{};
        bd.byte_width = 16;
        bd.unordered_access = true;
        bd.shader_resource = true;
        const u32 sentinel[4] = {0xEEEEEEEEu, 0, 0, 0};
        auto buffer = device.create_buffer(bd, sentinel);
        ASSERT_TRUE(buffer);
        BackendDispatchCall call{};
        call.pipeline = pipeline.get();
        call.group_count_x = call.group_count_y = call.group_count_z = 1;
        call.threads_per_group_x = call.threads_per_group_y = call.threads_per_group_z = 1;
        call.buffers[static_cast<unsigned>(std::stoul(slot[1]))] = buffer.get();
        ASSERT_TRUE(device.dispatch(call));
        ASSERT_TRUE(device.wait_idle());
        u32 result = 0;
        ASSERT_TRUE(buffer->read(0, &result, sizeof(result)));
        EXPECT_EQ(result, 5u) << text;
    }
}
