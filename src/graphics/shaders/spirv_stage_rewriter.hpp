// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file spirv_stage_rewriter.hpp
/// @brief What the geometry and tessellation stage emulations share: reading
///        a SPIR-V 1.0-1.6 module's entry point and interface, and giving it
///        a new entry function in another execution model.
///
/// Every rewrite keeps the guest's functions and adds a new entry function
/// that sets the stage's inputs, calls the old entry function, and stores
/// its outputs: interface variables the new stage does not have become
/// Private (their interface decorations dropped and access chains into them
/// retyped). Layout (SPIR-V spec 2.4): new annotations close the annotation
/// section, new declarations precede the first function, new functions
/// follow the last.
///
/// Internal to src/graphics/shaders.

#include "graphics/shaders/spirv_stage_record.hpp"

#ifndef SPV_ENABLE_UTILITY_CODE
#define SPV_ENABLE_UTILITY_CODE
#endif
#include <spirv.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vitreo::graphics::spirv_stage {

struct Inst {
    usize at;
    u32 count;
    spv::Op op;
};

inline u32 string_words(const u32* w, u32 max_words) {
    for (u32 i = 0; i < max_words; ++i) {
        const u32 v = w[i];
        if ((v & 0xFF) == 0 || ((v >> 8) & 0xFF) == 0 || ((v >> 16) & 0xFF) == 0 || ((v >> 24) & 0xFF) == 0) {
            return i + 1;
        }
    }
    return max_words;
}

/// Interface decorations a variable (or block member) loses when it stops
/// being an interface variable.
inline bool interface_decoration(u32 d) {
    switch (d) {
    case spv::DecorationBuiltIn: case spv::DecorationLocation: case spv::DecorationComponent:
    case spv::DecorationFlat: case spv::DecorationNoPerspective: case spv::DecorationCentroid:
    case spv::DecorationSample: case spv::DecorationInvariant: case spv::DecorationIndex:
    case spv::DecorationPatch: case spv::DecorationXfbBuffer: case spv::DecorationXfbStride:
    case spv::DecorationStream: case spv::DecorationPerPrimitiveEXT: case spv::DecorationPassthroughNV:
        return true;
    default:
        return false;
    }
}

/// One scalar or vector of an interface variable and where it lives in a
/// record.
struct Leaf {
    u32 var{0};
    std::vector<u32> path;  // access-chain indices (literal values)
    u32 type{0};            // scalar or vector type
    u32 scalar{0};
    u32 count{1};
    bool is_float{false};
    u32 location{0};        // of a built-in array: the slot within the built-in's
    u32 component{0};
    u32 builtin{~0u};       // the built-in this leaf carries, or ~0
    i32 vertex{-1};         // a per-vertex input's vertex (path[0])
    u32 slot{0};            // place_leaves
};

class StageRewriter {
public:
    StageRewriter(std::span<const u32> words, std::string_view entry, spv::ExecutionModel model)
        : m_in(words), m_entry(entry), m_model(model) {}
    virtual ~StageRewriter() = default;

protected:
    struct Type {
        spv::Op op{spv::OpNop};
        std::vector<u32> operands;
    };

    // ---- Scan ------------------------------------------------------------------

    bool scan() {
        if (m_in.size() < 5 || m_in[0] != spv::MagicNumber) return fail("not a SPIR-V module");
        m_version = m_in[1];
        m_bound = m_in[3];
        for (usize at = 5; at < m_in.size();) {
            const u32 count = m_in[at] >> spv::WordCountShift;
            if (!count || at + count > m_in.size()) return fail("truncated instruction stream");
            m_insts.push_back({at, count, static_cast<spv::Op>(m_in[at] & spv::OpCodeMask)});
            at += count;
        }
        bool in_function = false;
        for (usize index = 0; index < m_insts.size(); ++index) {
            const auto& inst = m_insts[index];
            const u32* x = w(inst);
            switch (inst.op) {
            case spv::OpCapability:
                if (inst.count >= 2 && x[1] == spv::CapabilityGeometryStreams) m_streams = true;
                break;
            case spv::OpEntryPoint: {
                const char* name = reinterpret_cast<const char*>(x + 3);
                const u32 limit = inst.count - 3;
                if (x[1] == static_cast<u32>(m_model) &&
                    std::string_view(name, strnlen(name, limit * 4)) == m_entry) {
                    m_entry_index = index;
                    m_entry_function = x[2];
                    const u32 name_words = string_words(x + 3, limit);
                    for (u32 i = 3 + name_words; i < inst.count; ++i) m_interface.push_back(x[i]);
                }
                break;
            }
            case spv::OpExecutionMode:
                if (inst.count >= 3) m_modes.push_back({x[1], std::vector<u32>(x + 2, x + inst.count)});
                break;
            case spv::OpDecorate:
                if (inst.count >= 3) {
                    m_decorations[x[1]].push_back(x[2]);
                    if (x[2] == spv::DecorationBuiltIn && inst.count >= 4) m_builtin[x[1]] = x[3];
                    if (x[2] == spv::DecorationLocation && inst.count >= 4) m_location[x[1]] = x[3];
                    if (x[2] == spv::DecorationComponent && inst.count >= 4) m_component[x[1]] = x[3];
                    if (x[2] == spv::DecorationDescriptorSet && inst.count >= 4) m_sets.insert(x[3]);
                }
                break;
            case spv::OpMemberDecorate:
                if (inst.count >= 4) {
                    if (x[3] == spv::DecorationBuiltIn && inst.count >= 5) m_member_builtin[{x[1], x[2]}] = x[4];
                    if (x[3] == spv::DecorationLocation && inst.count >= 5) m_member_location[{x[1], x[2]}] = x[4];
                    if (x[3] == spv::DecorationComponent && inst.count >= 5) m_member_component[{x[1], x[2]}] = x[4];
                }
                break;
            case spv::OpFunction:
                if (m_first_function == ~usize{0}) m_first_function = index;
                if (x[2] == m_entry_function) m_void_fn_type = x[4], m_void = x[1];
                break;
            case spv::OpEmitStreamVertex: case spv::OpEndStreamPrimitive:
                m_streams = true;
                break;
            default:
                break;
            }
            if (inst.op >= spv::OpTypeVoid && inst.op <= spv::OpTypeForwardPointer && inst.op != spv::OpTypeForwardPointer &&
                inst.count >= 2) {
                Type t{inst.op, std::vector<u32>(x + 2, x + inst.count)};
                m_types[x[1]] = t;
                if (inst.op != spv::OpTypeStruct && inst.op != spv::OpTypeArray && inst.op != spv::OpTypeRuntimeArray) {
                    m_type_index[key_of(inst.op, t.operands)] = x[1];
                }
            }
            bool has_result = false, has_type = false;
            spv::HasResultAndType(inst.op, &has_result, &has_type);
            if (has_result && has_type && inst.count >= 3) m_result_type[x[2]] = x[1];
            if (inst.op == spv::OpVariable && inst.count >= 4) m_variable_storage[x[2]] = x[3];
            if (inst.op == spv::OpConstant && inst.count >= 4) m_constant_value[x[2]] = x[3];
            // Ids a function defines (itself, its parameters, labels, results).
            if (inst.op == spv::OpFunction) in_function = true;
            if (in_function && has_result && inst.count >= 2) m_function_ids.insert(has_type ? x[2] : x[1]);
            if (inst.op == spv::OpFunctionEnd) in_function = false;
        }
        if (m_entry_index == ~usize{0} || m_first_function == ~usize{0} || !m_void_fn_type) {
            return fail("no entry point of that name and stage");
        }
        note_chains();
        return true;
    }

