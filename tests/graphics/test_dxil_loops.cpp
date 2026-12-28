// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_dxil_loops.cpp
/// @brief dxil_loop_count: which DXIL loops are known to end, and by when.
///        The functions are built by hand, value by value: an entry block 0,
///        a loop of blocks 1 (its header) and up, and a block after it.

#include <gtest/gtest.h>

#include "graphics/shaders/dxil_lower_internal.hpp"

#include <vector>

namespace vitreo::graphics::dxil_lower {
namespace {

constexpr u32 kVoid = 0, kBool = 1, kInt = 2, kShort = 3;
constexpr u32 kMost = 1u << 14;

class LoopFunction {
public:
    explicit LoopFunction(u32 blocks) {
        for (const u32 width : {0u, 1u, 32u, 16u}) {
            DxilType t{};
            t.kind = width == 0u ? DxilTypeKind::Void : DxilTypeKind::Integer;
            t.width = width;
            m.types.push_back(t);
        }
        DxilFunction callee;
        callee.name = "dx.op.flattenedThreadIdInGroup.i32";
        m.functions.push_back(callee);
        m.values.push_back({DxilValueKind::Function, kVoid, 0});
        fn.first_local = 1;
        fn.blocks.resize(blocks);
    }
    u32 constant(i64 v, u32 type = kInt) {
        DxilConstant c;
        c.kind = DxilConstantKind::Integer;
        c.bits = static_cast<u64>(v);
        fn.constants.push_back(c);
        return value(DxilValueKind::Constant, type, fn.constants.size() - 1);
    }
    /// An instruction with a result, at the end of @p block.
    u32 inst(u32 block, DxilOpcode op, u32 sub, u32 type, std::vector<u32> operands,
             std::vector<u32> blocks = {}) {
        const u32 id = value(DxilValueKind::Instruction, type, fn.instructions.size());
        push(block, op, sub, type, id, std::move(operands), std::move(blocks));
        return id;
    }
    u32 phi(u32 block, std::vector<u32> values, std::vector<u32> from) {
        return inst(block, DxilOpcode::Phi, 0, kInt, std::move(values), std::move(from));
    }
    void add_incoming(u32 phi, u32 v, u32 from) {
        DxilInstruction& i = fn.instructions[fn.locals[phi - fn.first_local].index];
        i.operands.push_back(v);
        i.blocks.push_back(from);
    }
    u32 binop(u32 block, DxilBinop o, u32 a, u32 b, u32 type = kInt) {
        return inst(block, DxilOpcode::Binop, static_cast<u32>(o), type, {a, b});
    }
    u32 cmp(u32 block, DxilPredicate p, u32 a, u32 b) {
        return inst(block, DxilOpcode::Cmp, static_cast<u32>(p), kBool, {a, b});
    }
    /// A value nothing is known about.
    u32 unknown(u32 block, u32 type = kInt) { return inst(block, DxilOpcode::Load, 0, type, {}); }
    u32 thread_index(u32 block) {
        return inst(block, DxilOpcode::Call, 0, kInt, {0u, constant(96)});
    }
    void branch(u32 block, u32 to) { push(block, DxilOpcode::Br, 0, kVoid, ~0u, {}, {to}); }
    void branch(u32 block, u32 condition, u32 if_true, u32 if_false) {
        push(block, DxilOpcode::Br, 0, kVoid, ~0u, {condition}, {if_true, if_false});
    }
    u32 count(const std::vector<bool>& body, std::vector<u32> latches, const std::vector<u32>& idom) {
        return dxil_loop_count(m, fn, DxilLoop{1, &body, std::move(latches), &idom}, kMost);
    }

