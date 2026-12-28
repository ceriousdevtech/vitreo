// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxil_lower_loops.cpp
/// @brief How often a DXIL loop runs at most (dxil_loop_count).
///
/// The answer comes from running the loop's counters: starting from their
/// constant initial values, the integer expressions behind the exit test and
/// behind the counters' next values are evaluated once per iteration until the
/// test leaves the loop. A counter that starts at a value known only at run
/// time has a bound too when it climbs towards a constant limit.

#include "dxil_lower_internal.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <optional>

namespace vitreo::graphics::dxil_lower {
namespace {

constexpr u32 kUnknownNode = ~0u;

/// An integer of at most 32 bits, or nothing where it is not known.
using Value = std::optional<u32>;

[[nodiscard]] constexpr u32 mask_of(u32 width) {
    return width >= 32u ? ~0u : (1u << width) - 1u;
}
[[nodiscard]] constexpr i32 as_signed(u32 value, u32 width) {
    return static_cast<i32>(value << (32u - width)) >> (32u - width);
}

/// One operation of the evaluated expressions. The nodes are kept in order:
/// the operands of a node stand before it.
struct Node {
    enum class Kind : u8 { Constant, Counter, Binop, Cast, Compare, Select } kind{Kind::Constant};
    u32 sub{0};           ///< DxilBinop, DxilCast or DxilPredicate
    u32 width{32};        ///< Of the result; of the operands for a Compare
    u32 from{32};         ///< Cast: the operand's width
    u32 constant{0};      ///< Constant: the value; Counter: its index
    std::array<u32, 3> operand{kUnknownNode, kUnknownNode, kUnknownNode};
};

[[nodiscard]] Value binop(const Node& n, Value a, Value b) {
    const u32 mask = mask_of(n.width);
    const auto sub = static_cast<DxilBinop>(n.sub);
    // One known operand can settle these two.
    if (sub == DxilBinop::And && ((a && *a == 0u) || (b && *b == 0u))) return 0u;
    if (sub == DxilBinop::Or && ((a && *a == mask) || (b && *b == mask))) return mask;
    if (!a || !b) return std::nullopt;
    const i32 sa = as_signed(*a, n.width), sb = as_signed(*b, n.width);
    switch (sub) {
    case DxilBinop::Add: return (*a + *b) & mask;
    case DxilBinop::Sub: return (*a - *b) & mask;
    case DxilBinop::Mul: return (*a * *b) & mask;
    case DxilBinop::UDiv: if (*b != 0u) return *a / *b; break;
    case DxilBinop::URem: if (*b != 0u) return *a % *b; break;
    case DxilBinop::SDiv: if (sb > 0) return static_cast<u32>(sa / sb) & mask; break;
    case DxilBinop::SRem: if (sb > 0) return static_cast<u32>(sa % sb) & mask; break;
    // A shift by the width or more has no defined result.
    case DxilBinop::Shl: if (*b < n.width) return (*a << *b) & mask; break;
    case DxilBinop::LShr: if (*b < n.width) return *a >> *b; break;
    case DxilBinop::AShr: if (*b < n.width) return static_cast<u32>(sa >> *b) & mask; break;
    case DxilBinop::And: return *a & *b;
    case DxilBinop::Or: return *a | *b;
    case DxilBinop::Xor: return *a ^ *b;
    }
    return std::nullopt;
}

[[nodiscard]] Value compare(const Node& n, Value a, Value b) {
    if (!a || !b) return std::nullopt;
    const i32 sa = as_signed(*a, n.width), sb = as_signed(*b, n.width);
    switch (static_cast<DxilPredicate>(n.sub)) {
    case DxilPredicate::IEq: return *a == *b ? 1u : 0u;
    case DxilPredicate::INe: return *a != *b ? 1u : 0u;
    case DxilPredicate::IUgt: return *a > *b ? 1u : 0u;
    case DxilPredicate::IUge: return *a >= *b ? 1u : 0u;
    case DxilPredicate::IUlt: return *a < *b ? 1u : 0u;
    case DxilPredicate::IUle: return *a <= *b ? 1u : 0u;
    case DxilPredicate::ISgt: return sa > sb ? 1u : 0u;
    case DxilPredicate::ISge: return sa >= sb ? 1u : 0u;
    case DxilPredicate::ISlt: return sa < sb ? 1u : 0u;
    case DxilPredicate::ISle: return sa <= sb ? 1u : 0u;
    default: return std::nullopt;
    }
}

[[nodiscard]] Value evaluate(const Node& n, const std::vector<Value>& values,
                             const std::vector<Value>& counters) {
    const auto at = [&](u32 k) { return n.operand[k] == kUnknownNode ? Value{} : values[n.operand[k]]; };
    switch (n.kind) {
    case Node::Kind::Constant: return n.constant;
    case Node::Kind::Counter: return counters[n.constant];
    case Node::Kind::Binop: return binop(n, at(0), at(1));
    case Node::Kind::Compare: return compare(n, at(0), at(1));
    case Node::Kind::Select: {
        const Value c = at(0);
        return c ? at(*c != 0u ? 1u : 2u) : Value{};
    }
    case Node::Kind::Cast: {
        const Value v = at(0);
        if (!v) return v;
        return static_cast<DxilCast>(n.sub) == DxilCast::SExt
                   ? static_cast<u32>(as_signed(*v, n.from)) & mask_of(n.width)
                   : *v & mask_of(n.width);
    }
    }
    return std::nullopt;
}

class LoopCount {
public:
    LoopCount(const DxilModule& m, const DxilFunction& fn, const DxilLoop& loop, u32 most)
        : m_(m), fn_(fn), loop_(loop), most_(most) {}