    /// Every pointer into an interface variable: the variable and all the
    /// indices from it (a base precedes its uses, SPIR-V 2.16.1).
    struct Chain {
        u32 var{0};
        std::vector<u32> indices;  // ids
    };
    void note_chains() {
        for (const u32 var : m_interface) {
            const auto storage = m_variable_storage.find(var);
            if (storage != m_variable_storage.end() && (storage->second == spv::StorageClassInput ||
                                                        storage->second == spv::StorageClassOutput)) {
                m_chains[var] = {var, {}};
            }
        }
        for (const auto& inst : m_insts) {
            const u32* x = w(inst);
            const bool access = inst.op == spv::OpAccessChain || inst.op == spv::OpInBoundsAccessChain;
            if ((!access && inst.op != spv::OpCopyObject) || inst.count < 4) continue;
            const auto base = m_chains.find(x[3]);
            if (base == m_chains.end()) continue;
            Chain chain = base->second;
            if (access) chain.indices.insert(chain.indices.end(), x + 4, x + inst.count);
            m_chains[x[2]] = std::move(chain);
        }
    }

    // ---- Interface ---------------------------------------------------------------

    /// Variables of the entry interface in @p storage.
    std::vector<u32> interface_of(u32 storage) const {
        std::vector<u32> out;
        for (const u32 id : m_interface) {
            const auto found = m_variable_storage.find(id);
            if (found != m_variable_storage.end() && found->second == storage) out.push_back(id);
        }
        return out;
    }

    u32 pointee(u32 var) const {
        const auto pointer = m_types.find(m_result_type.at(var));
        return pointer == m_types.end() ? 0 : pointer->second.operands[1];
    }

    std::optional<u32> array_length(const Type& t) const {
        if (t.operands.size() < 2) return std::nullopt;
        const auto length = m_constant_value.find(t.operands[1]);
        if (length == m_constant_value.end() || !length->second) return std::nullopt;
        return length->second;
    }

    /// The record slot (its first, for the distances) and component of a
    /// built-in; nullopt for one a record does not carry.
    static std::optional<std::pair<u32, u32>> builtin_place(const StageRecordLayout& record, u32 builtin) {
        const auto at = [](bool held, u32 slot, u32 component) {
            return held ? std::optional{std::pair{slot, component}} : std::nullopt;
        };
        switch (builtin) {
        case spv::BuiltInPosition: return at(record.position, record.position_slot(), 0);
        case spv::BuiltInPointSize: return at(record.misc, record.misc_slot(), 0);
        case spv::BuiltInLayer: return at(record.misc, record.misc_slot(), 1);
        case spv::BuiltInViewportIndex: return at(record.misc, record.misc_slot(), 2);
        case spv::BuiltInPrimitiveId: return at(record.misc, record.misc_slot(), 3);
        case spv::BuiltInClipDistance: return at(record.clip, record.clip_slot(), 0);
        case spv::BuiltInCullDistance: return at(record.cull, record.cull_slot(), 0);
        default: return std::nullopt;
        }
    }

