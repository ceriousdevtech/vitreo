// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxbc_to_spirv_scan_stage.cpp
/// @brief Stage-declaration scans of the DXBC program.

#include "graphics/shaders/dxbc_to_spirv_internal.hpp"
#include "graphics/shaders/dxbc_vitreo_ext.hpp"

#include <bit>

namespace vitreo::graphics {
namespace {

bool cull_literal_never_rejects(const dxbc_spirv_detail::Sm4Operand& src, u32 lanes) {
    using namespace dxbc_spirv_detail;
    if (src.type != Sm4OperandType::Immediate32 || src.modifier != 0u) return false;
    for (u32 lane = 0; lane < 4; ++lane) {
        if ((lanes & (1u << lane)) == 0) continue;
        const u32 bits = std::bit_cast<u32>(src.immediate[lane]);
        const u32 magnitude = bits & 0x7FFFFFFFu;
        // D3D11.3 15.4.2: NaN and negative nonzero values are out.
        if (magnitude > 0x7F800000u || ((bits >> 31u) != 0u && magnitude != 0)) return false;
    }
    return true;
}

bool prove_cull_distance_writes(const DxbcContainer& container) {
    using namespace dxbc_spirv_detail;
    if (container.stage != ShaderStage::Vertex) return false;

    std::map<u32, u32> pending;
    for (const auto& output : container.output_signature) {
        if (output.system_value_type != 3u) continue;  // D3D_NAME_CULL_DISTANCE
        if (output.component_mask == 0) return false;
        pending[output.register_num] |= output.component_mask;
    }
    if (pending.empty()) return false;
    const auto cull_masks = pending;

    DxbcDecoder scan(container.bytecode.data(), container.bytecode.size());
    if (!scan.has_tokens(2)) return false;
    scan.set_sm51_resource_operands(container.is_sm51_plus());
    scan.skip_tokens(2);
    while (scan.has_tokens(1)) {
        const u32 token = scan.read_token();
        const auto opcode = scan.decode_opcode(token);
        const u32 number = static_cast<u32>(opcode);
        const u32 length = scan.decode_instruction_length(token);
        if (length == 0 || !scan.has_tokens(length - 1u)) return false;
        const usize end = scan.position() + length - 1u;
        if ((number >= 88u && number <= 106u) ||  // SM4 declarations
            (number >= 156u && number <= 162u)) { // SM5 resource declarations
            scan.set_position(end);
            continue;
        }
        if ((token >> 31u) != 0u) return false;
        if (opcode == Sm4Opcode::RET) {
            // No branches or alternate returns are admitted by this proof.
            if (length != 1 || scan.has_tokens(1)) return false;
            return std::all_of(pending.begin(), pending.end(),
                               [](const auto& entry) { return entry.second == 0; });
        }
        // Only straight-line instructions with one destination. The ordinary
        // LD opcodes have no extra status destination; their tiled variants
        // use distinct opcodes and are not admitted here.
        u32 sources = 0;
        bool can_saturate = true;
        switch (opcode) {
        case Sm4Opcode::MOV:
        case Sm4Opcode::RCP: case Sm4Opcode::RSQ: case Sm4Opcode::SQRT:
            sources = 1;
            break;
        case Sm4Opcode::ADD: case Sm4Opcode::MUL:
        case Sm4Opcode::DP2: case Sm4Opcode::DP3: case Sm4Opcode::DP4:
        case Sm4Opcode::MIN: case Sm4Opcode::MAX:
            sources = 2;
            break;
        case Sm4Opcode::MOVC: case Sm4Opcode::MAD:
            sources = 3;
            break;
        case Sm4Opcode::LD: case Sm4Opcode::LD_RAW:
            sources = 2;
            can_saturate = false;
            break;
        case Sm4Opcode::LD_STRUCTURED:
            sources = 3;
            can_saturate = false;
            break;
        case Sm4Opcode::NOP:
            if (length != 1) return false;
            continue;
        default:
            return false;
        }

        Sm4Operand dst;
        const u32 dst_token = scan.peek_token();
        scan.begin_instruction_operands();
        if (scan.position() == end || !scan.decode_operand(dst) || scan.position() > end ||
            (dst.type != Sm4OperandType::Output && dst.type != Sm4OperandType::Temp) ||
            ((dst_token >> 20u) & 3u) != 1u || dst.index0_relative || dst.write_mask == 0) {
            return false;
        }
        std::array<Sm4Operand, 3> operands{};
        for (u32 i = 0; i < sources; ++i) {
            if (scan.position() == end || !scan.decode_operand(operands[i]) ||
                scan.position() > end) {
                return false;
            }
        }
        if (scan.position() != end) return false;
        const auto mask = cull_masks.find(dst.index0);
        if (dst.type == Sm4OperandType::Output && mask != cull_masks.end()) {
            const u32 lanes = dst.write_mask & mask->second;
            if (lanes != 0) {
                u32& needed = pending.at(dst.index0);
                if ((lanes & needed) != lanes) return false;
                const bool saturate = (token & 0x2000u) != 0u;
                if (!(can_saturate && saturate)) {
                    // The admitted floating-point instructions route _sat
                    // through store_vec4, which clamps to [0, 1] and maps NaN
                    // to zero. Without that clamp only known moves qualify.
                    if (opcode == Sm4Opcode::MOV) {
                        if (!cull_literal_never_rejects(operands[0], lanes)) return false;
                    } else if (opcode == Sm4Opcode::MOVC) {
                        // Both selections must be safe for every swizzle.
                        if (!cull_literal_never_rejects(operands[1], 0xFu) ||
                            !cull_literal_never_rejects(operands[2], 0xFu)) return false;
                    } else {
                        return false;
                    }
                }
                needed &= ~lanes;
            }
        }
    }
    return false;
}

} // namespace

bool vertex_cull_distances_never_reject(const DxbcContainer& container) {
    return prove_cull_distance_writes(container);
}

bool vertex_cull_distances_constant_per_instance(const DxbcContainer& container,
                                                 u32 instance_inputs) {
    using namespace dxbc_spirv_detail;
    if (container.stage != ShaderStage::Vertex) return false;
    using Lanes = std::array<usize, 4>;
    using Registers = std::map<u64, Lanes>;
    constexpr u64 output_key = u64{1} << 32;
    std::map<u64, u32> cull_masks;
    for (const auto& output : container.output_signature) {
        if (output.system_value_type != 3u) continue; // D3D_NAME_CULL_DISTANCE
        if (!output.component_mask) return false;
        cull_masks[output_key | output.register_num] |= output.component_mask;
    }
    if (cull_masks.empty()) return false;

    // A nonzero definition identifies a component computed from instance
    // inputs, immutable draw state or earlier invariant components.
    struct Branch {
        Registers entry;
        std::optional<Registers> then_arm;
        bool invariant;
    };
    Registers registers;
    std::vector<Branch> branches;
    const auto invariant_register = [&](Sm4OperandType type, u32 index, u32 lane) {
        if (type == Sm4OperandType::Input) {
            return index < 32u && (instance_inputs & (1u << index)) != 0u;
        }
        if (type != Sm4OperandType::Temp || lane >= 4u) return false;
        const auto reg = registers.find(index);
        return reg != registers.end() && reg->second[lane] != 0;
    };
    const auto invariant_index = [&](const Sm4Operand& operand) {
        return (!operand.index0_relative ||
                invariant_register(operand.index0_relative_type, operand.index0_relative_register,
                                   operand.index0_relative_component)) &&
               (!operand.index1_relative ||
                invariant_register(operand.relative_type, operand.relative_index0,
                                   operand.relative_component)) &&
               (!operand.register_relative ||
                invariant_register(operand.register_relative_type, operand.register_relative_register,
                                   operand.register_relative_component));
    };
    const auto invariant_source = [&](const Sm4Operand& operand, u32 lane) {
        if (operand.type == Sm4OperandType::Immediate32) return true;
        if (operand.type == Sm4OperandType::ConstantBuffer ||
            operand.type == Sm4OperandType::ImmediateConstantBuffer) {
            return invariant_index(operand);
        }
        return !operand.index0_relative && !operand.index1_relative && !operand.register_relative &&
               invariant_register(operand.type, operand.index0,
                                  (operand.swizzle >> (2u * lane)) & 3u);
    };

    DxbcDecoder scan(container.bytecode.data(), container.bytecode.size());
    if (!scan.has_tokens(2)) return false;
    scan.set_sm51_resource_operands(container.is_sm51_plus());
    scan.skip_tokens(2);
    while (scan.has_tokens(1)) {
        const u32 token = scan.read_token();
        const auto opcode = scan.decode_opcode(token);
        const u32 number = static_cast<u32>(opcode);
        if (number == 53u) { // CUSTOMDATA uses a separate length word.
            if (!scan.has_tokens(1)) return false;
            const u32 length = scan.read_token();
            if (length < 2u || !scan.has_tokens(length - 2u)) return false;
            scan.skip_tokens(length - 2u);
            continue;
        }
        const u32 length = scan.decode_instruction_length(token);
        if (!length || !scan.has_tokens(length - 1u)) return false;
        const usize end = scan.position() + length - 1u;
        if ((number >= 88u && number <= 106u) || number == 161u || number == 162u) {
            scan.set_position(end);
            continue;
        }
        // Resource dimensions and texel offsets are uniform opcode literals.
        for (u32 extension = token; (extension >> 31u) != 0;) {
            if (scan.position() >= end) return false;
            extension = scan.read_token();
            const u32 kind = extension & 0x3Fu;
            if (kind < 1u || kind > 3u) return false;
        }
        scan.begin_instruction_operands();
        const auto decode = [&](Sm4Operand& operand) {
            return scan.position() < end && scan.decode_operand(operand) && scan.position() <= end;
        };
        switch (opcode) {
        case Sm4Opcode::RET:
            if (length != 1u || scan.has_tokens(1) || !branches.empty()) return false;
            for (const auto& [key, mask] : cull_masks) {
                const auto reg = registers.find(key);
                if (reg == registers.end()) return false;
                for (u32 lane = 0; lane < 4; ++lane) {
                    if ((mask & (1u << lane)) && !reg->second[lane]) return false;
                }
            }
            return true;
        case Sm4Opcode::IF: {
            Sm4Operand cond;
            if (!decode(cond) || scan.position() != end || branches.size() >= 32u) return false;
            branches.push_back({registers, {}, invariant_source(cond, 0u)});
            continue;
        }
        case Sm4Opcode::ELSE:
            if (length != 1u || branches.empty() || branches.back().then_arm) return false;
            branches.back().then_arm = std::move(registers);
            registers = std::move(branches.back().entry);
            continue;
        case Sm4Opcode::ENDIF: {
            if (length != 1u || branches.empty()) return false;
            auto& branch = branches.back();
            const Registers& other = branch.then_arm ? *branch.then_arm : branch.entry;
            for (auto& [key, lanes] : registers) {
                const auto alternative = other.find(key);
                for (u32 lane = 0; lane < 4; ++lane) {
                    const usize left = lanes[lane];
                    const usize right = alternative == other.end() ? 0 : alternative->second[lane];
                    // Across a divergent condition a value must come from the
                    // same definition before the branch. A uniform condition
                    // selects the same arm for every vertex in the instance.
                    lanes[lane] = left == right ? left :
                        (branch.invariant && left && right ? end : 0);
                }
            }
            branches.pop_back();
            continue;
        }
        case Sm4Opcode::NOP:
            if (length != 1u) return false;
            continue;
        default:
            break;
        }

        u32 destinations = 1;
        u32 sources = 0;
        u32 shared_lanes = 0;
        bool resource_load = false;
        bool explicit_sample = false;
        const bool draw_parameter = number == dxbc_vitreo_ext::kOpDrawParam;
        if (draw_parameter) {
            // Both SM6.8 original start locations are uniform across the draw.
            Sm4Operand parameter;
            if (!decode(parameter) || parameter.type != Sm4OperandType::Immediate32 ||
                parameter.modifier != 0 || std::bit_cast<u32>(parameter.immediate[0]) > 1u) {
                return false;
            }
        } else switch (opcode) {
        case Sm4Opcode::MOV: case Sm4Opcode::FRC: case Sm4Opcode::EXP:
        case Sm4Opcode::LOG: case Sm4Opcode::RCP: case Sm4Opcode::RSQ:
        case Sm4Opcode::SQRT: case Sm4Opcode::INEG: case Sm4Opcode::NOT:
        case Sm4Opcode::ITOF: case Sm4Opcode::UTOF: case Sm4Opcode::FTOI: case Sm4Opcode::FTOU:
        case Sm4Opcode::F16TOF32: case Sm4Opcode::F32TOF16:
        case Sm4Opcode::ROUND_NE: case Sm4Opcode::ROUND_NI:
        case Sm4Opcode::ROUND_PI: case Sm4Opcode::ROUND_Z:
        case Sm4Opcode::COUNTBITS: case Sm4Opcode::FIRSTBIT_HI:
        case Sm4Opcode::FIRSTBIT_LO: case Sm4Opcode::FIRSTBIT_SHI:
        case Sm4Opcode::BFREV:
            sources = 1;
            break;
        case Sm4Opcode::SINCOS:
            destinations = 2;
            sources = 1;
            break;
        case Sm4Opcode::DP2:
        case Sm4Opcode::DP3:
        case Sm4Opcode::DP4:
            shared_lanes = opcode == Sm4Opcode::DP2 ? 2u : opcode == Sm4Opcode::DP3 ? 3u : 4u;
            sources = 2;
            break;
        case Sm4Opcode::IMUL: case Sm4Opcode::UMUL: case Sm4Opcode::UDIV:
        case Sm4Opcode::UADDC: case Sm4Opcode::USUBB:
            destinations = 2;
            sources = 2;
            break;
        case Sm4Opcode::ADD: case Sm4Opcode::MUL: case Sm4Opcode::DIV:
        case Sm4Opcode::MIN: case Sm4Opcode::MAX: case Sm4Opcode::IADD:
        case Sm4Opcode::IMIN: case Sm4Opcode::IMAX: case Sm4Opcode::UMIN: case Sm4Opcode::UMAX:
        case Sm4Opcode::AND: case Sm4Opcode::OR: case Sm4Opcode::XOR:
        case Sm4Opcode::ISHL: case Sm4Opcode::ISHR: case Sm4Opcode::USHR:
        case Sm4Opcode::EQ: case Sm4Opcode::NE: case Sm4Opcode::LT: case Sm4Opcode::GE:
        case Sm4Opcode::IEQ: case Sm4Opcode::INE: case Sm4Opcode::ILT: case Sm4Opcode::IGE:
        case Sm4Opcode::ULT: case Sm4Opcode::UGE:
            sources = 2;
            break;
        case Sm4Opcode::MAD: case Sm4Opcode::IMAD: case Sm4Opcode::UMAD:
        case Sm4Opcode::MOVC: case Sm4Opcode::UBFE: case Sm4Opcode::IBFE:
            sources = 3;
            break;
        case Sm4Opcode::BFI:
            sources = 4;
            break;
        case Sm4Opcode::SWAPC:
            destinations = 2;
            sources = 3;
            break;
        case Sm4Opcode::LD: case Sm4Opcode::LD_RAW: case Sm4Opcode::LD_STRUCTURED:
            resource_load = true;
            shared_lanes = opcode == Sm4Opcode::LD ? 4u : 1u;
            sources = opcode == Sm4Opcode::LD_STRUCTURED ? 3u : 2u;
            break;
        case Sm4Opcode::SAMPLE_L: case Sm4Opcode::SAMPLE_C_LZ: case Sm4Opcode::SAMPLE_D:
            // These samples use an explicit level, reference or gradients.
            // They have no shader-side writes or implicit quad dependency.
            explicit_sample = true;
            sources = opcode == Sm4Opcode::SAMPLE_D ? 5u : 4u;
            break;
        default:
            // Unknown effects, loops and early exits retain the corner path.
            return false;
        }

        std::array<Sm4Operand, 2> dsts{};
        for (u32 i = 0; i < destinations; ++i) {
            const u32 dst_token = scan.peek_token();
            auto& dst = dsts[i];
            if (!decode(dst)) return false;
            if (dst.type == Sm4OperandType::Null && destinations == 2u) continue;
            if ((dst.type != Sm4OperandType::Temp && dst.type != Sm4OperandType::Output) ||
                ((dst_token >> 20u) & 3u) != 1u || dst.index0_relative ||
                dst.index1_relative || dst.register_relative || !dst.write_mask) return false;
        }
        std::array<Sm4Operand, 5> srcs{};
        for (u32 i = 0; i < sources; ++i) {
            if (!decode(srcs[i])) return false;
        }
        if (scan.position() != end) return false;
        if (explicit_sample) {
            if (srcs[1].type != Sm4OperandType::Resource ||
                srcs[2].type != Sm4OperandType::Sampler) return false;
            // An unrelated sample need not block the proof. Its result is
            // unknown, so a cull expression that consumes it still cannot
            // qualify for the native instance route.
            sources = 0;
        }
        if (resource_load) {
            const auto& resource = srcs[--sources];
            if (resource.type != Sm4OperandType::Resource) return false;
            if (!invariant_index(resource)) {
                // Record an unknown definition below for a per-vertex address.
                shared_lanes = 0;
                sources = 0;
            }
        }
        Lanes values{};
        for (u32 lane = 0; lane < 4u; ++lane) {
            bool uniform = draw_parameter || sources != 0;
            for (u32 i = 0; i < sources; ++i) {
                if (shared_lanes == 0) {
                    uniform &= invariant_source(srcs[i], lane);
                } else {
                    for (u32 component = 0; component < shared_lanes; ++component) {
                        uniform &= invariant_source(srcs[i], component);
                    }
                }
            }
            values[lane] = uniform ? end : 0;
        }
        for (u32 i = 0; i < destinations; ++i) {
            const auto& dst = dsts[i];
            if (dst.type == Sm4OperandType::Null) continue;
            const u64 key = dst.index0 | (dst.type == Sm4OperandType::Output ? output_key : 0);
            auto& reg = registers[key];
            for (u32 lane = 0; lane < 4u; ++lane) {
                if (dst.write_mask & (1u << lane)) reg[lane] = values[lane];
            }
        }
    }
    return false;
}

}  // namespace vitreo::graphics