    [[nodiscard]] u32 run() {
        for (u32 b = 0; b < fn_.blocks.size(); ++b) {
            if (!in_loop(b) || !every_iteration_passes(b)) continue;
            const DxilInstruction& exit = fn_.instructions[fn_.blocks[b].instructions.back()];
            if (exit.op != DxilOpcode::Br || exit.blocks.size() != 2u || exit.operands.empty() ||
                in_loop(exit.blocks[0]) == in_loop(exit.blocks[1])) {
                continue;
            }
            const bool leaves_on = !in_loop(exit.blocks[0]);
            if (const u32 n = run_counters(exit.operands[0], leaves_on)) return n;
            if (const u32 n = climbs_to_limit(exit.operands[0], leaves_on)) return n;
        }
        return 0;
    }

private:
    /// Longer or deeper expressions count as not known.
    static constexpr usize kMostNodes = 96;

    struct Counter {
        u32 phi{0};
        Value start;
        std::vector<u32> next;  ///< Per latch: the node of the next value
    };

    [[nodiscard]] bool in_loop(u32 block) const { return (*loop_.body)[block]; }

    /// Whether every way back to the header goes through @p block.
    [[nodiscard]] bool every_iteration_passes(u32 block) const {
        for (u32 latch : loop_.latches) {
            u32 d = latch;
            while (d != block && d != loop_.header) d = (*loop_.idom)[d];
            if (d != block) return false;
        }
        return !loop_.latches.empty();
    }

    [[nodiscard]] const DxilInstruction* instruction(u32 id) const {
        const DxilValue* v = m_.value(&fn_, id);
        return v != nullptr && v->kind == DxilValueKind::Instruction ? &fn_.instructions[v->index] : nullptr;
    }
    /// The width of an integer value of 1, 16 or 32 bits, else 0.
    [[nodiscard]] u32 width_of(u32 id) const {
        const u32 t = m_.type_of(&fn_, id);
        if (t >= m_.types.size() || m_.types[t].kind != DxilTypeKind::Integer) return 0;
        const u32 w = m_.types[t].width;
        return w == 1u || w == 16u || w == 32u ? w : 0u;
    }
    [[nodiscard]] Value constant(u32 id) const {
        u64 bits = 0;
        const u32 w = width_of(id);
        if (w == 0u || !m_.constant_int(&fn_, id, bits)) return std::nullopt;
        return static_cast<u32>(bits) & mask_of(w);
    }
    /// The phi's value on entry to the loop, when it is one constant.
    [[nodiscard]] Value start_of(const DxilInstruction& phi) const {
        Value start;
        for (usize k = 0; k < phi.blocks.size(); ++k) {
            if (in_loop(phi.blocks[k])) continue;
            const Value v = constant(phi.operands[k]);
            if (!v || (start && *start != *v)) return std::nullopt;
            start = v;
        }
        return start;
    }
    [[nodiscard]] const DxilInstruction* header_phi(u32 id) const {
        const DxilInstruction* inst = instruction(id);
        if (inst == nullptr || inst->op != DxilOpcode::Phi) return nullptr;
        for (u32 index : fn_.blocks[loop_.header].instructions) {
            if (fn_.instructions[index].op != DxilOpcode::Phi) break;
            if (fn_.instructions[index].result == id) return inst;
        }
        return nullptr;
    }