    /// Gives every leaf its slot in @p record; a leaf the record does not
    /// hold (its reader does not read it) is dropped.
    static void place_leaves(std::vector<Leaf>& leaves, const StageRecordLayout& record) {
        std::vector<Leaf> placed;
        for (auto& leaf : leaves) {
            if (leaf.builtin == ~0u) {
                const auto slot = record.location_slot(leaf.location);
                if (!slot) continue;
                leaf.slot = *slot;
            } else {
                const auto place = builtin_place(record, leaf.builtin);
                if (!place) continue;
                leaf.slot = place->first + leaf.location;
                leaf.component += place->second;
            }
            placed.push_back(std::move(leaf));
        }
        leaves = std::move(placed);
    }

    struct Shape {
        u32 scalar{0};
        u32 count{1};
        bool is_float{false};
        u32 width{32};
    };
    std::optional<Shape> shape_of(u32 type) const {
        const auto found = m_types.find(type);
        if (found == m_types.end()) return std::nullopt;
        const Type& t = found->second;
        if (t.op == spv::OpTypeVector) {
            auto inner = shape_of(t.operands[0]);
            if (!inner || inner->count != 1) return std::nullopt;
            inner->count = t.operands[1];
            return inner;
        }
        if (t.op == spv::OpTypeFloat) return Shape{type, 1, true, t.operands[0]};
        if (t.op == spv::OpTypeInt) return Shape{type, 1, false, t.operands[0]};
        return std::nullopt;
    }

    /// The leaves of @p type at @p path: a built-in member maps to its slot;
    /// anything else takes Locations from @p location (advanced past what it
    /// consumes) at @p component (spec "Location Assignment": a 32-bit
    /// scalar or vector one Location, an array one per element, a matrix one
    /// per column, a block member at its own Location or the next).
    bool collect_type(u32 var, u32 type, std::vector<u32> path, std::optional<u32>& location, u32 component,
                      u32 builtin, i32 vertex, std::vector<Leaf>& out) {
        const auto found = m_types.find(type);
        if (found == m_types.end()) return fail_bool("interface type");
        const Type& t = found->second;
        if (builtin != ~0u) {
            if (!builtin_place(StageRecordLayout::whole(0), builtin)) return true;  // not a record's
            if (builtin == spv::BuiltInClipDistance || builtin == spv::BuiltInCullDistance) {
                if (t.op != spv::OpTypeArray) return fail_bool("a clip or cull distance that is not an array");
                const auto length = array_length(t);
                const auto elem = shape_of(t.operands[0]);
                if (!length || *length > kStageMaxDistances || !elem || !elem->is_float || elem->count != 1 ||
                    elem->width != 32) return fail_bool("a clip or cull distance array of an unsupported shape");
                for (u32 e = 0; e < *length; ++e) {
                    Leaf leaf{var, path, t.operands[0], elem->scalar, 1, true, e / 4, e % 4, builtin, vertex};
                    leaf.path.push_back(e);
                    out.push_back(std::move(leaf));
                }
                return true;
            }
            const auto shape = shape_of(type);
            if (!shape || shape->width != 32) return fail_bool("a built-in of an unsupported type");
            out.push_back({var, path, type, shape->scalar, shape->count, shape->is_float, 0, 0, builtin, vertex});
            return true;
        }
        if (t.op == spv::OpTypeStruct) {
            for (u32 member = 0; member < t.operands.size(); ++member) {
                std::vector<u32> sub = path;
                sub.push_back(member);
                const auto mb = m_member_builtin.find({type, member});
                if (mb != m_member_builtin.end()) {
                    std::optional<u32> none;
                    if (!collect_type(var, t.operands[member], sub, none, 0, mb->second, vertex, out)) return false;
                    continue;
                }
                if (const auto ml = m_member_location.find({type, member}); ml != m_member_location.end()) {
                    location = ml->second;
                }
                const auto mc = m_member_component.find({type, member});
                if (!collect_type(var, t.operands[member], sub, location,
                                  mc == m_member_component.end() ? 0u : mc->second, ~0u, vertex, out)) return false;
            }
            return true;
        }
        if (t.op == spv::OpTypeArray) {
            const auto length = array_length(t);
            if (!length) return fail_bool("an interface array without a constant length");
            for (u32 e = 0; e < *length; ++e) {
                std::vector<u32> sub = path;
                sub.push_back(e);
                if (!collect_type(var, t.operands[0], sub, location, component, ~0u, vertex, out)) return false;
            }
            return true;
        }
        if (t.op == spv::OpTypeMatrix) {
            for (u32 c = 0; c < t.operands[1]; ++c) {
                std::vector<u32> sub = path;
                sub.push_back(c);
                if (!collect_type(var, t.operands[0], sub, location, 0, ~0u, vertex, out)) return false;
            }
            return true;
        }
        const auto shape = shape_of(type);
        if (!shape) return fail_bool("an interface variable of a struct or non-numeric leaf type");
        // 16- and 64-bit interface components need storageInputOutput16 /
        // shaderFloat64, neither offered.
        if (shape->width != 32) return fail_bool("an interface component that is not 32-bit");
        if (!location) return fail_bool("an interface variable without a Location");
        if (component + shape->count > 4) return fail_bool("an interface Component range past w");
        out.push_back({var, path, type, shape->scalar, shape->count, shape->is_float, *location, component, ~0u, vertex});
        m_location_end = std::max(m_location_end, *location + 1);
        ++*location;
        return true;
    }

