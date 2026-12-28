// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxbc_to_spirv_loop_bounds.cpp
/// @brief Loops that provably end after a constant number of iterations.
///
/// Every translated loop carries an iteration guard (translate_flow_loop).
/// The guard is a second exit with a counter in memory, and Metal does not
/// unroll a loop that has one. A loop whose own exit is certain needs none.

#include "graphics/shaders/dxbc_to_spirv_internal.hpp"

#include <map>
#include <optional>
#include <vector>

namespace vitreo::graphics::dxbc_spirv_detail {
namespace {

/// One component of a temp register.
using Lane = u32;
constexpr Lane kNoLane = ~0u;
[[nodiscard]] constexpr Lane lane_of(u32 reg, u32 component) {
    return reg * 4u + component;
}

struct Operand {
    enum class Kind : u8 { Other, Temp, Immediate } kind{Kind::Other};
    bool plain{true};  ///< No negate / abs modifier.
    u32 reg{0};
    u32 mask{0};       ///< Components written (a destination), else 0.
    u32 swizzle{0};
    std::array<u32, 4> value{};

    /// The temp lane this source feeds to destination component `c`.
    [[nodiscard]] Lane source_lane(u32 c) const {
        if (kind != Kind::Temp || !plain || mask != 0u) return kNoLane;
        return lane_of(reg, (swizzle >> (2u * c)) & 3u);
    }
    [[nodiscard]] std::optional<u32> literal(u32 c) const {
        if (kind != Kind::Immediate || !plain) return std::nullopt;
        return value[c];
    }
    [[nodiscard]] bool writes(Lane lane) const {
        return mask != 0u && lane / 4u == reg && ((mask >> (lane & 3u)) & 1u) != 0u;
    }
};

struct Instruction {
    Sm4Opcode opcode{};
    usize position{0};
    bool saturate{false};
    bool test_nonzero{false};
    std::vector<Operand> operands;