    // ---- counters that start at a constant ----

    /// The node of value @p id, or kUnknownNode.
    u32 node_of(u32 id) {
        if (const auto it = known_nodes_.find(id); it != known_nodes_.end()) return it->second;
        if (nodes_.size() >= kMostNodes || depth_ >= kMostNodes) return kUnknownNode;
        ++depth_;
        const u32 at = make_node(id);
        --depth_;
        known_nodes_[id] = at;
        return at;
    }
    u32 add(Node n) {
        nodes_.push_back(n);
        return static_cast<u32>(nodes_.size()) - 1u;
    }
    u32 make_node(u32 id) {
        Node n;
        n.width = width_of(id);
        if (n.width == 0u) return kUnknownNode;
        if (const Value v = constant(id)) {
            n.constant = *v;
            return add(n);
        }
        const DxilInstruction* inst = instruction(id);
        if (inst == nullptr) return kUnknownNode;
        n.sub = inst->sub;
        switch (inst->op) {
        case DxilOpcode::Phi:
            if (header_phi(id) == nullptr) return kUnknownNode;
            n.kind = Node::Kind::Counter;
            n.constant = static_cast<u32>(counters_.size());
            counters_.push_back({id, start_of(*inst), {}});
            return add(n);
        case DxilOpcode::Binop: n.kind = Node::Kind::Binop; break;
        case DxilOpcode::Select: n.kind = Node::Kind::Select; break;
        case DxilOpcode::Cmp:
            n.kind = Node::Kind::Compare;
            n.width = width_of(inst->operands[0]);
            break;
        case DxilOpcode::Cast: {
            const auto cast = static_cast<DxilCast>(inst->sub);
            if (cast != DxilCast::Trunc && cast != DxilCast::ZExt && cast != DxilCast::SExt) return kUnknownNode;
            n.kind = Node::Kind::Cast;
            n.from = width_of(inst->operands[0]);
            if (n.from == 0u) return kUnknownNode;
            break;
        }
        default: return kUnknownNode;
        }
        if (n.width == 0u) return kUnknownNode;
        for (usize k = 0; k < inst->operands.size() && k < n.operand.size(); ++k) {
            n.operand[k] = node_of(inst->operands[k]);
        }
        return add(n);
    }

    /// Whether node @p test can have a known value in every iteration. A limit
    /// read from a buffer has none: no use in running such a loop.
    [[nodiscard]] bool stays_known(u32 test) const {
        std::vector<bool> counter, node(nodes_.size());
        for (const Counter& c : counters_) counter.push_back(c.start.has_value());
        for (bool changed = true; changed;) {
            for (usize i = 0; i < nodes_.size(); ++i) {
                const Node& n = nodes_[i];
                const auto at = [&](u32 k) { return n.operand[k] != kUnknownNode && node[n.operand[k]]; };
                switch (n.kind) {
                case Node::Kind::Constant: node[i] = true; break;
                case Node::Kind::Counter: node[i] = counter[n.constant]; break;
                case Node::Kind::Cast: node[i] = at(0); break;
                case Node::Kind::Compare: node[i] = at(0) && at(1); break;
                case Node::Kind::Select: node[i] = at(0) && (at(1) || at(2)); break;
                case Node::Kind::Binop: {
                    // One known operand can be enough for these two.
                    const auto sub = static_cast<DxilBinop>(n.sub);
                    node[i] = sub == DxilBinop::And || sub == DxilBinop::Or ? at(0) || at(1) : at(0) && at(1);
                    break;
                }
                }
            }
            changed = false;
            for (usize k = 0; k < counters_.size(); ++k) {
                const auto known = [&](u32 next) { return next != kUnknownNode && node[next]; };
                if (counter[k] && !std::ranges::all_of(counters_[k].next, known)) {
                    counter[k] = false;
                    changed = true;
                }
            }
        }
        return node[test];
    }

