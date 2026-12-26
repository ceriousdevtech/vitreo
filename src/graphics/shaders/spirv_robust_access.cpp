// SPDX-License-Identifier: LGPL-2.1-only
#include "graphics/shaders/spirv_robust_access.hpp"

#define SPV_ENABLE_UTILITY_CODE
#include <spirv.hpp>

#include <initializer_list>
#include <optional>
#include <unordered_map>
#include <utility>

/// @file spirv_robust_access.cpp
/// @brief Index clamping for Vulkan robustBufferAccess (SPIR-V 1.0-1.6).
///
/// The rewrite follows the SPIR-V specification's logical layout (section
/// 2.4): new types and constants are placed after every existing global
/// declaration, immediately before the first OpFunction, and the clamping
/// instructions immediately before the access chain they feed, which is
/// always after the block's OpPhi/OpVariable prologue because the chain is.

namespace vitreo::graphics {
namespace {

struct Type {
    spv::Op kind{spv::OpNop};
    u32 a{0};  // Int width, element, pointee, column or component type.
    u32 b{0};  // Int signedness, array length id, storage class or count.
    std::vector<u32> members;
};

Type make_type(spv::Op kind, u32 a = 0, u32 b = 0) {
    Type type;
    type.kind = kind;
    type.a = a;
    type.b = b;
    return type;
}

struct Instruction {
    usize offset{0};
    u32 count{0};
    spv::Op op{spv::OpNop};
};

/// Storage classes whose accesses robustBufferAccess bounds. Physical storage
/// buffer pointers are outside the guarantee (Vulkan spec, "Robust Buffer
/// Access": it covers descriptor-bound uniform and storage buffers and push
/// constants).
bool robust_storage(u32 storage) {
    return storage == spv::StorageClassUniform || storage == spv::StorageClassStorageBuffer ||
           storage == spv::StorageClassPushConstant;
}

class Rewriter {
public:
    explicit Rewriter(std::span<const u32> words) : m_in(words) {}

    RobustAccessResult run() {
        if (m_in.size() < 5 || m_in[0] != spv::MagicNumber) return fail("not a SPIR-V module");
        m_bound = m_in[3];
        for (usize at = 5; at < m_in.size();) {
            const u32 count = m_in[at] >> spv::WordCountShift;
            const auto op = static_cast<spv::Op>(m_in[at] & spv::OpCodeMask);
            if (!count || at + count > m_in.size()) return fail("truncated instruction stream");
            m_instructions.push_back({at, count, op});
            at += count;
        }
        if (!scan()) return std::move(m_result);
        std::vector<u32> body;
        body.reserve(m_in.size() + m_in.size() / 4);
        for (usize i = 0; i < m_instructions.size(); ++i) {
            const auto& inst = m_instructions[i];
            const u32* w = &m_in[inst.offset];
            if (i >= m_first_function &&
                (inst.op == spv::OpAccessChain || inst.op == spv::OpInBoundsAccessChain)) {
                if (!rewrite_chain(w, inst.count, body)) return std::move(m_result);
                continue;
            }
            if (inst.op == spv::OpPtrAccessChain || inst.op == spv::OpInBoundsPtrAccessChain) {
                const auto base = pointer_storage(w[3]);
                if (base && robust_storage(*base)) {
                    return fail("OpPtrAccessChain into a buffer block (variable pointers) is not bounded");
                }
            }
            if (inst.op == spv::OpCopyObject && inst.count >= 4) {
                const auto parent = m_runtime_parent.find(w[3]);
                if (parent != m_runtime_parent.end()) m_runtime_parent.emplace(w[2], parent->second);
            }
            body.insert(body.end(), w, w + inst.count);
        }
        // Reassemble: header, globals, the new declarations, then functions.
        std::vector<u32> out(m_in.begin(), m_in.begin() + 5);
        const usize split = m_first_function < m_instructions.size()
            ? m_instructions[m_first_function].offset - 5 : body.size();
        // `body` holds the globals unchanged up to the first function.
        out.insert(out.end(), body.begin(), body.begin() + static_cast<std::ptrdiff_t>(split));
        out.insert(out.end(), m_declarations.begin(), m_declarations.end());
        out.insert(out.end(), body.begin() + static_cast<std::ptrdiff_t>(split), body.end());
        out[3] = m_bound;
        m_result.words = std::move(out);
        return std::move(m_result);
    }

private:
    RobustAccessResult fail(std::string why) {
        m_result.words.clear();
        m_result.failure = std::move(why);
        return std::move(m_result);
    }