namespace vitreo::graphics::dxbc_spirv_detail {

const char* DxbcTranslator::prove_ordered_workgroups() const {
    // D3D11 sync only rendezvouses the group when _t is present. A legacy
    // Metal barrier may replace a fence when every lane reaches it. Host
    // dispatch ordering supplies visibility to later groups. A separate
    // proof checks progress if the shader has a loop.
    if (m_container.stage != ShaderStage::Compute) return "prove compute flow";
    constexpr u32 kGroupShared = 0x1000u;
    constexpr u32 kExecution = 0x0800u;
    constexpr u32 kDeviceUavs = 0x4000u;
    constexpr u32 kTestNonzero = 0x00040000u;
    constexpr usize kUnknown = 0;
    constexpr usize kLocalIndex = 1;

    struct State {
        // A lane's value is unknown, exactly the local linear ID, or
        // group-uniform with the given static definition. Definition
        // identity matters when a divergent branch rejoins.
        std::map<u32, std::array<usize, 4>> temps;
        std::set<u64> initialized;
        std::set<u64> published;
        bool reachable{true};
        bool convergent{true};
        bool has_participant{true};
    };
    struct Branch {
        State before;
        std::optional<State> then_state;
        bool uniform{};
        bool else_has_participant{};
        usize condition_token{};
        usize first_body_token{};
    };
    struct Loop {
        State entry;
        std::optional<State> exit;
        usize first_body_token{};
        usize exit_condition_token{};
    };
    State state;
    std::vector<Branch> branches;
    std::optional<Loop> loop;
    const auto raw_tgsm = scan_raw_tgsm();
    const auto direct = [](const Sm4Operand& op) {
        return !op.index0_relative && !op.index1_relative &&
               !op.register_relative;
    };
    const auto lane_proof = [&](const Sm4Operand& op, u32 lane) -> usize {
        if (!direct(op)) return kUnknown;
        if (op.type == Sm4OperandType::InputThreadGroupId ||
            op.type == Sm4OperandType::ConstantBuffer || op.is_immediate) {
            return 2;  // A group-uniform input, not a temp definition.
        }
        if (op.type == Sm4OperandType::InputThreadIdInGroupFlattened) {
            if (((op.swizzle >> (2 * lane)) & 3u) != 0) return 2;
            return op.modifier == 0 ? kLocalIndex : kUnknown;
        }
        if (op.type != Sm4OperandType::Temp) return kUnknown;
        const auto it = state.temps.find(op.index0);
        if (it == state.temps.end()) return kUnknown;
        const usize proof = it->second[(op.swizzle >> (2 * lane)) & 3u];
        return proof == kLocalIndex && op.modifier != 0 ? kUnknown : proof;
    };
    const auto word_address = [&](const Sm4Operand& g, const Sm4Operand& off,
                                  u32 word) -> std::optional<u64> {
        if (!direct(g) || g.type != Sm4OperandType::ThreadGroupSharedMemory ||
            g.modifier != 0 || !off.is_immediate || off.modifier != 0) {
            return {};
        }
        const auto it = raw_tgsm.find(g.index0);
        const u32 offset = std::bit_cast<u32>(off.immediate[0]);
        if (it == raw_tgsm.end() || offset % 4 != 0 ||
            static_cast<u64>(offset) + (word + 1) * 4 > it->second) return {};
        return (static_cast<u64>(g.index0) << 32) | (offset / 4 + word);
    };
    const auto forget_written_words = [&](const Sm4Operand& dest) {
        if (dest.type != Sm4OperandType::ThreadGroupSharedMemory) return;
        if (!direct(dest)) {
            state.published.clear();
            return;
        }
        std::erase_if(state.published, [&](u64 address) {
            return (address >> 32) == dest.index0;
        });
    };
    const auto forget_destination = [&](const Sm4Operand& dest) {
        if (dest.type == Sm4OperandType::IndexableTemp) return;
        if (dest.type != Sm4OperandType::Temp || !direct(dest)) {
            state.temps.clear();
            return;
        }
        const auto found = state.temps.find(dest.index0);
        if (found == state.temps.end()) return;
        for (u32 lane = 0; lane < 4; ++lane) {
            if ((dest.write_mask & (1u << lane)) != 0)
                found->second[lane] = kUnknown;
        }
    };
    const auto join_branch = [&](Branch& branch, usize definition) {
        State& left = *branch.then_state;
        if (!state.reachable) state = std::move(left);
        else if (left.reachable) {
            for (auto& [reg, lanes] : state.temps) {
                const auto found = left.temps.find(reg);
                for (u32 lane = 0; lane < 4; ++lane) {
                    const usize lhs =
                        found == left.temps.end() ? kUnknown : found->second[lane];
                    if (lanes[lane] == lhs) continue;
                    lanes[lane] = branch.uniform && lanes[lane] >= 2 && lhs >= 2
                        ? definition : kUnknown;
                }
            }
            if (branch.uniform) {
                std::erase_if(state.initialized, [&](u64 address) {
                    return !left.initialized.contains(address);
                });
            } else {
                // Both subsets run. We only record initialization produced
                // by an arm when some lane is guaranteed to execute it.
                state.initialized.insert(left.initialized.begin(),
                                         left.initialized.end());
            }
            std::erase_if(state.published, [&](u64 address) {
                return !left.published.contains(address);
            });
        }
        state.convergent = branch.before.convergent;
        state.has_participant = branch.before.has_participant;
    };

    DxbcDecoder scan(m_container.bytecode.data(), m_container.bytecode.size());
    if (!scan.has_tokens(2)) return "read the shader token stream";
    scan.skip_tokens(2);
    while (scan.has_tokens(1)) {
        const usize at = scan.position();
        const u32 token = scan.read_token();
        const Sm4Opcode op = scan.decode_opcode(token);
        const u32 number = static_cast<u32>(op);
        u32 length = scan.decode_instruction_length(token);
        if (number == 53u) {
            if (!scan.has_tokens(1)) return "read custom data";
            length = scan.read_token();
            if (length < 2) return "read custom data";
        }
        const usize end = at + length;
        if (length == 0 || scan.position() > end ||
            !scan.has_tokens(end - scan.position())) return "read an instruction";
        if (number == 53u || (number >= 88u && number <= 106u) ||
            (number >= 155u && number <= 162u)) {
            scan.set_position(end);
            continue;
        }
        u32 extension = token;
        while ((extension & 0x80000000u) != 0) {
            if (scan.position() == end) return "read an opcode extension";
            extension = scan.read_token();
        }
        const auto operand = [&](Sm4Operand& value) {
            return scan.position() < end && scan.decode_operand(value) &&
                   scan.position() <= end;
        };
        const usize definition = at + 2;
        Sm4Operand first, second, third;
        switch (op) {
        case Sm4Opcode::LOOP:
            if (loop || !branches.empty() || !state.reachable) {
                return "prove convergence of a nested loop";
            }
            // Retain only exact local-ID aliases at the loop header. A
            // proof relying on these aliases or on initialized published
            // memory is checked against the back edge before acceptance.
            for (auto& [reg, lanes] : state.temps) {
                for (auto& lane : lanes) {
                    if (lane != kLocalIndex) lane = kUnknown;
                }
            }
            loop = Loop{state, {}, end};
            break;
        case Sm4Opcode::BREAKC:
            if (!loop || loop->exit || !branches.empty() ||
                at != loop->exit_condition_token || !state.convergent ||
                !operand(first) || lane_proof(first, 0) < 2) {
                return "prove that all lanes take a loop exit together";
            }
            loop->exit = state;
            break;
        case Sm4Opcode::BREAK:
            // fxc may encode a conditional break as an IF/BREAK/ENDIF
            // rather than BREAKC. Accept only the equivalent header form.
            if (!loop || loop->exit || branches.size() != 1 || !state.convergent ||
                branches.back().condition_token != loop->exit_condition_token ||
                branches.back().first_body_token != at ||
                scan.position() != end || !scan.has_tokens(1) ||
                scan.decode_opcode(scan.peek_token()) != Sm4Opcode::ENDIF) {
                return "prove a loop break belongs to a uniform header condition";
            }
            loop->exit = state;
            state.reachable = false;
            break;
        case Sm4Opcode::ENDLOOP:
            if (!loop || !loop->exit || !branches.empty() || !state.reachable ||
                !state.convergent ||
                !std::includes(state.published.begin(), state.published.end(),
                               loop->entry.published.begin(), loop->entry.published.end())) {
                return "prove the loop back edge preserves group convergence";
            }
            for (const auto& [reg, lanes] : loop->entry.temps) {
                const auto found = state.temps.find(reg);
                for (u32 lane = 0; lane < 4; ++lane) {
                    if (lanes[lane] == kLocalIndex &&
                        (found == state.temps.end() || found->second[lane] != kLocalIndex)) {
                        return "prove local-ID aliases are preserved across a loop";
                    }
                }
            }
            state = std::move(*loop->exit);
            loop.reset();
            break;
        case Sm4Opcode::CONTINUEC:
        case Sm4Opcode::CONTINUE:
            return "prove loop exits other than a uniform conditional break";
        case Sm4Opcode::CALL:
        case Sm4Opcode::CALLC:
        case Sm4Opcode::INTERFACE_CALL:
        case Sm4Opcode::LABEL:
        case Sm4Opcode::SWITCH:
        case Sm4Opcode::CASE:
        case Sm4Opcode::DEFAULT:
        case Sm4Opcode::ENDSWITCH:
        case Sm4Opcode::DISCARD:
            return "prove subroutine or multiway control flow";
        case Sm4Opcode::IF: {
            if (!operand(first)) return "decode an if predicate";
            const usize proof = lane_proof(first, 0);
            const bool uniform = proof >= 2;
            const bool leader = state.convergent && proof == kLocalIndex;
            const bool nonzero = (token & kTestNonzero) != 0;
            branches.push_back({state, {}, uniform,
                uniform ? state.has_participant : leader && nonzero, at, end});
            state.convergent &= uniform;
            state.has_participant =
                uniform ? state.has_participant : leader && !nonzero;
            break;
        }
        case Sm4Opcode::ELSE:
        case Sm4Opcode::ENDIF: {
            if (branches.empty()) return "match a branch";
            auto& branch = branches.back();
            if (!branch.then_state) {
                branch.then_state = std::move(state);
                state = branch.before;
                state.convergent &= branch.uniform;
                state.has_participant = branch.else_has_participant;
            } else if (op == Sm4Opcode::ELSE) {
                return "match a repeated else";
            }
            if (op == Sm4Opcode::ENDIF) {
                join_branch(branch, definition);
                branches.pop_back();
            }
            break;
        }
        case Sm4Opcode::RET:
            if (branches.empty() && !loop) return nullptr;
            if (state.reachable && !state.convergent) {
                return "exclude a divergent early return";
            }
            state.reachable = false;
            break;
        case Sm4Opcode::RETC:
            if (!operand(first)) return "decode a conditional return";
            if (state.reachable &&
                (!state.convergent || lane_proof(first, 0) < 2)) {
                return "exclude a divergent conditional return";
            }
            break;
        case Sm4Opcode::SYNC:
            if (!state.reachable) break;
            if ((token & (kExecution | kDeviceUavs)) != 0 &&
                !state.convergent) return "prove all lanes reach a fence";
            if ((token & kGroupShared) != 0 &&
                (token & (kExecution | kDeviceUavs)) != 0) {
                state.published = state.initialized;
            }
            break;
        case Sm4Opcode::STORE_RAW:
            if (!operand(first) || !operand(second)) return "decode a raw store";
            if (!state.reachable ||
                first.type != Sm4OperandType::ThreadGroupSharedMemory) break;
            forget_written_words(first);
            if (!state.has_participant) break;
            for (u32 lane = 0; lane < 4; ++lane) {
                if ((first.write_mask & (1u << lane)) == 0) continue;
                if (const auto word = word_address(first, second, lane))
                    state.initialized.insert(*word);
            }
            break;
        case Sm4Opcode::STORE_STRUCTURED:
        case Sm4Opcode::STORE_UAV_TYPED:
            if (!operand(first)) return "decode a UAV store";
            if (state.reachable) forget_written_words(first);
            break;
        case Sm4Opcode::LD:
        case Sm4Opcode::LD_STRUCTURED:
        case Sm4Opcode::LD_UAV_TYPED:
        case Sm4Opcode::BFI:
            if (!operand(first)) return "decode a register destination";
            if (state.reachable) forget_destination(first);
            break;
        case Sm4Opcode::LD_RAW:
        case Sm4Opcode::MOV:
        case Sm4Opcode::AND:
        case Sm4Opcode::OR:
        case Sm4Opcode::IADD:
        case Sm4Opcode::IEQ:
        case Sm4Opcode::INE:
        case Sm4Opcode::ULT:
        case Sm4Opcode::UGE: {
            if (!operand(first) || !operand(second) ||
                (op != Sm4Opcode::MOV && !operand(third))) {
                return "decode a register definition";
            }
            if (!state.reachable) break;
            if (loop && op == Sm4Opcode::LD_RAW && at == loop->first_body_token) {
                loop->exit_condition_token = end;
            }
            if (!direct(first) || first.type != Sm4OperandType::Temp) {
                state.temps.clear();
                break;
            }
            std::array<usize, 4> next{};
            for (u32 lane = 0; lane < 4; ++lane) {
                if (op == Sm4Opcode::LD_RAW) {
                    const auto word = word_address(
                        third, second, (third.swizzle >> (2 * lane)) & 3u);
                    if (word && state.published.contains(*word))
                        next[lane] = definition;
                } else {
                    const usize lhs = lane_proof(second, lane);
                    if (op == Sm4Opcode::MOV) {
                        next[lane] = lhs >= 2 ? definition
                            : (token & 0x2000u) == 0 ? lhs : kUnknown;
                    } else if (lhs >= 2 && lane_proof(third, lane) >= 2) {
                        next[lane] = definition;
                    }
                }
            }
            auto& current = state.temps[first.index0];
            for (u32 lane = 0; lane < 4; ++lane) {
                if ((first.write_mask & (1u << lane)) != 0)
                    current[lane] = next[lane];
            }
            break;
        }
        default:
            if (state.reachable) {
                if (op >= Sm4Opcode::ATOMIC_AND && op <= Sm4Opcode::IMM_ATOMIC_UMIN) {
                    if (!operand(first)) return "decode an atomic operand";
                    if (op >= Sm4Opcode::IMM_ATOMIC_ALLOC) {
                        forget_destination(first);
                        if (!operand(first)) return "decode an atomic target";
                    }
                    forget_written_words(first);
                } else {
                    // Unknown effects never establish a uniform value.
                    state.temps.clear();
                    state.published.clear();
                }
            }
            break;
        }
        scan.set_position(end);
    }
    return "find the entry function's return";
}

bool DxbcTranslator::scan_geometry_declarations() {
    if (m_result.stage != ShaderStage::Geometry) return true;

    // Microsoft D3D10 tokenized-program declarations:
    // DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY=92, DCL_GS_INPUT_PRIMITIVE=93,
    // DCL_MAX_OUTPUT_VERTEX_COUNT=94. Primitive/topology values occupy the
    // opcode-specific control field beginning at bit 11.
    DxbcDecoder scan(m_container.bytecode.data(), m_container.bytecode.size());
    if (!scan.has_tokens(2)) return fail("geometry shader bytecode truncated");
    scan.skip_tokens(2);
    while (scan.has_tokens(1)) {
        const u32 token = scan.read_token();
        const u32 opcode = token & 0x7FFu;
        const u32 length = (token >> 24) & 0x7Fu;
        if (opcode == 53u) { // CUSTOMDATA has its length in DWORD 1.
            if (!scan.has_tokens(1)) return fail("CUSTOMDATA truncated");
            const u32 block_length = scan.read_token();
            if (block_length < 2u) return fail("CUSTOMDATA invalid length");
            scan.skip_tokens(block_length - 2u);
            continue;
        }
        if (length == 0u) {
            return fail("geometry shader declaration has zero length");
        }
        if (opcode == 92u) {
            const u32 topology = (token >> 11) & 0x3Fu;
            if (m_gs_output_topology != 0u &&
                m_gs_output_topology != topology) {
                return fail("conflicting geometry output topologies");
            }
            m_gs_output_topology = topology;
        } else if (opcode == 93u) {
            const u32 primitive = (token >> 11) & 0x3Fu;
            if (m_gs_input_primitive != 0u &&
                m_gs_input_primitive != primitive) {
                return fail("conflicting geometry input primitives");
            }
            m_gs_input_primitive = primitive;
        } else if (opcode == 94u) {
            if (length != 2u || !scan.has_tokens(1)) {
                return fail("invalid geometry max-output declaration");
            }
            const u32 count = scan.read_token();
            if (count == 0u) {
                return fail("geometry max-output vertex count is zero");
            }
            if (m_gs_max_output_vertices != 0u &&
                m_gs_max_output_vertices != count) {
                return fail("conflicting geometry max-output declarations");
            }
            m_gs_max_output_vertices = count;
            continue;
        } else if (opcode == 143u) {
            // dcl_stream mN. Stream 0 is the rasterized one; streams 1-3 only
            // ever feed stream output from a geometry shader, not served.
            const usize operands_begin = scan.position();
            Sm4Operand stream;
            if (!scan.decode_operand(stream) ||
                stream.type != Sm4OperandType::Stream) {
                return fail("invalid geometry stream declaration");
            }
            if (stream.index0 >= 4u) {
                return fail("geometry stream m" +
                            std::to_string(stream.index0) +
                            " is out of range");
            }
            m_gs_stream_mask |= 1u << stream.index0;
            const usize consumed = 1u + (scan.position() - operands_begin);
            if (consumed < length) scan.skip_tokens(length - consumed);
            continue;
        } else if (opcode == 206u) {
            // dcl_gsinstances n (Learn: [instance(n)], 1..32).
            if (length != 2u || !scan.has_tokens(1)) {
                return fail("invalid geometry instance declaration");
            }
            const u32 instances = scan.read_token();
            if (instances == 0u || instances > 32u) {
                return fail("geometry instance count " +
                            std::to_string(instances) + " is out of range");
            }
            m_gs_instance_count = instances;
            continue;
        }
        if (length > 1u) scan.skip_tokens(length - 1u);
    }

    // D3D_PRIMITIVE_POINT=1, LINE=2, TRIANGLE=3, LINE_ADJ=6 (4 vertices),
    // TRIANGLE_ADJ=7 (6 vertices); the adjacency values measured with fxc
    // (tools/oracle_probe/gs_sm5_shaders.hlsl). From here on the member holds
    // the VERTEX COUNT of one input primitive -- the width of v[n][...] --
    // and m_gs_input_adjacency says which kind it is.
    if (m_gs_input_primitive == 6u || m_gs_input_primitive == 7u) {
        m_gs_input_adjacency = true;
        m_gs_input_primitive = m_gs_input_primitive == 6u ? 4u : 6u;
    } else if (m_gs_input_primitive < 1u || m_gs_input_primitive > 3u) {
        return fail("geometry input primitive is not implemented");
    }
    // fxc leaves dcl_outputtopology out of a geometry shader that never
    // emits (measured, tools/oracle_probe/d3d11_pstats.hlsl gs_none:
    // dcl_maxout 3 and ret; Windows creates and runs it). It makes no
    // primitive, so the point list describes it as well as any.
    if (m_gs_output_topology == 0u) m_gs_output_topology = 1u;
    // D3D_PRIMITIVE_TOPOLOGY_POINTLIST=1, LINESTRIP=3,
    // TRIANGLESTRIP=5 are the only GS output topology contracts.
    if (m_gs_output_topology != 1u && m_gs_output_topology != 3u &&
        m_gs_output_topology != 5u) {
        return fail("geometry output topology is not implemented");
    }
    if (m_gs_max_output_vertices == 0u) {
        return fail("geometry max-output declaration is missing");
    }
    if (m_gs_stream_mask == 0u) m_gs_stream_mask = 1u;
    // D3D11.3 13.5.2: "When outputting to multiple streams ... [the output
    // topology] must be set to point".
    if ((m_gs_stream_mask & (m_gs_stream_mask - 1u)) != 0u &&
        m_gs_output_topology != 1u) {
        return fail("geometry shader with several streams and a non-point "
                    "output topology");
    }
    return true;
}

bool DxbcTranslator::scan_tessellation_declarations() {
    if (m_container.stage != ShaderStage::Hull &&
        m_container.stage != ShaderStage::Domain) {
        return true;
    }
    // Measured with fxc (tools/oracle_probe/tessellation_shaders.hlsl):
    // hs_decls 113, control-point / fork / join phase 114 / 115 / 116,
    // dcl_input / output_control_point_count 147 / 148 (count in bits 11+),
    // domain 149, partitioning 150, output primitive 151 (values in bits 11+),
    // dcl_hs_max_tessfactor 152 (an immediate float), fork / join phase
    // instance counts 153 / 154 (Microsoft's tokenized-program format).
    DxbcDecoder scan(m_container.bytecode.data(), m_container.bytecode.size());
    if (!scan.has_tokens(2)) return fail("tessellation shader truncated");
    scan.skip_tokens(2);
    while (scan.has_tokens(1)) {
        const usize at = scan.position();
        const u32 token = scan.read_token();
        const u32 opcode = token & 0x7FFu;
        const u32 length = (token >> 24) & 0x7Fu;
        const u32 value = (token >> 11) & 0x3Fu;
        if (opcode == 53u) {
            if (!scan.has_tokens(1)) return fail("CUSTOMDATA truncated");
            const u32 block_length = scan.read_token();
            if (block_length < 2u) return fail("CUSTOMDATA invalid length");
            scan.set_position(at + block_length);
            continue;
        }
        if (length == 0u) return fail("tessellation: zero-length token");
        if (opcode >= 114u && opcode <= 116u) {
            if (!m_hs_phases.empty()) m_hs_phases.back().end = at;
            HsPhase phase{};
            phase.kind = opcode == 114u   ? HsPhaseKind::ControlPoint
                         : opcode == 115u ? HsPhaseKind::Fork
                                          : HsPhaseKind::Join;
            phase.begin = at + length;
            m_hs_phases.push_back(phase);
        } else if (opcode == 113u) {
            if (!m_hs_phases.empty()) m_hs_phases.back().end = at;
        } else if (opcode == 147u) {
            (m_container.stage == ShaderStage::Hull ? m_hs_in_cp : m_ds_in_cp) =
                value;
        } else if (opcode == 148u) {
            m_hs_out_cp = value;
        } else if (opcode == 149u) {
            m_tess_domain = value;
        } else if (opcode == 150u) {
            m_tess_partitioning = value;
        } else if (opcode == 151u) {
            m_tess_output_primitive = value;
        } else if (opcode == 152u && length >= 2u) {
            const u32 bits = scan.read_token();
            std::memcpy(&m_hs_max_tess_factor, &bits, sizeof(bits));
        } else if ((opcode == 153u || opcode == 154u) && length >= 2u) {
            const u32 count = scan.read_token();
            if (m_hs_phases.empty() || count == 0u || count > 128u) {
                return fail("tessellation: bad phase instance count");
            }
            m_hs_phases.back().instances = count;
        }
        scan.set_position(at + length);
    }
    if (!m_hs_phases.empty()) {
        m_hs_phases.back().end = m_container.bytecode.size() / 4u;
    }
    const auto record_vec4s =
        [](const std::vector<DxbcSignatureElement>& signature) {
            u32 slots = 0;
            for (const auto& e : signature) {
                if (e.register_num != 0xFFFFFFFFu) {
                    slots = std::max(slots, e.register_num + 1u);
                }
            }
            return slots;
        };
    m_result.tess_domain = m_tess_domain;
    m_result.tess_partitioning = m_tess_partitioning;
    m_result.tess_output_primitive = m_tess_output_primitive;
    m_result.hs_input_control_points = m_hs_in_cp;
    // A domain shader reads the hull shader's output control points, and
    // declares how many with its own dcl_input_control_point_count.
    m_result.hs_output_control_points =
        m_container.stage == ShaderStage::Domain ? m_ds_in_cp : m_hs_out_cp;
    m_result.hs_max_tess_factor = m_hs_max_tess_factor;
    m_result.hs_pc_record_vec4s =
        record_vec4s(m_container.patch_constant_signature);
    if (m_container.stage == ShaderStage::Hull) {
        m_result.hs_cp_record_vec4s = record_vec4s(m_container.output_signature);
    }
    if (!m_options.emulate_tessellation) return true;

    // The software tessellator (domain_to_compute) serves every domain and
    // output primitive; Metal's own tessellates triangles and quads into
    // triangles only.
    if (m_tess_domain < 1u || m_tess_domain > 3u) {
        return fail("tessellation: no tessellator domain declared");
    }
    if (m_tess_domain == 1u && !m_options.domain_to_compute) {
        return fail("tessellation: the isoline domain has no Metal "
                    "equivalent (Metal tessellates triangles and quads)");
    }
    if (m_container.stage == ShaderStage::Domain) {
        if (m_ds_in_cp == 0u || m_ds_in_cp > 32u) {
            return fail("domain shader: bad input control point count");
        }
        return true;
    }
    if (m_tess_output_primitive < 1u || m_tess_output_primitive > 4u) {
        return fail("hull shader: unknown output primitive");
    }
    if ((m_tess_output_primitive == 1u || m_tess_output_primitive == 2u) &&
        !m_options.domain_to_compute) {
        return fail("hull shader: point and line tessellator output have no "
                    "Metal equivalent");
    }
    if (m_tess_partitioning < 1u || m_tess_partitioning > 4u) {
        return fail("hull shader: unknown partitioning");
    }
    if (m_hs_in_cp == 0u || m_hs_in_cp > 32u || m_hs_out_cp > 32u) {
        return fail("hull shader: bad control point counts");
    }
    const bool has_cp_phase = std::any_of(
        m_hs_phases.begin(), m_hs_phases.end(),
        [](const HsPhase& p) { return p.kind == HsPhaseKind::ControlPoint; });
    // D3D11.3 10.6: with no control-point phase the output control point
    // count is 0 (the HS outputs none; its fork/join phases still read the
    // inputs) or equal to the input count (a pass-through). "It is invalid
    // for the output control point count to be more than 0 but not equal
    // to the input control point count."
    if (!has_cp_phase && m_hs_out_cp != 0u && m_hs_out_cp != m_hs_in_cp) {
        return fail_invalid("hull shader: no control-point phase, and the "
                            "output control point count is neither 0 nor "
                            "the input count (D3D11.3 10.6)");
    }
    return true;
}

bool DxbcTranslator::scan_compute_declarations() {
    if (m_result.stage != ShaderStage::Compute) return true;

    // Microsoft dcl_thread_group (opcode 155) appears exactly once in a
    // compute shader and carries its x/y/z literals after OpcodeToken0.
    DxbcDecoder scan(m_container.bytecode.data(), m_container.bytecode.size());
    if (!scan.has_tokens(2)) return fail("compute shader bytecode truncated");
    scan.skip_tokens(2);
    bool found = false;
    while (scan.has_tokens(1)) {
        const u32 token = scan.read_token();
        const u32 opcode = token & 0x7FFu;
        const u32 length = (token >> 24) & 0x7Fu;
        if (opcode == 53u) {
            if (!scan.has_tokens(1)) return fail("CUSTOMDATA truncated");
            const u32 block_length = scan.read_token();
            if (block_length < 2u) return fail("CUSTOMDATA invalid length");
            scan.skip_tokens(block_length - 2u);
            continue;
        }
        if (length == 0u) {
            return fail("compute shader declaration has zero length");
        }
        if (opcode == 155u) {
            if (found || length != 4u || !scan.has_tokens(3)) {
                return fail("invalid or duplicate compute thread-group declaration");
            }
            m_compute_group_size_x = scan.read_token();
            m_compute_group_size_y = scan.read_token();
            m_compute_group_size_z = scan.read_token();
            found = true;
            continue;
        }
        if (length > 1u) scan.skip_tokens(length - 1u);
    }
    const u64 thread_count = static_cast<u64>(m_compute_group_size_x) *
                             m_compute_group_size_y *
                             m_compute_group_size_z;
    if (!found || m_compute_group_size_x == 0u ||
        m_compute_group_size_x > 1024u || m_compute_group_size_y == 0u ||
        m_compute_group_size_y > 1024u || m_compute_group_size_z == 0u ||
        m_compute_group_size_z > 64u || thread_count > 1024u) {
        return fail("compute thread-group dimensions violate cs_5_0 limits");
    }
    return true;
}

bool DxbcTranslator::declares_input_operand(Sm4OperandType type) const {
    DxbcDecoder scan(m_container.bytecode.data(), m_container.bytecode.size());
    if (!scan.has_tokens(2)) return false;
    scan.skip_tokens(2);
    while (scan.has_tokens(1)) {
        const u32 token = scan.read_token();
        const u32 opcode = token & 0x7FFu;
        const u32 length = (token >> 24) & 0x7Fu;
        const usize operands_begin = scan.position();
        if (opcode == 53u) {
            if (!scan.has_tokens(1)) break;
            const u32 block_length = scan.read_token();
            if (block_length < 2u) break;
            scan.skip_tokens(block_length - 2u);
            continue;
        }
        if (length == 0u) break;
        if (opcode == 95u) {  // dcl_input
            Sm4Operand operand;
            if (scan.decode_operand(operand) && operand.type == type) {
                return true;
            }
        }
        const usize consumed = 1u + (scan.position() - operands_begin);
        if (consumed < length) scan.skip_tokens(length - consumed);
    }
    return false;
}

u32 DxbcTranslator::scan_global_flags() const {
    DxbcDecoder scan(m_container.bytecode.data(), m_container.bytecode.size());
    if (!scan.has_tokens(2)) return 0u;
    scan.skip_tokens(2);
    while (scan.has_tokens(1)) {
        const u32 token = scan.read_token();
        const u32 opcode = token & 0x7FFu;
        const u32 length = (token >> 24) & 0x7Fu;
        if (opcode == static_cast<u32>(Sm4Opcode::RET)) break;
        if (opcode == 53u) {
            if (!scan.has_tokens(1)) break;
            const u32 block_length = scan.read_token();
            if (block_length < 2u) break;
            scan.skip_tokens(block_length - 2u);
            continue;
        }
        if (length == 0u) break;
        if (opcode == 106u) return token;
        if (length > 1u) scan.skip_tokens(length - 1u);
    }
    return 0u;
}

DxbcMathContract math_contract_of(const DxbcContainer& container) {
    // Declarations reuse OpcodeToken0 bits 11-23 for their own controls
    // (dcl_resource's sample count sits in bits 16-22), so only instruction
    // tokens are read for the precise mask (bits 19-22). Declaration opcodes
    // per the SDK token format, as decoded against fxc disassembly: customdata 53, dcl_* 88-106, the hull-shader phase
    // markers 113-116, SM5 dcl_* 143-162 and dcl_gsinstances 206.
    const auto is_declaration = [](u32 opcode) {
        return opcode == 53u || (opcode >= 88u && opcode <= 106u) ||
               (opcode >= 113u && opcode <= 116u) ||
               (opcode >= 143u && opcode <= 162u) || opcode == 206u;
    };
    DxbcMathContract contract{};
    DxbcDecoder scan(container.bytecode.data(), container.bytecode.size());
    if (!scan.has_tokens(2)) return contract;
    scan.skip_tokens(2);
    while (scan.has_tokens(1)) {
        const u32 token = scan.read_token();
        const u32 opcode = token & 0x7FFu;
        const u32 length = (token >> 24) & 0x7Fu;
        if (opcode == 53u) {
            if (!scan.has_tokens(1)) break;
            const u32 block_length = scan.read_token();
            if (block_length < 2u) break;
            scan.skip_tokens(block_length - 2u);
            continue;
        }
        if (length == 0u) break;
        if (opcode == 106u) {
            // D3D10_SB_GLOBAL_FLAG_REFACTORING_ALLOWED (measured with fxc:
            // `dcl_globalFlags refactoringAllowed` is 0x0100086a).
            contract.refactoring_allowed = (token & (1u << 11)) != 0u;
            contract.denormals_optional =
                (token & dxbc_vitreo_ext::kGlobalFlagDenormalsOptional) != 0u;
        } else if (!is_declaration(opcode) && ((token >> 19) & 0xFu) != 0u) {
            contract.uses_precise = true;
        }
        if (length > 1u) scan.skip_tokens(length - 1u);
    }
    return contract;
}

std::map<u32, u32> DxbcTranslator::scan_input_interpolation() const {
    // Windows SDK d3d10TokenizedProgramFormat.hpp: dcl_input_ps (98),
    // dcl_input_ps_sgv (99) and dcl_input_ps_siv (100) carry the
    // interpolation mode in OpcodeToken0 bits 11-14 -- 1 constant, 2 linear,
    // 3 linear centroid, 4 linear noperspective, 5 noperspective centroid,
    // 6 linear sample, 7 noperspective sample. (Decoded against 137 fxc
    // disassembly listings with no mismatch.)
    DxbcDecoder scan(m_container.bytecode.data(), m_container.bytecode.size());
    std::map<u32, u32> modes;
    if (!scan.has_tokens(2)) return modes;
    scan.skip_tokens(2);
    while (scan.has_tokens(1)) {
        const u32 token = scan.read_token();
        const u32 opcode = token & 0x7FFu;
        const u32 length = (token >> 24) & 0x7Fu;
        const usize operands_begin = scan.position();
        if (opcode == static_cast<u32>(Sm4Opcode::RET)) break;
        if (opcode == 53u) {
            if (!scan.has_tokens(1)) break;
            const u32 block_length = scan.read_token();
            if (block_length < 2u) break;
            scan.skip_tokens(block_length - 2u);
            continue;
        }
        if (length == 0u) break;
        if (opcode >= 98u && opcode <= 100u) {
            Sm4Operand declaration;
            if (scan.decode_operand(declaration) &&
                declaration.type == Sm4OperandType::Input) {
                modes[declaration.index0] = (token >> 11) & 0xFu;
            }
        }
        if (length > 1u) {
            const usize consumed = 1u + (scan.position() - operands_begin);
            if (consumed < length) scan.skip_tokens(length - consumed);
        }
    }
    return modes;
}

} // namespace vitreo::graphics::dxbc_spirv_detail