    [[nodiscard]] u32 run_counters(u32 condition, bool leaves_on) {
        nodes_.clear();
        counters_.clear();
        known_nodes_.clear();
        const u32 test = node_of(condition);
        if (test == kUnknownNode) return 0;
        // What the test needs of the iteration before, and what that needs.
        for (usize k = 0; k < counters_.size(); ++k) {
            const DxilInstruction& phi = *instruction(counters_[k].phi);
            std::vector<u32> next;
            for (usize i = 0; i < phi.blocks.size(); ++i) {
                if (in_loop(phi.blocks[i])) next.push_back(node_of(phi.operands[i]));
            }
            counters_[k].next = std::move(next);
        }
        if (!stays_known(test)) return 0;
        std::vector<Value> state, values(nodes_.size());
        for (const Counter& c : counters_) state.push_back(c.start);
        for (u32 n = 1; n <= most_; ++n) {
            for (usize i = 0; i < nodes_.size(); ++i) values[i] = evaluate(nodes_[i], values, state);
            if (values[test] && (*values[test] != 0u) == leaves_on) return n;
            std::vector<Value> after;
            for (const Counter& c : counters_) {
                Value v;
                for (usize i = 0; i < c.next.size(); ++i) {
                    const Value one = c.next[i] == kUnknownNode ? Value{} : values[c.next[i]];
                    if (!one || (i != 0u && *one != *v)) {
                        v.reset();
                        break;
                    }
                    v = one;
                }
                after.push_back(v);
            }
            if (after == state) return 0;  // nothing moves: the test never changes
            state = std::move(after);
        }
        return 0;
    }

    // ---- counters that start anywhere ----

    /// What a 32-bit value can be, read as a signed number.
    struct Range {
        i64 low{std::numeric_limits<i32>::min()};
        i64 high{std::numeric_limits<i32>::max()};
    };
    [[nodiscard]] Range range_of(u32 id, u32 depth = 0) const {
        const DxilInstruction* inst = instruction(id);
        if (width_of(id) != 32u || depth > 4u) return {};
        if (const Value v = constant(id)) return {static_cast<i32>(*v), static_cast<i32>(*v)};
        if (inst == nullptr) return {};
        if (inst->op == DxilOpcode::Call && inst->operands.size() >= 2u) {
            // ThreadIdInGroup and FlattenedThreadIdInGroup: a group has at
            // most 1024 threads (D3D11_CS_THREAD_GROUP_MAX_THREADS_PER_GROUP).
            const DxilFunction* callee = m_.function_of(inst->operands[0]);
            const Value opcode = constant(inst->operands[1]);
            if (callee != nullptr && callee->name.rfind("dx.op.", 0) == 0 && opcode &&
                (*opcode == 95u || *opcode == 96u)) {
                return {0, 1023};
            }
        } else if (inst->op == DxilOpcode::Binop) {
            const Value b = constant(inst->operands[1]);
            if (!b) return {};
            const i32 by = static_cast<i32>(*b);
            switch (static_cast<DxilBinop>(inst->sub)) {
            case DxilBinop::And: if (by >= 0) return {0, by}; break;
            case DxilBinop::LShr: if (by > 0 && by < 32) return {0, ~0u >> by}; break;
            case DxilBinop::URem: if (by > 0) return {0, by - 1}; break;
            case DxilBinop::Add: {
                Range r = range_of(inst->operands[0], depth + 1u);
                r.low += by;
                r.high += by;
                if (r.low >= Range{}.low && r.high <= Range{}.high) return r;
                break;
            }
            default: break;
            }
        }
        return {};
    }