    /// The leaves of interface variable @p var; with @p vertices, an array of
    /// one element per input vertex.
    bool collect(u32 var, u32 vertices, std::vector<Leaf>& out) {
        u32 type = pointee(var);
        if (!type) return fail_bool("interface variable type");
        const auto builtin = m_builtin.find(var);
        std::optional<u32> location;
        if (const auto l = m_location.find(var); l != m_location.end()) location = l->second;
        const auto c = m_component.find(var);
        const u32 component = c == m_component.end() ? 0u : c->second;
        const u32 b = builtin == m_builtin.end() ? ~0u : builtin->second;
        if (!vertices) return collect_type(var, type, {}, location, component, b, -1, out);
        const Type& t = m_types.at(type);
        const auto length = t.op == spv::OpTypeArray ? array_length(t) : std::nullopt;
        if (!length || *length != vertices) {
            return fail_bool("a geometry input that is not an array of the input primitive's vertices");
        }
        for (u32 k = 0; k < *length; ++k) {
            std::optional<u32> loc = location;
            if (!collect_type(var, t.operands[0], {k}, loc, component, b, static_cast<i32>(k), out)) return false;
        }
        return true;
    }

    /// Struct types that are interface blocks of @p var (directly, or as an
    /// array element).
    void note_block_types(u32 var) {
        u32 type = pointee(var);
        while (type) {
            const auto& t = m_types.at(type);
            if (t.op == spv::OpTypeStruct) {
                m_block_types.insert(type);
                return;
            }
            if (t.op != spv::OpTypeArray) return;
            type = t.operands[0];
        }
    }

    /// Whether the shader writes the variable of @p leaf at the leaf's first
    /// path element (a block member), or the variable as a whole.
    bool written(const Leaf& leaf) {
        if (m_written.empty()) scan_writes();
        if (m_written.contains({leaf.var, ~0u})) return true;
        return !leaf.path.empty() && m_written.contains({leaf.var, leaf.path[0]});
    }
    void scan_writes() {
        m_written.insert({0, 0});  // non-empty marker
        for (const auto& inst : m_insts) {
            const u32* x = w(inst);
            if ((inst.op != spv::OpStore && inst.op != spv::OpCopyMemory) || inst.count < 3) continue;
            const auto chain = m_chains.find(x[1]);
            if (chain == m_chains.end()) continue;
            // The first index when it is a constant, else the whole variable.
            u32 member = ~0u;
            if (!chain->second.indices.empty()) {
                const auto index = m_constant_value.find(chain->second.indices[0]);
                if (index != m_constant_value.end()) member = index->second;
            }
            m_written.insert({chain->second.var, member});
        }
    }

    // ---- Emission helpers ----------------------------------------------------------

    u32 fresh() { return m_bound++; }

    static void put(std::vector<u32>& out, spv::Op op, std::initializer_list<u32> operands) {
        out.push_back((static_cast<u32>(operands.size() + 1) << spv::WordCountShift) | op);
        out.insert(out.end(), operands);
    }
    static void put_v(std::vector<u32>& out, spv::Op op, const std::vector<u32>& operands) {
        out.push_back((static_cast<u32>(operands.size() + 1) << spv::WordCountShift) | op);
        out.insert(out.end(), operands.begin(), operands.end());
    }

    static std::string key_of(spv::Op op, const std::vector<u32>& operands) {
        std::string key(reinterpret_cast<const char*>(&op), sizeof(op));
        key.append(reinterpret_cast<const char*>(operands.data()), operands.size() * sizeof(u32));
        return key;
    }

    u32 type(spv::Op op, std::vector<u32> operands) {
        const auto key = key_of(op, operands);
        if (const auto found = m_type_index.find(key); found != m_type_index.end()) return found->second;
        const u32 id = fresh();
        std::vector<u32> all{id};
        all.insert(all.end(), operands.begin(), operands.end());
        put_v(m_decls, op, all);
        m_type_index[key] = id;
        m_types[id] = Type{op, operands};
        return id;
    }
    u32 t_uint() { return type(spv::OpTypeInt, {32, 0}); }
    u32 t_int() { return type(spv::OpTypeInt, {32, 1}); }
    u32 t_bool() { return type(spv::OpTypeBool, {}); }
    u32 t_vec(u32 scalar, u32 n) { return n == 1 ? scalar : type(spv::OpTypeVector, {scalar, n}); }
    u32 t_ptr(u32 storage, u32 pointee_type) { return type(spv::OpTypePointer, {storage, pointee_type}); }

    u32 c_uint(u32 v) {
        const auto key = std::make_pair(t_uint(), v);
        if (const auto found = m_constants.find(key); found != m_constants.end()) return found->second;
        const u32 id = fresh();
        put(m_decls, spv::OpConstant, {t_uint(), id, v});
        m_constants[key] = id;
        return id;
    }
    u32 c_null(u32 ty) {
        if (const auto found = m_nulls.find(ty); found != m_nulls.end()) return found->second;
        const u32 id = fresh();
        put(m_decls, spv::OpConstantNull, {ty, id});
        m_nulls[ty] = id;
        return id;
    }