    [[nodiscard]] bool writes(Lane lane) const {
        for (const Operand& operand : operands) {
            if (operand.writes(lane)) return true;
        }
        return false;
    }
};

[[nodiscard]] bool is_declaration(u32 opcode) {
    return (opcode >= 88u && opcode <= 106u) || (opcode >= 143u && opcode <= 162u) ||
           opcode == 206u;
}
[[nodiscard]] bool is_hull_phase(u32 opcode) { return opcode >= 113u && opcode <= 116u; }

[[nodiscard]] bool is_call(Sm4Opcode opcode) {
    return opcode == Sm4Opcode::CALL || opcode == Sm4Opcode::CALLC ||
           opcode == Sm4Opcode::INTERFACE_CALL || opcode == Sm4Opcode::LABEL;
}
[[nodiscard]] bool opens(Sm4Opcode opcode) {
    return opcode == Sm4Opcode::IF || opcode == Sm4Opcode::SWITCH || opcode == Sm4Opcode::LOOP;
}
[[nodiscard]] bool closes(Sm4Opcode opcode) {
    return opcode == Sm4Opcode::ENDIF || opcode == Sm4Opcode::ENDSWITCH ||
           opcode == Sm4Opcode::ENDLOOP;
}
[[nodiscard]] bool is_flow(Sm4Opcode opcode) {
    switch (opcode) {
    case Sm4Opcode::ELSE: case Sm4Opcode::CASE: case Sm4Opcode::DEFAULT:
    case Sm4Opcode::BREAK: case Sm4Opcode::BREAKC: case Sm4Opcode::CONTINUE:
    case Sm4Opcode::CONTINUEC: case Sm4Opcode::RET: case Sm4Opcode::RETC:
        return true;
    default:
        return opens(opcode) || closes(opcode) || is_call(opcode);
    }
}

/// The program's instructions, or nothing if any token is not understood.
[[nodiscard]] std::vector<Instruction> decode_program(const DxbcContainer& container) {
    DxbcDecoder decoder(container.bytecode.data(), container.bytecode.size());
    std::vector<Instruction> program;
    if (!decoder.has_tokens(2)) return program;
    decoder.set_position(2);
    while (decoder.has_tokens(1)) {
        const usize position = decoder.position();
        const u32 token = decoder.read_token();
        const u32 opcode = token & 0x7FFu;
        if (opcode == 53u) {  // CUSTOMDATA: its length is the next DWORD.
            if (!decoder.has_tokens(1)) return {};
            const u32 length = decoder.read_token();
            if (length < 2u || !decoder.has_tokens(length - 2u)) return {};
            decoder.skip_tokens(length - 2u);
            continue;
        }
        const u32 length = decoder.decode_instruction_length(token);
        if (length == 0u || !decoder.has_tokens(length - 1u)) return {};
        const usize end = position + length;
        Instruction instruction;
        instruction.opcode = decoder.decode_opcode(token);
        instruction.position = position;
        instruction.saturate = (token & 0x2000u) != 0u;
        instruction.test_nonzero = (token & 0x40000u) != 0u;
        if (!is_declaration(opcode)) {
            for (u32 extended = token; (extended >> 31) != 0u;) {
                if (decoder.position() >= end) return {};
                extended = decoder.read_token();
            }
            while (decoder.position() < end) {
                // Mask selection names a destination: a source has a swizzle
                // or one selected component.
                const u32 selection = decoder.peek_token();
                Sm4Operand decoded;
                if (!decoder.decode_operand(decoded) || decoder.position() > end) return {};
                Operand operand;
                operand.plain = decoded.modifier == 0u;
                operand.swizzle = decoded.swizzle;
                if (decoded.type == Sm4OperandType::Temp) {
                    operand.kind = Operand::Kind::Temp;
                    operand.reg = decoded.index0;
                    if ((selection & 3u) != 2u) {
                        operand.mask = 0xFu;
                    } else if (((selection >> 2) & 3u) ==
                               static_cast<u32>(Sm4ComponentSelection::Mask)) {
                        operand.mask = decoded.write_mask;
                    }
                } else if (decoded.type == Sm4OperandType::Immediate32) {
                    operand.kind = Operand::Kind::Immediate;
                    std::memcpy(operand.value.data(), decoded.immediate, sizeof(operand.value));
                }
                instruction.operands.push_back(operand);
            }
        }
        decoder.set_position(end);
        program.push_back(std::move(instruction));
    }
    return program;
}

using KnownLanes = std::map<Lane, u32>;

class LoopProof {
public:
    LoopProof(const std::vector<Instruction>& program, usize loop, const KnownLanes& known,
              u32 most)
        : m_program(program), m_loop(loop), m_known(known), m_most(most) {}

    /// The loop leaves through one test of a counter against a literal. The
    /// counter starts at a known literal below it and goes up by exactly one
    /// in every iteration, and every iteration reaches the test.
    [[nodiscard]] bool ends() {
        if (!measure_body()) return false;
        for (usize i = m_loop + 1u; i < m_end; ++i) {
            if (depth(i) == 0u && ends_at(i)) return true;
        }
        return false;
    }

private:
    [[nodiscard]] u32 depth(usize i) const { return m_depth[i - m_loop]; }
    [[nodiscard]] u32 loop_depth(usize i) const { return m_loop_depth[i - m_loop]; }

    /// The matching ENDLOOP, and how deep each instruction of the body is.
    bool measure_body() {
        u32 depth = 0, loops = 0;
        m_depth.assign(1, 0u);
        m_loop_depth.assign(1, 0u);
        for (usize i = m_loop + 1u; i < m_program.size(); ++i) {
            const Sm4Opcode opcode = m_program[i].opcode;
            if (is_call(opcode) || is_hull_phase(static_cast<u32>(opcode))) return false;
            if (closes(opcode)) {
                if (depth == 0u) {
                    m_end = i;
                    return opcode == Sm4Opcode::ENDLOOP;
                }
                --depth;
                if (opcode == Sm4Opcode::ENDLOOP) --loops;
            }
            m_depth.push_back(depth);
            m_loop_depth.push_back(loops);
            if (opens(opcode)) ++depth;
            if (opcode == Sm4Opcode::LOOP) ++loops;
        }
        return false;
    }