    DxilModule m;
    DxilFunction fn;

private:
    u32 value(DxilValueKind kind, u32 type, usize index) {
        fn.locals.push_back({kind, type, static_cast<u32>(index)});
        return fn.first_local + static_cast<u32>(fn.locals.size()) - 1u;
    }
    void push(u32 block, DxilOpcode op, u32 sub, u32 type, u32 result, std::vector<u32> operands,
              std::vector<u32> blocks) {
        DxilInstruction i;
        i.op = op;
        i.sub = sub;
        i.type = type;
        i.result = result;
        i.operands = std::move(operands);
        i.blocks = std::move(blocks);
        fn.blocks[block].instructions.push_back(static_cast<u32>(fn.instructions.size()));
        fn.instructions.push_back(std::move(i));
    }
};

/// `for (i = start; i <predicate> limit; i = i <step_op> step)`: blocks 0 entry, 1
/// header with the test, 2 the body, 3 after the loop.
u32 count_for(i64 start, DxilPredicate predicate, i64 limit, DxilBinop step_op, i64 step) {
    LoopFunction f(4);
    f.branch(0, 1);
    const u32 i = f.phi(1, {f.constant(start)}, {0});
    f.branch(1, f.cmp(1, predicate, i, f.constant(limit)), 2, 3);
    f.add_incoming(i, f.binop(2, step_op, i, f.constant(step)), 2);
    f.branch(2, 1);
    return f.count({false, true, true, false}, {2}, {0, 0, 1, 1});
}

/// The same with the start @p make returns, for a counter that goes up.
template <typename Make>
u32 count_from(Make make, DxilPredicate predicate, i64 limit, i64 step, bool test_next = false) {
    LoopFunction f(4);
    const u32 start = make(f);
    f.branch(0, 1);
    const u32 i = f.phi(1, {start}, {0});
    if (test_next) {
        const u32 next = f.binop(1, DxilBinop::Add, i, f.constant(step));
        f.branch(1, f.cmp(1, predicate, next, f.constant(limit)), 2, 3);
        f.add_incoming(i, next, 2);
    } else {
        f.branch(1, f.cmp(1, predicate, i, f.constant(limit)), 2, 3);
        f.add_incoming(i, f.binop(2, DxilBinop::Add, i, f.constant(step)), 2);
    }
    f.branch(2, 1);
    return f.count({false, true, true, false}, {2}, {0, 0, 1, 1});
}

TEST(DxilLoops, ACounterFromAConstantIsRunToItsEnd) {
    using P = DxilPredicate;
    using B = DxilBinop;
    // The header runs once more than the body.
    EXPECT_EQ(count_for(0, P::ISlt, 5, B::Add, 1), 6u);
    EXPECT_EQ(count_for(-1, P::INe, 2, B::Add, 1), 4u);
    EXPECT_EQ(count_for(-1, P::ISle, 1, B::Add, 1), 4u);
    EXPECT_EQ(count_for(0, P::IUlt, 144, B::Add, 64), 4u);
    EXPECT_EQ(count_for(7, P::ISge, 0, B::Add, -1), 9u);
    EXPECT_EQ(count_for(7, P::ISgt, 0, B::Sub, 2), 5u);
    EXPECT_EQ(count_for(256, P::INe, 0, B::LShr, 1), 10u);
    EXPECT_EQ(count_for(1, P::IUlt, 1000, B::Mul, 3), 8u);
    EXPECT_EQ(count_for(9, P::ISlt, 5, B::Add, 1), 1u);
    EXPECT_EQ(count_for(0, P::ISlt, kMost - 1, B::Add, 1), kMost);
}

TEST(DxilLoops, ALoopThatRunsTooLongOrForeverHasNoCount) {
    using P = DxilPredicate;
    using B = DxilBinop;
    EXPECT_EQ(count_for(0, P::ISlt, kMost, B::Add, 1), 0u);
    EXPECT_EQ(count_for(0, P::ISlt, 5, B::Sub, 1), 0u);
    EXPECT_EQ(count_for(0, P::ISlt, 5, B::Add, 0), 0u);
    EXPECT_EQ(count_for(6, P::INe, 5, B::Add, 1), 0u);
    EXPECT_EQ(count_for(0, P::INe, 5, B::Add, 2), 0u);
    // A shift by the width has no defined result.
    EXPECT_EQ(count_for(4, P::INe, 0, B::LShr, 32), 0u);
}

TEST(DxilLoops, ACounterFromAnywhereHasACountWhenItClimbsToALimit) {
    using P = DxilPredicate;
    const auto thread = [](LoopFunction& f) { return f.thread_index(0); };
    const auto any = [](LoopFunction& f) { return f.unknown(0); };
    const auto masked = [](LoopFunction& f) {
        return f.binop(0, DxilBinop::And, f.unknown(0), f.constant(31));
    };
    EXPECT_EQ(count_from(thread, P::ISlt, 144, 64), 4u);
    EXPECT_EQ(count_from(thread, P::ISlt, 144, 64, true), 4u);
    EXPECT_EQ(count_from(masked, P::ISle, 99, 10), 11u);
    EXPECT_EQ(count_from(any, P::IUlt, 100, 1), 101u);
    // From -64 .. 959 to 0.
    const auto below_zero = [&](LoopFunction& f) {
        return f.binop(0, DxilBinop::Add, f.thread_index(0), f.constant(-64));
    };
    EXPECT_EQ(count_from(below_zero, P::ISlt, 0, 4), 17u);
    EXPECT_EQ(count_from(below_zero, P::IUlt, 100, 4), 26u);
    // From a negative number, or past the end of the type, it could go on
    // for billions of iterations.
    EXPECT_EQ(count_from(any, P::ISlt, 100, 1), 0u);
    EXPECT_EQ(count_from(any, P::IUlt, 100, 1, true), 0u);
    EXPECT_EQ(count_from(any, P::IUlt, 0xFFFFFFFFll, 2), 0u);
    EXPECT_EQ(count_from(thread, P::IUlt, 100, -1), 0u);
    EXPECT_EQ(count_from(thread, P::INe, 100, 1), 0u);
    EXPECT_EQ(count_from(thread, P::ISlt, 1 << 20, 1), 0u);
}

TEST(DxilLoops, TheTestMayStandAtTheEndOfTheBody) {
    // do { ... } while (++i != 5), one block.
    LoopFunction f(3);
    f.branch(0, 1);
    const u32 i = f.phi(1, {f.constant(0)}, {0});
    const u32 next = f.binop(1, DxilBinop::Add, i, f.constant(1));
    f.add_incoming(i, next, 1);
    f.branch(1, f.cmp(1, DxilPredicate::IEq, next, f.constant(5)), 2, 1);
    EXPECT_EQ(f.count({false, true, false}, {1}, {0, 0, 1}), 5u);
}

TEST(DxilLoops, OneKnownHalfOfAConditionIsEnough) {
    // while (i < 16 && <anything>)
    LoopFunction f(4);
    f.branch(0, 1);
    const u32 i = f.phi(1, {f.constant(0)}, {0});
    const u32 both = f.binop(1, DxilBinop::And, f.cmp(1, DxilPredicate::ISlt, i, f.constant(16)),
                             f.unknown(1, kBool), kBool);
    f.branch(1, both, 2, 3);
    f.add_incoming(i, f.binop(2, DxilBinop::Add, i, f.constant(1)), 2);
    f.branch(2, 1);
    EXPECT_EQ(f.count({false, true, true, false}, {2}, {0, 0, 1, 1}), 17u);
}

TEST(DxilLoops, ATestThatAnIterationCanSkipDoesNotCount) {
    // Block 2 tests, but block 1 can go straight to the latch 3.
    LoopFunction f(5);
    f.branch(0, 1);
    const u32 i = f.phi(1, {f.constant(0)}, {0});
    f.branch(1, f.unknown(1, kBool), 2, 3);
    f.branch(2, f.cmp(2, DxilPredicate::ISlt, i, f.constant(5)), 3, 4);
    f.add_incoming(i, f.binop(3, DxilBinop::Add, i, f.constant(1)), 3);
    f.branch(3, 1);
    EXPECT_EQ(f.count({false, true, true, true, false}, {3}, {0, 0, 1, 1, 2}), 0u);
}

TEST(DxilLoops, EveryWayBackMustStepTheCounter) {
    // Latch 2 steps the counter, latch 3 does so only if @p both.
    const auto count = [](bool both) {
        LoopFunction f(6);
        f.branch(0, 1);
        const u32 i = f.phi(1, {f.constant(0)}, {0});
        f.branch(1, f.cmp(1, DxilPredicate::ISlt, i, f.constant(5)), 4, 5);
        f.branch(4, f.unknown(4, kBool), 2, 3);
        f.add_incoming(i, f.binop(2, DxilBinop::Add, i, f.constant(1)), 2);
        f.branch(2, 1);
        f.add_incoming(i, both ? f.binop(3, DxilBinop::Add, i, f.constant(1)) : i, 3);
        f.branch(3, 1);
        return f.count({false, true, true, true, true, false}, {2, 3}, {0, 0, 4, 4, 1, 1});
    };
    EXPECT_EQ(count(true), 6u);
    EXPECT_EQ(count(false), 0u);
}

TEST(DxilLoops, AValueThatNamesItselfIsNotFollowed) {
    // Not valid SSA, but a module can say it.
    LoopFunction f(4);
    f.branch(0, 1);
    const u32 self = f.binop(1, DxilBinop::Add, 0, f.constant(1));
    f.fn.instructions[f.fn.locals[self - f.fn.first_local].index].operands[0] = self;
    f.branch(1, f.cmp(1, DxilPredicate::ISlt, self, f.constant(5)), 2, 3);
    f.branch(2, 1);
    EXPECT_EQ(f.count({false, true, true, false}, {2}, {0, 0, 1, 1}), 0u);
}

}  // namespace
}  // namespace vitreo::graphics::dxil_lower