    bool scan() {
        m_first_function = m_instructions.size();
        for (usize i = 0; i < m_instructions.size(); ++i) {
            const auto& inst = m_instructions[i];
            const u32* w = &m_in[inst.offset];
            const u32 n = inst.count;
            const auto need = [&](u32 words) {
                if (n >= words) return true;
                fail("instruction shorter than its grammar");
                return false;
            };
            switch (inst.op) {
            case spv::OpTypeBool: if (!need(2)) return false; m_types[w[1]] = make_type(spv::OpTypeBool); break;
            case spv::OpTypeInt: if (!need(4)) return false; m_types[w[1]] = make_type(spv::OpTypeInt, w[2], w[3]); break;
            case spv::OpTypeVector: if (!need(4)) return false; m_types[w[1]] = make_type(spv::OpTypeVector, w[2], w[3]); break;
            case spv::OpTypeMatrix: if (!need(4)) return false; m_types[w[1]] = make_type(spv::OpTypeMatrix, w[2], w[3]); break;
            case spv::OpTypeArray: if (!need(4)) return false; m_types[w[1]] = make_type(spv::OpTypeArray, w[2], w[3]); break;
            case spv::OpTypeRuntimeArray: if (!need(3)) return false; m_types[w[1]] = make_type(spv::OpTypeRuntimeArray, w[2]); break;
            case spv::OpTypeStruct: {
                if (!need(2)) return false;
                Type type = make_type(spv::OpTypeStruct);
                type.members.assign(w + 2, w + n);
                m_types[w[1]] = std::move(type);
                break;
            }
            case spv::OpTypePointer: if (!need(4)) return false; m_types[w[1]] = make_type(spv::OpTypePointer, w[3], w[2]); break;
            case spv::OpFunction:
                if (m_first_function == m_instructions.size()) m_first_function = i;
                break;
            default: break;
            }
            bool has_result = false, has_type = false;
            spv::HasResultAndType(inst.op, &has_result, &has_type);
            if (has_result && has_type) {
                if (!need(3)) return false;
                m_result_type[w[2]] = w[1];
                if (inst.op == spv::OpConstant && n >= 4) {
                    u64 value = w[3];
                    if (n >= 5) value |= u64{w[4]} << 32;
                    m_constants[w[2]] = value;
                }
                if (inst.op == spv::OpVariable) m_variables.insert_or_assign(w[2], true);
            }
        }
        return true;
    }

    [[nodiscard]] std::optional<u32> pointer_storage(u32 id) const {
        const auto type = m_result_type.find(id);
        if (type == m_result_type.end()) return std::nullopt;
        const auto pointer = m_types.find(type->second);
        if (pointer == m_types.end() || pointer->second.kind != spv::OpTypePointer) return std::nullopt;
        return pointer->second.b;
    }

    void declare(spv::Op op, std::initializer_list<u32> operands) {
        m_declarations.push_back((static_cast<u32>(operands.size() + 1) << spv::WordCountShift) | op);
        m_declarations.insert(m_declarations.end(), operands);
    }

    static void emit(std::vector<u32>& out, spv::Op op, std::initializer_list<u32> operands) {
        out.push_back((static_cast<u32>(operands.size() + 1) << spv::WordCountShift) | op);
        out.insert(out.end(), operands);
    }

    u32 fresh(u32 type) {
        const u32 id = m_bound++;
        if (type) m_result_type[id] = type;
        return id;
    }

    u32 unsigned_int(u32 width) {
        for (const auto& [id, type] : m_types) {
            if (type.kind == spv::OpTypeInt && type.a == width && type.b == 0) return id;
        }
        const u32 id = fresh(0);
        declare(spv::OpTypeInt, {id, width, 0});
        m_types[id] = make_type(spv::OpTypeInt, width, 0);
        return id;
    }

    u32 boolean() {
        for (const auto& [id, type] : m_types) {
            if (type.kind == spv::OpTypeBool) return id;
        }
        const u32 id = fresh(0);
        declare(spv::OpTypeBool, {id});
        m_types[id] = make_type(spv::OpTypeBool);
        return id;
    }

    u32 pointer(u32 storage, u32 pointee) {
        for (const auto& [id, type] : m_types) {
            if (type.kind == spv::OpTypePointer && type.a == pointee && type.b == storage) return id;
        }
        const u32 id = fresh(0);
        declare(spv::OpTypePointer, {id, storage, pointee});
        m_types[id] = make_type(spv::OpTypePointer, pointee, storage);
        return id;
    }

    u32 constant(u32 type, u64 value) {
        const auto key = std::make_pair(type, value);
        const auto found = m_made_constants.find(key);
        if (found != m_made_constants.end()) return found->second;
        const u32 id = fresh(type);
        if (m_types[type].a > 32) {
            declare(spv::OpConstant, {type, id, static_cast<u32>(value), static_cast<u32>(value >> 32)});
        } else {
            declare(spv::OpConstant, {type, id, static_cast<u32>(value)});
        }
        m_made_constants.emplace(key, id);
        return id;
    }

