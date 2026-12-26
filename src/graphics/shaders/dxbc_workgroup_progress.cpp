// SPDX-License-Identifier: LGPL-2.1-only

#include "graphics/shaders/dxbc_workgroup_progress.hpp"

#include "graphics/shaders/dxbc_parser.hpp"
#include "graphics/shaders/dxbc_to_spirv_sm4.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <vector>

namespace vitreo::graphics::dxbc_spirv_detail {
namespace {

// No register numbers, byte offsets or shader identities are assumed. The
// proof recognizes an isolated compare/exchange lock with a groupshared
// completion word. D3D11.3 §18.6 leaves the workgroup schedule unspecified.
struct Instruction {
    Sm4Opcode opcode;
    u32 token;
    usize operands;
    usize after;
    usize parent;
    usize alternate;
    usize end;
};

constexpr usize kNone = static_cast<usize>(-1);
constexpr u32 kConditionNonzero = 1u << 18;
constexpr u32 kSaturateDestination = 1u << 13;
constexpr u32 kGroupMemoryAndExecution = 0x1800;
constexpr u32 kCustomData = 53;
constexpr u32 kDclUavRaw = 157;
constexpr u32 kDclUavStructured = 158;

struct Word {
    u32 slot;
    u32 offset;
    bool operator==(const Word&) const = default;
};

bool direct(const Sm4Operand& op) {
    return op.modifier == 0 && !op.index0_relative && !op.index1_relative &&
           !op.register_relative && !op.nonuniform;
}

std::optional<u32> immediate(const Sm4Operand& op, u32 component = 0) {
    if (!direct(op) || !op.is_immediate || op.type != Sm4OperandType::Immediate32 ||
        (op.num_components != 1 && op.num_components != 4)) {
        return {};
    }
    // load_vec4 consumes literal lanes as encoded, without an operand swizzle.
    return std::bit_cast<u32>(op.immediate[op.num_components == 1 ? 0 : component]);
}

bool writes_component(const Sm4Operand& dest, const Sm4Operand& src,
                      u32 consumer_component = 0) {
    const u32 source_component = (src.swizzle >> (2 * consumer_component)) & 3u;
    return dest.type == src.type && dest.index0 == src.index0 &&
           (dest.write_mask & (1u << source_component)) != 0;
}

bool same_scalar(const Sm4Operand& dest, const Sm4Operand& src,
                 u32 consumer_component = 0) {
    return direct(dest) && direct(src) && dest.type == Sm4OperandType::Temp &&
           std::has_single_bit(dest.write_mask) &&
           writes_component(dest, src, consumer_component);
}

class ProgressProof {
public:
    explicit ProgressProof(const DxbcContainer& shader) : shader(shader) {}
    bool run();

private:
    template <usize N>
    std::optional<std::array<Sm4Operand, N>> read(usize index) const {
        if (index >= code.size()) return {};
        DxbcDecoder tokens(shader.bytecode.data(), shader.bytecode.size());
        tokens.set_position(code[index].operands);
        std::array<Sm4Operand, N> result{};
        for (auto& operand : result) {
            if (!tokens.decode_operand(operand) || tokens.position() > code[index].after)
                return {};
        }
        return result;
    }

    bool parse();
    bool isolated_lock(usize cas, usize release);
    bool leader(usize condition) const;
    bool every_path_completes(usize first, usize last, usize success,
                              const std::vector<usize>& increments) const;
    bool sync(usize i) const {
        return i < code.size() && code[i].opcode == Sm4Opcode::SYNC &&
               (code[i].token & kGroupMemoryAndExecution) == kGroupMemoryAndExecution;
    }
    std::optional<Word> raw_word(const Sm4Operand& memory, const Sm4Operand& address) const {
        const auto offset = immediate(address);
        if (!direct(memory) || memory.type != Sm4OperandType::ThreadGroupSharedMemory ||
            !offset || *offset % sizeof(u32) != 0) return {};
        return Word{memory.index0, *offset};
    }
    std::optional<Word> loaded_word(const std::array<Sm4Operand, 3>& load) const {
        if (!std::has_single_bit(load[0].write_mask)) return {};
        auto word = raw_word(load[2], load[1]);
        const u32 component = std::countr_zero(load[0].write_mask);
        const u32 byte_offset = 4u * ((load[2].swizzle >> (2u * component)) & 3u);
        if (!word || word->offset > UINT32_MAX - byte_offset) return {};
        word->offset += byte_offset;
        return word;
    }