    /// The one instruction of the body that writes `lane`; 0 if there is
    /// none or more than one.
    [[nodiscard]] usize only_write(Lane lane) const {
        usize found = 0;
        for (usize i = m_loop + 1u; i < m_end; ++i) {
            if (!m_program[i].writes(lane)) continue;
            if (found != 0u) return 0;
            found = i;
        }
        return found;
    }

    /// `to = from + 1`: the lane `from`, or kNoLane.
    [[nodiscard]] Lane incremented(usize i, Lane to) const {
        const Instruction& add = m_program[i];
        if (add.opcode != Sm4Opcode::IADD || add.saturate || add.operands.size() != 3u ||
            !add.operands[0].writes(to)) {
            return kNoLane;
        }
        const u32 c = to & 3u;
        if (add.operands[2].literal(c) == 1u) return add.operands[1].source_lane(c);
        if (add.operands[1].literal(c) == 1u) return add.operands[2].source_lane(c);
        return kNoLane;
    }
    /// `to = from`: the lane `from`, or kNoLane.
    [[nodiscard]] Lane copied(usize i, Lane to) const {
        const Instruction& move = m_program[i];
        if (move.opcode != Sm4Opcode::MOV || move.saturate || move.operands.size() != 2u ||
            !move.operands[0].writes(to)) {
            return kNoLane;
        }
        return move.operands[1].source_lane(to & 3u);
    }

    /// Instruction `i` compares and the next one leaves the loop on the
    /// result: `break_on` says on which.
    [[nodiscard]] bool leaves_on(usize i, Lane result, bool& break_on) const {
        const usize next = i + 1u;
        if (next >= m_end) return false;
        const Instruction& test = m_program[next];
        if ((test.opcode != Sm4Opcode::BREAKC && test.opcode != Sm4Opcode::IF) ||
            test.operands.size() != 1u || test.operands[0].source_lane(0) != result) {
            return false;
        }
        break_on = test.test_nonzero;
        if (test.opcode == Sm4Opcode::BREAKC) return true;
        for (usize k = next + 1u; k < m_end; ++k) {
            if (m_program[k].opcode == Sm4Opcode::BREAK) return true;
            if (is_flow(m_program[k].opcode)) return false;
        }
        return false;
    }

    [[nodiscard]] bool ends_at(usize test) const {
        const Instruction& compare = m_program[test];
        bool leave_if_true = false;
        switch (compare.opcode) {
        case Sm4Opcode::IEQ: case Sm4Opcode::IGE: case Sm4Opcode::UGE:
            leave_if_true = true;
            break;
        case Sm4Opcode::INE: case Sm4Opcode::ILT: case Sm4Opcode::ULT: break;
        default: return false;
        }
        if (compare.saturate || compare.operands.size() != 3u) return false;
        const Operand& result = compare.operands[0];
        if (result.kind != Operand::Kind::Temp) return false;
        for (u32 c = 0; c < 4u; ++c) {
            bool break_on = false;
            if (!result.writes(lane_of(result.reg, c)) ||
                !leaves_on(test, lane_of(result.reg, c), break_on) ||
                break_on != leave_if_true) {
                continue;
            }
            const Lane counter = compare.operands[1].source_lane(c);
            const auto limit = compare.operands[2].literal(c);
            if (counter != kNoLane && limit && *limit <= m_most &&
                counts_to(counter, *limit, test)) {
                return true;
            }
        }
        return false;
    }

    /// `tested` goes up by one per iteration and passes `limit`.
    [[nodiscard]] bool counts_to(Lane tested, u32 limit, usize test) const {
        const usize write = only_write(tested);
        if (write == 0u) return false;
        // `counter` lives across iterations; `next` is counter + 1. They are
        // one lane (iadd r, r, 1) or two (iadd n, r, 1 ... mov r, n).
        Lane counter = tested;
        usize step = write;
        if (incremented(write, tested) != tested) {
            Lane next = copied(write, tested);
            usize increment = 0;
            if (next != kNoLane) {
                increment = only_write(next);
            } else {
                next = tested;
                increment = write;
                counter = incremented(write, tested);
                if (counter == kNoLane || increment > test) return false;
                step = only_write(counter);
            }
            if (increment == 0u || step == 0u || counter == next || depth(increment) != 0u ||
                increment > step || incremented(increment, next) != counter ||
                copied(step, counter) != next) {
                return false;
            }
        }
        const auto start = m_known.find(counter);
        if (start == m_known.end() || start->second >= limit) return false;
        return steps_every_iteration(step, test);
    }