    std::vector<u32>* m_code{nullptr};
    u32 op1(spv::Op op, u32 ty, u32 a) {
        const u32 id = fresh();
        put(*m_code, op, {ty, id, a});
        return id;
    }
    u32 op2(spv::Op op, u32 ty, u32 a, u32 b) {
        const u32 id = fresh();
        put(*m_code, op, {ty, id, a, b});
        return id;
    }
    u32 add(u32 a, u32 b) { return op2(spv::OpIAdd, t_uint(), a, b); }
    u32 mul(u32 a, u32 b) { return op2(spv::OpIMul, t_uint(), a, b); }
    u32 select(u32 ty, u32 cond, u32 a, u32 b) {
        const u32 id = fresh();
        put(*m_code, spv::OpSelect, {ty, id, cond, a, b});
        return id;
    }
    u32 label() { return fresh(); }
    void begin_block(u32 id) { put(*m_code, spv::OpLabel, {id}); }
    void branch(u32 target) { put(*m_code, spv::OpBranch, {target}); }
    void branch_if(u32 cond, u32 yes, u32 no, u32 merge) {
        put(*m_code, spv::OpSelectionMerge, {merge, 0});
        put(*m_code, spv::OpBranchConditional, {cond, yes, no});
    }
    u32 load(u32 ty, u32 pointer) { return op1(spv::OpLoad, ty, pointer); }
    void store(u32 pointer, u32 value) { put(*m_code, spv::OpStore, {pointer, value}); }

    /// A block { elem data[]; } of 32-bit words (stride 4) or record slots
    /// (uvec4, stride 16), and the pointer types into it.
    struct BufferType {
        u32 block{0};
        u32 element{0};
        u32 word{0};
    };
    BufferType& buffer_type(bool slots) {
        BufferType& t = slots ? m_slot_buffer : m_word_buffer;
        if (t.block) return t;
        const bool sb = m_version >= 0x00010300u;
        m_storage = sb ? spv::StorageClassStorageBuffer : spv::StorageClassUniform;
        const u32 element = slots ? t_vec(t_uint(), 4) : t_uint();
        const u32 data = fresh();
        put(m_decls, spv::OpTypeRuntimeArray, {data, element});
        t.block = fresh();
        put(m_decls, spv::OpTypeStruct, {t.block, data});
        put(m_annotations, spv::OpDecorate, {data, spv::DecorationArrayStride, slots ? 16u : 4u});
        put(m_annotations, spv::OpDecorate, {t.block, sb ? spv::DecorationBlock : spv::DecorationBufferBlock});
        put(m_annotations, spv::OpMemberDecorate, {t.block, 0, spv::DecorationOffset, 0});
        t.element = t_ptr(m_storage, element);
        t.word = t_ptr(m_storage, t_uint());
        return t;
    }
    u32 buffer(u32 binding, bool writable, bool slots) {
        if (const auto found = m_buffers.find(binding); found != m_buffers.end()) return found->second;
        const u32 block = buffer_type(slots).block;
        const u32 var = fresh();
        put(m_decls, spv::OpVariable, {t_ptr(m_storage, block), var, m_storage});
        put(m_annotations, spv::OpDecorate, {var, spv::DecorationDescriptorSet, m_buffer_set});
        put(m_annotations, spv::OpDecorate, {var, spv::DecorationBinding, binding});
        if (!writable) put(m_annotations, spv::OpDecorate, {var, spv::DecorationNonWritable});
        m_buffers[binding] = var;
        if (m_version >= 0x00010400u) m_added_interface.push_back(var);
        return var;
    }
    /// A buffer of 32-bit words at (m_buffer_set, @p binding).
    u32 word_buffer(u32 binding, bool writable) { return buffer(binding, writable, false); }
    /// A buffer of record slots there.
    u32 slot_buffer(u32 binding, bool writable) { return buffer(binding, writable, true); }

    u32 word_pointer(u32 words, u32 index) {
        const u32 id = fresh();
        put(*m_code, spv::OpAccessChain, {buffer_type(false).element, id, words, c_uint(0), index});
        return id;
    }
    u32 load_word(u32 words, u32 index) { return load(t_uint(), word_pointer(words, index)); }
    void store_word(u32 words, u32 index, u32 value) { store(word_pointer(words, index), value); }
    u32 slot_pointer(u32 slots, u32 index) {
        const u32 id = fresh();
        put(*m_code, spv::OpAccessChain, {buffer_type(true).element, id, slots, c_uint(0), index});
        return id;
    }

    /// @p count components of the uvec4 @p slot from @p component on, as a
    /// value of @p ty (scalar or vector of 32-bit @p scalar).
    u32 unpack(u32 slot, u32 component, u32 count, u32 ty, u32 scalar) {
        u32 bits = slot;
        if (count == 1) {
            bits = fresh();
            put(*m_code, spv::OpCompositeExtract, {t_uint(), bits, slot, component});
        } else if (count < 4) {
            bits = fresh();
            std::vector<u32> operands{t_vec(t_uint(), count), bits, slot, slot};
            for (u32 c = 0; c < count; ++c) operands.push_back(component + c);
            put_v(*m_code, spv::OpVectorShuffle, operands);
        }
        return scalar == t_uint() ? bits : op1(spv::OpBitcast, ty, bits);
    }

    /// A new Private variable of @p ty, zero-initialized.
    u32 private_var(u32 ty) {
        const u32 init = c_null(ty);
        const u32 var = fresh();
        put(m_decls, spv::OpVariable, {t_ptr(spv::StorageClassPrivate, ty), var, spv::StorageClassPrivate, init});
        if (m_version >= 0x00010400u) m_added_interface.push_back(var);
        return var;
    }