    /// The loop goes on only while a counter, or its next value, is below a
    /// constant, and the counter goes up by a constant in every iteration.
    [[nodiscard]] u32 climbs_to_limit(u32 condition, bool leaves_on) const {
        const DxilInstruction* test = instruction(condition);
        if (test == nullptr || test->op != DxilOpcode::Cmp || width_of(test->operands[0]) != 32u) return 0;
        const Value right = constant(test->operands[1]);
        if (!right) return 0;
        const auto predicate = static_cast<DxilPredicate>(test->sub);
        bool is_signed = false, inclusive = false, below = false;
        switch (predicate) {
        case DxilPredicate::IUlt: below = true; break;
        case DxilPredicate::IUle: below = inclusive = true; break;
        case DxilPredicate::IUge: break;
        case DxilPredicate::IUgt: inclusive = true; break;
        case DxilPredicate::ISlt: is_signed = below = true; break;
        case DxilPredicate::ISle: is_signed = below = inclusive = true; break;
        case DxilPredicate::ISge: is_signed = true; break;
        case DxilPredicate::ISgt: is_signed = inclusive = true; break;
        default: return 0;
        }
        if (below == leaves_on) return 0;
        // The first value that leaves.
        const i64 limit = (is_signed ? static_cast<i64>(static_cast<i32>(*right)) : static_cast<i64>(*right)) +
                          (inclusive ? 1 : 0);
        const DxilInstruction* phi = header_phi(test->operands[0]);
        const bool tests_next = phi == nullptr;
        if (tests_next) {
            const DxilInstruction* next = instruction(test->operands[0]);
            if (next == nullptr || next->op != DxilOpcode::Binop) return 0;
            phi = header_phi(next->operands[0]);
            if (phi == nullptr || !step_of(*next, *phi)) return 0;
        }
        u32 step = 0;
        i64 low = Range{}.high, high = Range{}.low;
        for (usize k = 0; k < phi->blocks.size(); ++k) {
            if (!in_loop(phi->blocks[k])) {
                const Range start = range_of(phi->operands[k]);
                low = std::min(low, start.low);
                high = std::max(high, start.high);
                continue;
            }
            const DxilInstruction* next = instruction(phi->operands[k]);
            const Value by = next != nullptr ? step_of(*next, *phi) : Value{};
            if (!by || (step != 0u && step != *by)) return 0;
            step = *by;
        }
        if (low > high) return 0;
        if (!is_signed && low < 0) {  // the unsigned numbers from there
            low = 0;
            high = std::numeric_limits<u32>::max();
        }
        // No tested value may have wrapped around the type's end.
        const i64 end = is_signed ? 0x80000000ll : 0x100000000ll;
        if (step == 0u || limit + step > end || high + (tests_next ? step : 0u) >= end) return 0;
        const i64 runs = limit > low ? (limit - low + step - 1) / step + 1 : 1;
        return runs <= most_ ? static_cast<u32>(runs) : 0u;
    }
    /// The constant in `next = phi + constant`, from 1 to 2^31 - 1.
    [[nodiscard]] Value step_of(const DxilInstruction& next, const DxilInstruction& phi) const {
        if (next.op != DxilOpcode::Binop || static_cast<DxilBinop>(next.sub) != DxilBinop::Add ||
            next.operands[0] != phi.result) {
            return std::nullopt;
        }
        const Value by = constant(next.operands[1]);
        return by && *by != 0u && *by <= 0x7FFFFFFFu ? by : Value{};
    }

    const DxilModule& m_;
    const DxilFunction& fn_;
    const DxilLoop& loop_;
    u32 most_;
    std::vector<Node> nodes_;
    std::vector<Counter> counters_;
    std::map<u32, u32> known_nodes_;
    usize depth_{0};
};

}  // namespace

u32 dxil_loop_count(const DxilModule& m, const DxilFunction& fn, const DxilLoop& loop, u32 most) {
    return LoopCount(m, fn, loop, most).run();
}

}  // namespace vitreo::graphics::dxil_lower