    /// Every way back to the loop's start passes `test` and `step`.
    [[nodiscard]] bool steps_every_iteration(usize step, usize test) const {
        if (loop_depth(step) != 0u) return false;
        usize own_continue = 0;
        if (depth(step) != 0u) {
            // In a branch: the continue that ends the branch is the only
            // way back, and the end of the body is not reached.
            for (usize i = step + 1u; i < m_end && own_continue == 0u; ++i) {
                if (m_program[i].opcode == Sm4Opcode::CONTINUE) own_continue = i;
                else if (is_flow(m_program[i].opcode)) return false;
            }
            if (own_continue == 0u || m_program[m_end - 1u].opcode != Sm4Opcode::BREAK ||
                depth(m_end - 1u) != 0u) {
                return false;
            }
        }
        for (usize i = m_loop + 1u; i < m_end; ++i) {
            const Sm4Opcode opcode = m_program[i].opcode;
            if ((opcode != Sm4Opcode::CONTINUE && opcode != Sm4Opcode::CONTINUEC) ||
                loop_depth(i) != 0u) {
                continue;
            }
            if (i < test || i < step || (own_continue != 0u && i != own_continue)) return false;
        }
        return true;
    }

    const std::vector<Instruction>& m_program;
    usize m_loop;
    usize m_end{0};
    const KnownLanes& m_known;
    u32 m_most;
    std::vector<u32> m_depth;
    std::vector<u32> m_loop_depth;
};

} // namespace

std::set<usize> loops_with_constant_bound(const DxbcContainer& container, u32 most) {
    const std::vector<Instruction> program = decode_program(container);
    std::set<usize> bounded;
    // The lanes that hold a known literal here. What a construct wrote is
    // forgotten at its end, everything at a loop, a call and a label.
    KnownLanes known;
    std::vector<KnownLanes> entered;
    for (usize i = 0; i < program.size(); ++i) {
        const Instruction& instruction = program[i];
        const Sm4Opcode opcode = instruction.opcode;
        if (opcode == Sm4Opcode::LOOP) {
            if (LoopProof(program, i, known, most).ends()) bounded.insert(instruction.position);
        }
        if (opcode == Sm4Opcode::IF || opcode == Sm4Opcode::SWITCH) {
            entered.push_back(known);
        } else if (opcode == Sm4Opcode::ELSE) {
            if (entered.empty()) return {};
            known = entered.back();
        } else if (opcode == Sm4Opcode::CASE || opcode == Sm4Opcode::DEFAULT) {
            // The first label is entered from the switch alone.
            if (i == 0u || program[i - 1u].opcode != Sm4Opcode::SWITCH) known.clear();
        } else if (opcode == Sm4Opcode::ENDIF || opcode == Sm4Opcode::ENDSWITCH) {
            if (entered.empty()) return {};
            entered.pop_back();
            known.clear();
        } else if (opcode == Sm4Opcode::LOOP || opcode == Sm4Opcode::ENDLOOP ||
                   is_call(opcode) || is_hull_phase(static_cast<u32>(opcode))) {
            known.clear();
        }
        for (const Operand& operand : instruction.operands) {
            for (u32 c = 0; c < 4u; ++c) {
                const Lane lane = lane_of(operand.reg, c);
                if (!operand.writes(lane)) continue;
                known.erase(lane);
                if (opcode != Sm4Opcode::MOV || instruction.saturate ||
                    instruction.operands.size() != 2u) {
                    continue;
                }
                if (const auto literal = instruction.operands[1].literal(c)) {
                    known[lane] = *literal;
                }
            }
        }
    }
    return bounded;
}

} // namespace vitreo::graphics::dxbc_spirv_detail