    /// A built-in Input variable of @p ty.
    u32 builtin_input(u32 ty, u32 builtin) {
        const u32 var = fresh();
        put(m_decls, spv::OpVariable, {t_ptr(spv::StorageClassInput, ty), var, spv::StorageClassInput});
        put(m_annotations, spv::OpDecorate, {var, spv::DecorationBuiltIn, builtin});
        m_added_interface.push_back(var);
        return var;
    }

    /// The storage class a leaf's variable has in the rewritten module.
    u32 storage_of(u32 var) const {
        return m_replaced.contains(var) ? spv::StorageClassPrivate : m_variable_storage.at(var);
    }

    /// A pointer to @p leaf.
    u32 leaf_pointer(const Leaf& leaf) {
        if (leaf.path.empty()) return leaf.var;
        const u32 id = fresh();
        std::vector<u32> operands{t_ptr(storage_of(leaf.var), leaf.type), id, leaf.var};
        for (const u32 index : leaf.path) operands.push_back(c_uint(index));
        put_v(*m_code, spv::OpAccessChain, operands);
        return id;
    }

    /// Stores @p leaves as the record whose first slot is @p base of
    /// @p slots, a whole slot at a time (a component nothing writes is 0).
    void store_record(const std::vector<Leaf>& leaves, u32 slots, u32 base) {
        std::map<u32, std::array<u32, 4>> parts;
        for (const auto& leaf : leaves) {
            const u32 value = load(leaf.type, leaf_pointer(leaf));
            auto& slot = parts[leaf.slot];
            const u32 bits = leaf.scalar == t_uint() ? value
                                                     : op1(spv::OpBitcast, t_vec(t_uint(), leaf.count), value);
            if (leaf.count == 4) {
                store(slot_pointer(slots, add(base, c_uint(leaf.slot))), bits);
                parts.erase(leaf.slot);
                continue;
            }
            for (u32 c = 0; c < leaf.count; ++c) {
                u32 part = bits;
                if (leaf.count > 1) {
                    part = fresh();
                    put(*m_code, spv::OpCompositeExtract, {t_uint(), part, bits, c});
                }
                slot[leaf.component + c] = part;
            }
        }
        for (const auto& [slot, words] : parts) {
            const u32 value = fresh();
            std::vector<u32> operands{t_vec(t_uint(), 4), value};
            for (const u32 word : words) operands.push_back(word ? word : c_uint(0));
            put_v(*m_code, spv::OpCompositeConstruct, operands);
            store(slot_pointer(slots, add(base, c_uint(slot))), value);
        }
    }

    /// Loads @p leaves from the record whose first slot is @p base of
    /// @p slots.
    void load_record(const std::vector<Leaf>& leaves, u32 slots, u32 base) {
        std::map<u32, u32> loaded;
        for (const auto& leaf : leaves) {
            u32& slot = loaded[leaf.slot];
            if (!slot) slot = load(t_vec(t_uint(), 4), slot_pointer(slots, add(base, c_uint(leaf.slot))));
            store(leaf_pointer(leaf), unpack(slot, leaf.component, leaf.count, leaf.type, leaf.scalar));
        }
    }

    /// Stores @p value (a u32) into a scalar built-in replacement of its type.
    void store_scalar(u32 var, u32 value) {
        const u32 ty = pointee(var);
        store(var, ty == t_uint() ? value : op1(spv::OpBitcast, ty, value));
    }

    /// The thread's index (GlobalInvocationId.x).
    u32 thread_index() {
        const u32 uvec3 = t_vec(t_uint(), 3);
        const u32 gid = builtin_input(uvec3, spv::BuiltInGlobalInvocationId);
        const u32 vec = load(uvec3, gid);
        const u32 x = fresh();
        put(*m_code, spv::OpCompositeExtract, {t_uint(), x, vec, 0});
        return x;
    }

    /// Threads past the dispatched @p count (the last threadgroup's tail)
    /// return at once.
    void guard_threads(u32 thread, u32 count) {
        const u32 inside = op2(spv::OpULessThan, t_bool(), thread, count);
        const u32 go = label(), stop = label();
        put(*m_code, spv::OpSelectionMerge, {go, 0});
        put(*m_code, spv::OpBranchConditional, {inside, go, stop});
        begin_block(stop);
        put(*m_code, spv::OpReturn, {});
        begin_block(go);
    }

    u32 begin_function() {
        const u32 id = fresh();
        put(*m_code, spv::OpFunction, {m_void, id, 0, m_void_fn_type});
        begin_block(label());
        return id;
    }
    void end_function() {
        put(*m_code, spv::OpReturn, {});
        put(*m_code, spv::OpFunctionEnd, {});
    }
    void call(u32 function) {
        const u32 id = fresh();
        put(*m_code, spv::OpFunctionCall, {m_void, id, function});
    }
    // ---- Module assembly ---------------------------------------------------------------

    static bool is_preamble_or_debug(spv::Op op) {
        switch (op) {
        case spv::OpCapability: case spv::OpExtension: case spv::OpExtInstImport: case spv::OpMemoryModel:
        case spv::OpEntryPoint: case spv::OpExecutionMode: case spv::OpExecutionModeId: case spv::OpString:
        case spv::OpSourceExtension: case spv::OpSource: case spv::OpSourceContinued: case spv::OpName:
        case spv::OpMemberName: case spv::OpModuleProcessed: case spv::OpNop:
            return true;
        default:
            return false;
        }
    }
    static bool is_annotation(spv::Op op) {
        return op == spv::OpDecorate || op == spv::OpMemberDecorate || op == spv::OpDecorationGroup ||
               op == spv::OpGroupDecorate || op == spv::OpGroupMemberDecorate || op == spv::OpDecorateId ||
               op == spv::OpDecorateString || op == spv::OpMemberDecorateString;
    }