    const DxbcContainer& shader;
    std::vector<Instruction> code;
    std::vector<usize> loops;
};

bool ProgressProof::parse() {
    DxbcDecoder tokens(shader.bytecode.data(), shader.bytecode.size());
    tokens.skip_tokens(2);
    usize parent = kNone;
    std::vector<usize> open_loops;
    while (tokens.has_tokens(1)) {
        const usize start = tokens.position();
        const u32 token = tokens.read_token();
        const auto opcode = static_cast<Sm4Opcode>(token & 0x7ffu);
        u32 length = (token >> 24) & 0x7fu;
        const bool custom = (token & 0x7ffu) == kCustomData;
        if (custom) {
            if (!tokens.has_tokens(1)) return false;
            length = tokens.read_token();
        }
        if (length < (custom ? 2u : 1u) ||
            !tokens.has_tokens(start + length - tokens.position())) return false;
        const usize after = start + length;
        u32 extension = token;
        while (extension >> 31) {
            if (tokens.position() == after) return false;
            extension = tokens.read_token();
        }
        const usize i = code.size();
        code.push_back({opcode, token, tokens.position(), after, parent, kNone, kNone});
        using O = Sm4Opcode;
        switch (opcode) {
        case O::IF: parent = i; break;
        case O::ELSE:
            if (parent == kNone || code[parent].alternate != kNone) return false;
            code[parent].alternate = i;
            break;
        case O::ENDIF:
            if (parent == kNone) return false;
            code[parent].end = i;
            parent = code[parent].parent;
            break;
        case O::LOOP: open_loops.push_back(i); loops.push_back(i); break;
        case O::ENDLOOP:
            if (open_loops.empty() || code[open_loops.back()].parent != parent) return false;
            code[open_loops.back()].end = i;
            open_loops.pop_back();
            break;
        case O::CALL: case O::CALLC: case O::INTERFACE_CALL: case O::LABEL:
            return false; // Could introduce a backwards edge outside LOOP.
        default: break;
        }
        tokens.set_position(after);
    }
    return parent == kNone && open_loops.empty();
}

// Prove the controlling predicate names the flattened lane index. For
// a temp, only a dominating unconditional MOV can establish the fact.
bool ProgressProof::leader(usize condition) const {
    if (condition == kNone || code[condition].opcode != Sm4Opcode::IF ||
        (code[condition].token & kConditionNonzero) ||
        code[condition].alternate != kNone) return false;
    const auto test = read<1>(condition);
    if (!test || !direct((*test)[0])) return false;
    const auto& src = (*test)[0];
    if (src.type == Sm4OperandType::InputThreadIdInGroupFlattened)
        return (src.swizzle & 3u) == 0;
    if (src.type != Sm4OperandType::Temp) return false;
    for (usize i = condition; i-- > 0;) {
        using O = Sm4Opcode;
        switch (code[i].opcode) {
        case O::IF: case O::ELSE: case O::ENDIF: case O::SYNC:
        case O::LOOP: case O::ENDLOOP: case O::BREAK: case O::BREAKC: case O::RET:
        case O::STORE_RAW: case O::STORE_STRUCTURED: case O::STORE_UAV_TYPED:
        case O::ATOMIC_UMAX:
            continue;
        case O::MOV: case O::IADD: case O::ULT: case O::LD_RAW: case O::BFI:
        case O::LD_STRUCTURED: case O::IEQ: case O::AND:
        case O::IMM_ATOMIC_CMP_EXCH: case O::IMM_ATOMIC_EXCH: {
            const auto dest = read<1>(i);
            if (!dest) return false;
            if (!writes_component((*dest)[0], src)) continue;
            const auto move = read<2>(i);
            return code[i].opcode == O::MOV &&
                   (code[i].token & kSaturateDestination) == 0 &&
                   code[i].parent == kNone &&
                   i < loops.front() && move && same_scalar((*move)[0], src) &&
                   direct((*move)[1]) &&
                   (*move)[1].type == Sm4OperandType::InputThreadIdInGroupFlattened &&
                   (((*move)[1].swizzle >> (2u * (src.swizzle & 3u))) & 3u) == 0;
        }
        default:
            return false;
        }
    }
    return false;
}

// A valid terminating dispatch either starts with an available lock or
// every group skips acquisition. A lock that starts held cannot change
// on any schedule because every release requires a successful acquisition.
bool ProgressProof::isolated_lock(usize cas, usize release) {
    const auto acquire = read<5>(cas);
    const auto unlock = read<4>(release);
    if (!acquire || !unlock) return false;
    const auto& uav = (*acquire)[1];
    const auto element = immediate((*acquire)[2]);
    const auto byte = immediate((*acquire)[2], 1);
    if (!direct(uav) || uav.type != Sm4OperandType::UnorderedAccessView ||
        !element || !byte || *byte % 4 != 0 ||
        immediate((*acquire)[3]) != 0u || immediate((*acquire)[4]) != 1u ||
        !direct((*unlock)[1]) || (*unlock)[1].type != uav.type ||
        (*unlock)[1].index0 != uav.index0 ||
        immediate((*unlock)[2]) != element ||
        immediate((*unlock)[2], 1) != byte || immediate((*unlock)[3]) != 0u)
        return false;

    u32 stride = 0;
    for (usize i = 0; i < code.size(); ++i) {
        using O = Sm4Opcode;
        const auto opcode = code[i].opcode;
        if (opcode == O::DCL_UNORDERED_ACCESS_VIEW_TYPED ||
            static_cast<u32>(opcode) == kDclUavRaw) return false;
        if (static_cast<u32>(opcode) == kDclUavStructured) {
            const auto decl = read<1>(i);
            if (!decl || stride || (*decl)[0].index0 != uav.index0 ||
                !direct((*decl)[0])) return false;
            DxbcDecoder tokens(shader.bytecode.data(), shader.bytecode.size());
            tokens.set_position(code[i].after - 1);
            stride = tokens.read_token();
            if (stride < 4 || stride % 4 || *byte > stride - 4) return false;
        }
        if (opcode == O::STORE_STRUCTURED || opcode == O::STORE_RAW ||
            opcode == O::STORE_UAV_TYPED) {
            const auto dest = read<1>(i);
            if (!dest || !direct((*dest)[0])) return false;
            if ((*dest)[0].type == Sm4OperandType::ThreadGroupSharedMemory) continue;
            if (opcode != O::STORE_STRUCTURED || (*dest)[0].type != uav.type ||
                (*dest)[0].index0 != uav.index0 || !stride) return false;
            const auto store = read<4>(i);
            if (!store) return false;
            const auto index = immediate((*store)[1]);
            const auto offset = immediate((*store)[2]);
            const u32 mask = (*store)[0].write_mask;
            if (!index || !offset || *offset % 4 || !mask ||
                static_cast<u64>(*offset) + 4u * std::bit_width(mask) > stride ||
                static_cast<u64>(*index) * stride + *offset > UINT32_MAX - 16u)
                return false;
            if (*index == *element && *byte >= *offset && (*byte - *offset) / 4u < 4 &&
                (mask & (1u << ((*byte - *offset) / 4u)))) return false;
        } else if (opcode >= O::ATOMIC_AND && opcode <= O::IMM_ATOMIC_UMIN &&
                   i != cas && i != release) {
            const auto atomic = read<2>(i);
            if (!atomic) return false;
            const auto& target = (*atomic)[opcode < O::IMM_ATOMIC_ALLOC ? 0 : 1];
            if (target.type != Sm4OperandType::ThreadGroupSharedMemory ||
                !direct(target)) return false;
        }
    }
    return stride != 0 && static_cast<u64>(*element) * stride + *byte <= UINT32_MAX - 4u;
}

bool ProgressProof::every_path_completes(usize first, usize last, usize success,
                                         const std::vector<usize>& increments) const {
    // All branches may take either path except the lock-result branch, whose
    // true path is established by the isolated compare/exchange proof.
    for (usize i = first; i < last; ++i) {
        if (std::find(increments.begin(), increments.end(), i) != increments.end())
            return true;
        const auto& ins = code[i];
        if (ins.opcode != Sm4Opcode::IF) continue;
        const usize then_end = ins.alternate == kNone ? ins.end : ins.alternate;
        const bool then_completes = every_path_completes(i + 1, then_end, success, increments);
        if (then_completes && (i == success || leader(i) || (ins.alternate != kNone &&
            every_path_completes(ins.alternate + 1, ins.end, success, increments)))) return true;
        i = ins.end;
    }
    return false;
}

bool ProgressProof::run() {
    using O = Sm4Opcode;
    if (!parse()) return false;
    if (loops.empty()) return true;
    if (loops.size() != 1 || shader.is_sm51_plus()) return false;
    if (std::any_of(code.begin(), code.end(), [](const Instruction& ins) {
            switch (ins.opcode) {
            case O::SWITCH: case O::CASE: case O::DEFAULT: case O::ENDSWITCH:
                return true;
            case O::LD_RAW: case O::STORE_RAW:
            case O::IMM_ATOMIC_CMP_EXCH: case O::IMM_ATOMIC_EXCH:
                return (ins.token & kSaturateDestination) != 0;
            default:
                return false;
            }
        })) return false;
    const usize loop = loops.front(), end = code[loop].end;
    if (code[loop].parent != kNone || end < loop + 4 || !sync(end - 1))
        return false;
    const auto head = read<3>(loop + 1);
    const auto exit = read<1>(loop + 2);
    const auto& exit_instruction = code[loop + 2];
    usize body = loop + 3;
    if (exit_instruction.opcode == O::IF && exit_instruction.alternate == kNone &&
        exit_instruction.end == loop + 4 && code[loop + 3].opcode == O::BREAK) {
        body = exit_instruction.end + 1;
    } else if (exit_instruction.opcode != O::BREAKC) {
        return false;
    }
    if (code[loop + 1].opcode != O::LD_RAW ||
        !(exit_instruction.token & kConditionNonzero) ||
        !head || !exit || !same_scalar((*head)[0], (*exit)[0])) return false;
    const auto done = loaded_word(*head);
    if (!done) return false;

    usize cas = kNone, release = kNone;
    for (usize i = body; i < end; ++i) {
        switch (code[i].opcode) {
        case O::IMM_ATOMIC_CMP_EXCH:
            if (cas != kNone) return false;
            cas = i;
            break;
        case O::IMM_ATOMIC_EXCH:
            if (release != kNone) return false;
            release = i;
            break;
        case O::BREAK: case O::BREAKC: case O::CONTINUE: case O::CONTINUEC:
        case O::RET: case O::RETC: case O::SWITCH: case O::DISCARD:
            return false;
        default: break;
        }
    }
    if (cas == kNone || release == kNone || cas + 6 >= end ||
        !isolated_lock(cas, release)) return false;
    const usize acquire_if = code[cas].parent;
    const usize release_if = code[release].parent;
    if (!leader(acquire_if) || !leader(release_if) ||
        acquire_if + 1 != cas || code[acquire_if].end != cas + 2 ||
        code[cas + 1].opcode != O::STORE_RAW || !sync(cas + 3)) return false;
    const usize success = cas + 5;
    const auto acquired = read<5>(cas);
    const auto publish = read<3>(cas + 1);
    const auto observed = read<3>(cas + 4);
    const auto success_test = read<1>(success);
    if (!acquired || !publish || !observed || !success_test ||
        code[cas + 4].opcode != O::LD_RAW || code[success].opcode != O::IF ||
        (code[success].token & kConditionNonzero) ||
        code[success].parent != code[acquire_if].parent ||
        code[release_if].parent != success ||
        (code[success].alternate != kNone && release_if >= code[success].alternate) ||
        release <= success ||
        !same_scalar((*acquired)[0], (*publish)[2]) ||
        !same_scalar((*observed)[0], (*success_test)[0])) return false;
    const auto mailbox = raw_word((*publish)[0], (*publish)[1]);
    if (!mailbox || *mailbox == *done || (*publish)[0].write_mask != 1 ||
        loaded_word(*observed) != mailbox) return false;

    usize initializer = kNone;
    std::vector<usize> increments;
    for (usize i = 0; i < code.size(); ++i) {
        const auto opcode = code[i].opcode;
        if (opcode >= O::ATOMIC_AND && opcode <= O::IMM_ATOMIC_UMIN &&
            i != cas && i != release) {
            const auto atomic = read<2>(i);
            if (!atomic) return false;
            const auto& target = (*atomic)[opcode < O::IMM_ATOMIC_ALLOC ? 0 : 1];
            if (target.index0 == done->slot || target.index0 == mailbox->slot) return false;
        }
        if (opcode != O::STORE_RAW && opcode != O::STORE_STRUCTURED) continue;
        const auto store = read<3>(i);
        if (!store) return false;
        const auto& dest = (*store)[0];
        if (dest.type != Sm4OperandType::ThreadGroupSharedMemory) continue;
        if (dest.index0 != done->slot && dest.index0 != mailbox->slot) continue;
        if (i == cas + 1) continue;
        if (opcode != O::STORE_RAW || raw_word(dest, (*store)[1]) != done ||
            dest.write_mask != 1) return false;
        if (i < loop) {
            const usize guard = code[i].parent;
            if (initializer != kNone || immediate((*store)[2]) != 0u ||
                !leader(guard) || code[guard].parent != kNone) return false;
            initializer = i;
            continue;
        }
        if (i >= end) return false;
        if (immediate((*store)[2]) == 1u) {
            increments.push_back(i);
            continue;
        }
        if (i < loop + 5 || code[i - 2].opcode != O::LD_RAW ||
            code[i - 1].opcode != O::IADD ||
            code[i].parent != code[i - 1].parent || code[i].parent != code[i - 2].parent)
            return false;
        const auto load = read<3>(i - 2);
        const auto add = read<3>(i - 1);
        if (!load || !add || loaded_word(*load) != done ||
            !same_scalar((*add)[0], (*store)[2]) ||
            (code[i - 1].token & kSaturateDestination) != 0) return false;
        const u32 component = (*store)[2].swizzle & 3u;
        if (!same_scalar((*load)[0], (*add)[1], component) ||
            immediate((*add)[2], component) != 1u) return false;
        increments.push_back(i);
    }
    if (initializer == kNone) return false;
    bool published = false;
    for (usize i = code[code[initializer].parent].end + 1; i < loop; ++i)
        published |= code[i].parent == kNone && sync(i);
    return published && every_path_completes(body, end, success, increments);
}

} // namespace

bool prove_ordered_workgroup_progress(const DxbcContainer& shader) {
    return ProgressProof(shader).run();
}

} // namespace vitreo::graphics::dxbc_spirv_detail