    [[nodiscard]] u32 int_width(u32 type) const {
        const auto found = m_types.find(type);
        return found != m_types.end() && found->second.kind == spv::OpTypeInt ? found->second.a : 0;
    }

    /// `length` as an integer of `width` bits (OpUConvert widens; equal widths
    /// compare and subtract directly whatever their signedness).
    std::optional<u32> length_as(u32 length, u32 width, std::vector<u32>& out) {
        const auto type = m_result_type.find(length);
        if (type == m_result_type.end()) return std::nullopt;
        const u32 from = int_width(type->second);
        if (!from) return std::nullopt;
        if (from == width) return length;
        const u32 wide = unsigned_int(width);
        const u32 id = fresh(wide);
        emit(out, spv::OpUConvert, {wide, id, length});
        return id;
    }

    /// select(index < length, index, length == 0 ? 0 : length - 1).
    std::optional<u32> clamp_dynamic(u32 index, u32 length, std::vector<u32>& out) {
        const auto index_type = m_result_type.find(index);
        if (index_type == m_result_type.end()) return std::nullopt;
        const u32 itype = index_type->second;
        const u32 width = int_width(itype);
        if (!width) return std::nullopt;
        const auto bounded = length_as(length, width, out);
        if (!bounded) return std::nullopt;
        const u32 boolean_type = boolean();
        const u32 zero = constant(itype, 0), one = constant(itype, 1);
        const u32 inside = fresh(boolean_type), empty = fresh(boolean_type);
        const u32 last = fresh(itype), fallback = fresh(itype), clamped = fresh(itype);
        emit(out, spv::OpULessThan, {boolean_type, inside, index, *bounded});
        emit(out, spv::OpIEqual, {boolean_type, empty, *bounded, zero});
        emit(out, spv::OpISub, {itype, last, *bounded, one});
        emit(out, spv::OpSelect, {itype, fallback, empty, zero, last});
        emit(out, spv::OpSelect, {itype, clamped, inside, index, fallback});
        ++m_result.clamped_indices;
        return clamped;
    }

    std::optional<u32> clamp_static(u32 index, u64 length, std::vector<u32>& out) {
        const auto known = m_constants.find(index);
        if (known != m_constants.end() && known->second < length) return index;
        const auto index_type = m_result_type.find(index);
        if (index_type == m_result_type.end() || !int_width(index_type->second) || !length) return std::nullopt;
        const u32 itype = index_type->second;
        const u32 boolean_type = boolean();
        const u32 limit = constant(itype, length), last = constant(itype, length - 1);
        const u32 inside = fresh(boolean_type), clamped = fresh(itype);
        emit(out, spv::OpULessThan, {boolean_type, inside, index, limit});
        emit(out, spv::OpSelect, {itype, clamped, inside, index, last});
        ++m_result.clamped_indices;
        return clamped;
    }

    /// OpAccessChain(base, indices[0, count)) as a pointer to `pointee`.
    u32 prefix_chain(u32 storage, u32 pointee, u32 base, const std::vector<u32>& indices, usize count,
                     std::vector<u32>& out) {
        if (!count) return base;
        const u32 type = pointer(storage, pointee);
        const u32 id = fresh(type);
        out.push_back((static_cast<u32>(4 + count) << spv::WordCountShift) | spv::OpAccessChain);
        out.push_back(type);
        out.push_back(id);
        out.push_back(base);
        out.insert(out.end(), indices.begin(), indices.begin() + static_cast<std::ptrdiff_t>(count));
        return id;
    }