    // Hooks of assemble().

    /// Whether variable @p id leaves the module altogether.
    virtual bool dropped(u32) const { return false; }
    /// Whether the guest's functions stay.
    virtual bool keeps_functions() const { return true; }
    /// Whether decoration instruction @p x (OpDecorate) goes.
    virtual bool drops_decoration(const u32*) const { return false; }
    /// Emits the replacement of a function-body instruction into m_code;
    /// false to keep the instruction.
    virtual bool rewrite_instruction(const Inst&, const u32*) { return false; }

    /// Execution modes about float arithmetic stay with the entry point
    /// whatever its execution model (SPV_KHR_float_controls).
    static bool float_controls_mode(u32 mode) {
        return mode >= spv::ExecutionModeDenormPreserve && mode <= spv::ExecutionModeRoundingModeRTZ;
    }

    StageRewriteResult assemble(spv::ExecutionModel new_model) {
        // Replaced interface variables are redeclared Private, zero-
        // initialized so nothing reads junk.
        for (const u32 var : m_replaced) {
            if (dropped(var)) continue;
            const u32 ty = pointee(var);
            const u32 pointer = t_ptr(spv::StorageClassPrivate, ty);
            put(m_decls, spv::OpVariable, {pointer, var, spv::StorageClassPrivate, c_null(ty)});
        }
        // Access chains rooted at a replaced variable take Private pointers;
        // those into a dropped variable go with it.
        std::unordered_map<u32, u32> retype;
        std::unordered_set<u32> gone;
        for (const auto& inst : m_insts) {
            const u32* x = w(inst);
            const bool chain = (inst.op == spv::OpAccessChain || inst.op == spv::OpInBoundsAccessChain ||
                                inst.op == spv::OpCopyObject) && inst.count >= 4;
            if (chain) {
                const auto found = m_chains.find(x[2]);
                if (found == m_chains.end() || !m_replaced.contains(found->second.var)) continue;
                if (dropped(found->second.var)) {
                    gone.insert(x[2]);
                } else {
                    retype[x[2]] = t_ptr(spv::StorageClassPrivate, m_types.at(x[1]).operands[1]);
                }
            }
            if (inst.op == spv::OpFunctionCall) {
                for (u32 i = 4; i < inst.count; ++i) {
                    const auto found = m_chains.find(x[i]);
                    if (found != m_chains.end() && m_replaced.contains(found->second.var)) {
                        fail("an interface variable passed to a function by pointer");
                        return std::move(m_result);
                    }
                }
            }
        }

        std::vector<u32> out(m_in.begin(), m_in.begin() + 5);
        std::vector<u32> body;
        const bool keep_private = m_version >= 0x00010400u;
        bool modes_emitted = false, capabilities_emitted = false, annotations_emitted = false;
        for (usize index = 0; index < m_insts.size() && index < m_first_function; ++index) {
            const auto& inst = m_insts[index];
            const u32* x = w(inst);
            if (!capabilities_emitted && inst.op != spv::OpCapability) {
                for (const u32 cap : m_extra_capabilities) put(out, spv::OpCapability, {cap});
                if (!m_extra_extension.empty()) {
                    std::vector<u32> name((m_extra_extension.size() + 4) / 4, 0);
                    std::memcpy(name.data(), m_extra_extension.data(), m_extra_extension.size());
                    put_v(out, spv::OpExtension, name);
                }
                capabilities_emitted = true;
            }
            if (m_import_glsl && inst.op == spv::OpMemoryModel) {
                constexpr std::string_view kName = "GLSL.std.450";
                std::vector<u32> import(1 + (kName.size() + 4) / 4, 0);
                import[0] = m_import_glsl;
                std::memcpy(&import[1], kName.data(), kName.size());
                put_v(out, spv::OpExtInstImport, import);
            }
            if (!modes_emitted && inst.op != spv::OpCapability && inst.op != spv::OpExtension &&
                inst.op != spv::OpExtInstImport && inst.op != spv::OpMemoryModel && inst.op != spv::OpEntryPoint) {
                for (const auto& mode : m_entry_modes) {
                    std::vector<u32> operands{m_new_entry};
                    operands.insert(operands.end(), mode.begin(), mode.end());
                    put_v(out, spv::OpExecutionMode, operands);
                }
                modes_emitted = true;
            }
            if (!annotations_emitted && !is_preamble_or_debug(inst.op) && !is_annotation(inst.op)) {
                m_annotations_at = out.size();
                annotations_emitted = true;
            }
            switch (inst.op) {
            case spv::OpEntryPoint: {
                // The module's other entry points go: they may name
                // variables this rewrite takes away.
                if (index != m_entry_index) continue;
                const u32 name_words = string_words(x + 3, inst.count - 3);
                std::vector<u32> entry{static_cast<u32>(new_model), m_new_entry};
                entry.insert(entry.end(), x + 3, x + 3 + name_words);
                for (const u32 id : m_interface) {
                    if ((m_replaced.contains(id) && !keep_private) || dropped(id)) continue;
                    entry.push_back(id);
                }
                entry.insert(entry.end(), m_added_interface.begin(), m_added_interface.end());
                put_v(out, spv::OpEntryPoint, entry);
                continue;
            }
            case spv::OpExecutionMode: case spv::OpExecutionModeId:
                if (x[1] == m_entry_function && inst.op == spv::OpExecutionMode && float_controls_mode(x[2])) {
                    out.insert(out.end(), x, x + inst.count);
                    out[out.size() - inst.count + 1] = m_new_entry;
                }
                continue;
            case spv::OpName: case spv::OpDecorate: case spv::OpDecorateId: case spv::OpDecorateString:
                if (dropped(x[1]) || gone.contains(x[1])) continue;
                if (!keeps_functions() && m_function_ids.contains(x[1])) continue;
                if (inst.op == spv::OpDecorate &&
                    ((m_replaced.contains(x[1]) && interface_decoration(x[2])) ||
                     (m_block_types.contains(x[1]) && x[2] == spv::DecorationBlock) || drops_decoration(x))) continue;
                break;
            case spv::OpMemberDecorate:
                if (m_block_types.contains(x[1]) && interface_decoration(x[3])) continue;
                break;
            case spv::OpVariable:
                if (m_replaced.contains(x[2]) || dropped(x[2])) continue;
                break;
            default:
                break;
            }
            out.insert(out.end(), x, x + inst.count);
        }
        if (!annotations_emitted || !modes_emitted) {
            fail("module layout could not be extended");
            return std::move(m_result);
        }
        m_code = &body;
        for (usize index = m_first_function; keeps_functions() && index < m_insts.size(); ++index) {
            const auto& inst = m_insts[index];
            const u32* x = w(inst);
            if (rewrite_instruction(inst, x)) {
                if (!m_result.failure.empty()) return std::move(m_result);
                continue;
            }
            const usize at = body.size();
            const bool result = inst.count >= 3 && (inst.op == spv::OpAccessChain ||
                                                    inst.op == spv::OpInBoundsAccessChain ||
                                                    inst.op == spv::OpCopyObject);
            if (result && gone.contains(x[2])) continue;
            body.insert(body.end(), x, x + inst.count);
            if (result && retype.contains(x[2])) body[at + 1] = retype[x[2]];
        }
        out.insert(out.begin() + static_cast<std::ptrdiff_t>(m_annotations_at), m_annotations.begin(),
                   m_annotations.end());
        out.insert(out.end(), m_decls.begin(), m_decls.end());
        out.insert(out.end(), body.begin(), body.end());
        out.insert(out.end(), m_functions.begin(), m_functions.end());
        out[3] = m_bound;
        m_result.words = std::move(out);
        return std::move(m_result);
    }

    bool fail(std::string why) {
        m_result.words.clear();
        m_result.failure = std::move(why);
        return false;
    }
    bool fail_bool(const char* why) { return fail(why); }
    const u32* w(const Inst& i) const { return &m_in[i.at]; }

    std::span<const u32> m_in;
    std::string_view m_entry;
    spv::ExecutionModel m_model;
    u32 m_version{0};
    u32 m_bound{0};
    std::vector<Inst> m_insts;
    usize m_entry_index{~usize{0}};
    usize m_first_function{~usize{0}};
    u32 m_entry_function{0};
    u32 m_void{0};
    u32 m_void_fn_type{0};
    bool m_streams{false};
    std::vector<u32> m_interface;
    std::vector<std::pair<u32, std::vector<u32>>> m_modes;
    std::unordered_map<u32, Type> m_types;
    std::unordered_map<std::string, u32> m_type_index;
    std::unordered_map<u32, u32> m_result_type;
    std::unordered_map<u32, u32> m_variable_storage;
    std::unordered_map<u32, u32> m_constant_value;
    std::unordered_map<u32, std::vector<u32>> m_decorations;
    std::unordered_map<u32, u32> m_builtin;
    std::unordered_map<u32, u32> m_location;
    std::unordered_map<u32, u32> m_component;
    std::map<std::pair<u32, u32>, u32> m_member_builtin;
    std::map<std::pair<u32, u32>, u32> m_member_location;
    std::map<std::pair<u32, u32>, u32> m_member_component;
    std::set<u32> m_sets;
    std::unordered_set<u32> m_function_ids;
    std::unordered_map<u32, Chain> m_chains;

    u32 m_location_end{0};
    /// Interface variables the new stage does not have.
    std::set<u32> m_replaced;
    /// Struct types that stop being interface blocks with them.
    std::set<u32> m_block_types;
    std::set<std::pair<u32, u32>> m_written;

    /// The GLSL.std.450 import: the module's, or m_import_glsl, one to add.
    u32 m_glsl{0};
    u32 m_import_glsl{0};
    /// The descriptor set of the buffers the rewrite declares.
    u32 m_buffer_set{0};
    std::map<std::pair<u32, u32>, u32> m_constants;
    std::unordered_map<u32, u32> m_nulls;
    std::unordered_map<u32, u32> m_buffers;
    BufferType m_word_buffer;
    BufferType m_slot_buffer;
    u32 m_storage{0};
    u32 m_new_entry{0};
    /// The new entry point's execution modes (mode, operands).
    std::vector<std::vector<u32>> m_entry_modes;
    std::vector<u32> m_decls;
    std::vector<u32> m_annotations;
    std::vector<u32> m_functions;
    std::vector<u32> m_added_interface;
    std::vector<u32> m_extra_capabilities;
    std::string m_extra_extension;
    usize m_annotations_at{0};
    StageRewriteResult m_result;
};

} // namespace vitreo::graphics::spirv_stage