    bool rewrite_chain(const u32* w, u32 count, std::vector<u32>& out) {
        if (count < 4) {
            fail("access chain shorter than its grammar");
            return false;
        }
        const u32 base = w[3];
        const auto storage = pointer_storage(base);
        if (!storage || !robust_storage(*storage)) {
            out.insert(out.end(), w, w + count);
            return true;
        }
        const u32 pointee = m_types[m_result_type[base]].a;
        std::vector<u32> indices(w + 4, w + count);
        std::vector<u32> prelude;
        u32 current = pointee;
        // The struct holding the runtime array a later index selects.
        u32 parent_struct = 0;
        usize parent_depth = 0;
        u32 parent_member = 0;
        const bool base_is_variable = m_variables.contains(base);
        for (usize k = 0; k < indices.size(); ++k) {
            const auto type = m_types.find(current);
            if (type == m_types.end()) {
                fail("access chain through an undeclared type");
                return false;
            }
            const Type& t = type->second;
            switch (t.kind) {
            case spv::OpTypeStruct: {
                const auto member = m_constants.find(indices[k]);
                if (member == m_constants.end() || member->second >= t.members.size()) {
                    fail("struct member index is not an in-range constant");
                    return false;
                }
                parent_struct = current;
                parent_depth = k;
                parent_member = static_cast<u32>(member->second);
                current = t.members[member->second];
                continue;
            }
            case spv::OpTypeArray: {
                const auto length = m_constants.find(t.b);
                const auto clamped = length != m_constants.end()
                    ? clamp_static(indices[k], length->second, prelude)
                    : clamp_dynamic(indices[k], t.b, prelude);  // Specialization constant.
                if (!clamped) {
                    fail("array index or length is not an integer");
                    return false;
                }
                indices[k] = *clamped;
                current = t.a;
                continue;
            }
            case spv::OpTypeVector:
            case spv::OpTypeMatrix: {
                const auto clamped = clamp_static(indices[k], t.b, prelude);
                if (!clamped) {
                    fail("vector or matrix index is not an integer");
                    return false;
                }
                indices[k] = *clamped;
                current = t.a;
                continue;
            }
            case spv::OpTypeRuntimeArray: {
                u32 struct_pointer = 0;
                u32 member = 0;
                if (k == 0) {
                    if (base_is_variable) {
                        // A runtime array of descriptors (descriptor indexing):
                        // its bound is the descriptor count, not a buffer range.
                        current = t.a;
                        continue;
                    }
                    const auto parent = m_runtime_parent.find(base);
                    if (parent == m_runtime_parent.end()) {
                        fail("runtime array reached through a pointer whose block is unknown");
                        return false;
                    }
                    struct_pointer = parent->second.first;
                    member = parent->second.second;
                } else {
                    if (!parent_struct || parent_depth + 1 != k) {
                        fail("runtime array not selected directly from its block");
                        return false;
                    }
                    struct_pointer = prefix_chain(*storage, parent_struct, base, indices, parent_depth, prelude);
                    member = parent_member;
                }
                const u32 uint32 = unsigned_int(32);
                const u32 length = fresh(uint32);
                emit(prelude, spv::OpArrayLength, {uint32, length, struct_pointer, member});
                const auto clamped = clamp_dynamic(indices[k], length, prelude);
                if (!clamped) {
                    fail("runtime array index is not an integer");
                    return false;
                }
                indices[k] = *clamped;
                current = t.a;
                continue;
            }
            default:
                fail("access chain indexes a non-composite type");
                return false;
            }
        }
        // A chain that ends on a runtime array is indexed by a later chain;
        // remember the block so that chain can query its length.
        const auto final_type = m_types.find(current);
        if (final_type != m_types.end() && final_type->second.kind == spv::OpTypeRuntimeArray) {
            if (indices.empty()) {
                const auto parent = m_runtime_parent.find(base);
                if (parent != m_runtime_parent.end()) m_runtime_parent.emplace(w[2], parent->second);
            } else if (parent_struct && parent_depth + 1 == indices.size()) {
                const u32 struct_pointer = prefix_chain(*storage, parent_struct, base, indices, parent_depth, prelude);
                m_runtime_parent.emplace(w[2], std::make_pair(struct_pointer, parent_member));
            }
        }
        out.insert(out.end(), prelude.begin(), prelude.end());
        out.push_back(w[0]);
        out.push_back(w[1]);
        out.push_back(w[2]);
        out.push_back(base);
        out.insert(out.end(), indices.begin(), indices.end());
        return true;
    }

    struct PairHash {
        usize operator()(const std::pair<u32, u64>& key) const noexcept {
            return std::hash<u64>{}(key.second * 0x9e3779b97f4a7c15ull ^ key.first);
        }
    };

    std::span<const u32> m_in;
    u32 m_bound{0};
    std::vector<Instruction> m_instructions;
    usize m_first_function{0};
    std::unordered_map<u32, Type> m_types;
    std::unordered_map<u32, u32> m_result_type;
    std::unordered_map<u32, u64> m_constants;
    std::unordered_map<u32, bool> m_variables;
    std::unordered_map<std::pair<u32, u64>, u32, PairHash> m_made_constants;
    /// Pointer to a runtime array -> (pointer to its block, member index).
    std::unordered_map<u32, std::pair<u32, u32>> m_runtime_parent;
    std::vector<u32> m_declarations;
    RobustAccessResult m_result;
};

} // namespace

RobustAccessResult apply_robust_buffer_access(std::span<const u32> words) {
    return Rewriter(words).run();
}

} // namespace vitreo::graphics
