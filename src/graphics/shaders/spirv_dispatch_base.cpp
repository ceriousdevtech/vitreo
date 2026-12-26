// SPDX-License-Identifier: LGPL-2.1-only
#include "graphics/shaders/spirv_dispatch_base.hpp"

#include <spirv.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace vitreo::graphics {
namespace {

struct Inst {
    usize at;
    u32 count;
    spv::Op op;
};

bool is_preamble_or_debug(spv::Op op) {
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

bool is_annotation(spv::Op op) {
    return op == spv::OpDecorate || op == spv::OpMemberDecorate || op == spv::OpDecorationGroup ||
           op == spv::OpGroupDecorate || op == spv::OpGroupMemberDecorate || op == spv::OpDecorateId ||
           op == spv::OpDecorateString || op == spv::OpMemberDecorateString;
}

void put(std::vector<u32>& out, spv::Op op, std::initializer_list<u32> operands) {
    out.push_back((static_cast<u32>(operands.size() + 1) << spv::WordCountShift) | op);
    out.insert(out.end(), operands);
}

} // namespace

DispatchBaseResult apply_dispatch_base(std::span<const u32> in, u32 base_offset) {
    DispatchBaseResult result;
    const auto fail = [&](const char* why) {
        result.words.clear();
        result.failure = why;
        return result;
    };
    if (in.size() < 5 || in[0] != spv::MagicNumber) return fail("not a SPIR-V module");
    std::vector<Inst> insts;
    for (usize at = 5; at < in.size();) {
        const u32 count = in[at] >> spv::WordCountShift;
        if (!count || at + count > in.size()) return fail("truncated instruction stream");
        insts.push_back({at, count, static_cast<spv::Op>(in[at] & spv::OpCodeMask)});
        at += count;
    }
    u32 bound = in[3];
    const u32 version = in[1];
    const auto fresh = [&] { return bound++; };

    // ---- Scan.
    u32 t_uint = 0, t_uvec3 = 0, push_var = 0, push_struct = 0, push_struct_members = 0;
    u32 workgroup_id = 0, global_id = 0, workgroup_size = 0;
    std::array<u32, 3> local_size{0, 0, 0};
    std::array<u32, 3> local_size_ids{0, 0, 0};
    std::unordered_map<u32, u32> pointer_pointee;  // OpTypePointer id -> pointee (PushConstant only)
    u32 entry_index = ~0u;
    std::unordered_map<u32, spv::BuiltIn> builtin_of;
    for (usize index = 0; index < insts.size(); ++index) {
        const auto& inst = insts[index];
        const u32* x = &in[inst.at];
        switch (inst.op) {
        case spv::OpTypeInt:
            if (x[2] == 32 && x[3] == 0 && !t_uint) t_uint = x[1];
            break;
        case spv::OpTypeVector:
            if (x[2] == t_uint && t_uint && x[3] == 3 && !t_uvec3) t_uvec3 = x[1];
            break;
        case spv::OpTypePointer:
            if (x[2] == spv::StorageClassPushConstant) pointer_pointee[x[1]] = x[3];
            break;
        case spv::OpVariable:
            if (x[3] == spv::StorageClassPushConstant) {
                push_var = x[2];
                push_struct = pointer_pointee[x[1]];
            }
            break;
        case spv::OpDecorate:
            if (x[2] == spv::DecorationBuiltIn) builtin_of[x[1]] = static_cast<spv::BuiltIn>(x[3]);
            break;
        case spv::OpExecutionMode:
            if (x[2] == spv::ExecutionModeLocalSize && inst.count >= 6) local_size = {x[3], x[4], x[5]};
            break;
        case spv::OpExecutionModeId:
            if (x[2] == spv::ExecutionModeLocalSizeId && inst.count >= 6) local_size_ids = {x[3], x[4], x[5]};
            break;
        case spv::OpEntryPoint:
            if (x[1] == spv::ExecutionModelGLCompute && entry_index == ~0u) entry_index = static_cast<u32>(index);
            break;
        default:
            break;
        }
    }
    if (entry_index == ~0u) return fail("no compute entry point");
    for (const auto& [id, builtin] : builtin_of) {
        if (builtin == spv::BuiltInWorkgroupId) workgroup_id = id;
        if (builtin == spv::BuiltInGlobalInvocationId) global_id = id;
        if (builtin == spv::BuiltInWorkgroupSize) workgroup_size = id;
    }
    if (push_struct) {
        for (const auto& inst : insts) {
            if (inst.op == spv::OpTypeStruct && in[inst.at + 1] == push_struct) push_struct_members = inst.count - 2;
        }
    }
    if (!workgroup_id && !global_id) {
        result.words.assign(in.begin(), in.end());
        return result;  // nothing reads the workgroup position
    }

    // ---- New declarations.
    std::vector<u32> early_types;  // before the first type declaration
    std::vector<u32> late_decls;   // before the first function
    std::vector<u32> annotations;
    if (!t_uint) {
        t_uint = fresh();
        put(early_types, spv::OpTypeInt, {t_uint, 32, 0});
    }
    if (!t_uvec3) {
        t_uvec3 = fresh();
        put(early_types, spv::OpTypeVector, {t_uvec3, t_uint, 3});
    }
    u32 member = 0;
    bool new_block = false;
    if (push_struct) {
        member = push_struct_members;
        annotations.push_back((5u << spv::WordCountShift) | spv::OpMemberDecorate);
        annotations.insert(annotations.end(), {push_struct, member, spv::DecorationOffset, base_offset});
    } else {
        new_block = true;
        push_struct = fresh();
        const u32 pointer = fresh();
        push_var = fresh();
        put(late_decls, spv::OpTypeStruct, {push_struct, t_uvec3});
        put(late_decls, spv::OpTypePointer, {pointer, spv::StorageClassPushConstant, push_struct});
        put(late_decls, spv::OpVariable, {pointer, push_var, spv::StorageClassPushConstant});
        put(annotations, spv::OpDecorate, {push_struct, spv::DecorationBlock});
        annotations.push_back((5u << spv::WordCountShift) | spv::OpMemberDecorate);
        annotations.insert(annotations.end(), {push_struct, 0, spv::DecorationOffset, base_offset});
    }
    const u32 member_ptr = fresh();
    const u32 member_index = fresh();
    put(late_decls, spv::OpTypePointer, {member_ptr, spv::StorageClassPushConstant, t_uvec3});
    put(late_decls, spv::OpConstant, {t_uint, member_index, member});
    u32 size_vector = workgroup_size;
    if (global_id && !size_vector) {
        size_vector = fresh();
        std::array<u32, 3> parts{};
        for (u32 c = 0; c < 3; ++c) {
            if (local_size_ids[c]) {
                parts[c] = local_size_ids[c];
            } else {
                parts[c] = fresh();
                put(late_decls, spv::OpConstant, {t_uint, parts[c], local_size[c]});
            }
        }
        put(late_decls, spv::OpConstantComposite, {t_uvec3, size_vector, parts[0], parts[1], parts[2]});
    }

    // ---- Rewrite.
    std::unordered_map<u32, std::pair<bool, u32>> chains;  // chain id -> (global?, component index id)
    std::vector<u32> out(in.begin(), in.begin() + 5);
    bool early_done = false, late_done = false, annotations_done = false;
    for (usize index = 0; index < insts.size(); ++index) {
        const auto& inst = insts[index];
        const u32* x = &in[inst.at];
        if (!annotations_done && !is_preamble_or_debug(inst.op) && !is_annotation(inst.op)) {
            out.insert(out.end(), annotations.begin(), annotations.end());
            annotations_done = true;
        }
        if (!early_done && (inst.op >= spv::OpTypeVoid && inst.op <= spv::OpTypeForwardPointer)) {
            out.insert(out.end(), early_types.begin(), early_types.end());
            early_done = true;
        }
        if (!late_done && inst.op == spv::OpFunction) {
            if (!early_done) {
                out.insert(out.end(), early_types.begin(), early_types.end());
                early_done = true;
            }
            out.insert(out.end(), late_decls.begin(), late_decls.end());
            late_done = true;
        }
        if (inst.op == spv::OpEntryPoint && index == entry_index && new_block && version >= 0x00010400u) {
            // SPIR-V 1.4: every global the entry point uses is in its interface.
            out.push_back(((inst.count + 1) << spv::WordCountShift) | spv::OpEntryPoint);
            out.insert(out.end(), x + 1, x + inst.count);
            out.push_back(push_var);
            continue;
        }
        if (inst.op == spv::OpTypeStruct && x[1] == push_struct && !new_block) {
            out.push_back(((inst.count + 1) << spv::WordCountShift) | spv::OpTypeStruct);
            out.insert(out.end(), x + 1, x + inst.count);
            out.push_back(t_uvec3);
            continue;
        }
        if ((inst.op == spv::OpAccessChain || inst.op == spv::OpInBoundsAccessChain) &&
            (x[3] == workgroup_id || x[3] == global_id) && x[3]) {
            if (inst.count != 5) return fail("an access chain into a workgroup built-in with several indices");
            chains[x[2]] = {x[3] == global_id, x[4]};
        }
        if (inst.op == spv::OpFunctionCall) {
            for (u32 w = 4; w < inst.count; ++w) {
                if ((x[w] == workgroup_id && workgroup_id) || (x[w] == global_id && global_id) || chains.contains(x[w])) {
                    return fail("a workgroup built-in passed to a function");
                }
            }
        }
        if (inst.op == spv::OpLoad) {
            const u32 type = x[1], id = x[2], pointer = x[3];
            const bool whole = (pointer == workgroup_id && workgroup_id) || (pointer == global_id && global_id);
            const auto chain = chains.find(pointer);
            if (whole || chain != chains.end()) {
                const bool global = whole ? pointer == global_id : chain->second.first;
                const u32 loaded = fresh();
                out.push_back(x[0]);
                out.insert(out.end(), {type, loaded});
                out.insert(out.end(), x + 3, x + inst.count);
                const u32 base_ptr = fresh(), base = fresh();
                put(out, spv::OpAccessChain, {member_ptr, base_ptr, push_var, member_index});
                put(out, spv::OpLoad, {t_uvec3, base, base_ptr});
                u32 offset = base;
                if (global) {
                    offset = fresh();
                    put(out, spv::OpIMul, {t_uvec3, offset, base, size_vector});
                }
                if (!whole) {
                    const u32 component = fresh();
                    put(out, spv::OpVectorExtractDynamic, {t_uint, component, offset, chain->second.second});
                    offset = component;
                }
                put(out, spv::OpIAdd, {type, id, loaded, offset});
                continue;
            }
        }
        out.insert(out.end(), x, x + inst.count);
    }
    if (!late_done) return fail("module has no function");
    out[3] = bound;
    result.words = std::move(out);
    return result;
}

DispatchBaseResult apply_view_index(std::span<const u32> in, u32 offset) {
    DispatchBaseResult result;
    const auto fail = [&](const char* why) {
        result.words.clear();
        result.failure = why;
        return result;
    };
    if (in.size() < 5 || in[0] != spv::MagicNumber) return fail("not a SPIR-V module");
    std::vector<Inst> insts;
    for (usize at = 5; at < in.size();) {
        const u32 count = in[at] >> spv::WordCountShift;
        if (!count || at + count > in.size()) return fail("truncated instruction stream");
        insts.push_back({at, count, static_cast<spv::Op>(in[at] & spv::OpCodeMask)});
        at += count;
    }
    u32 bound = in[3];
    const u32 version = in[1];
    const auto fresh = [&] { return bound++; };
    u32 t_uint = 0, push_var = 0, push_struct = 0, push_struct_members = 0, view_index = 0;
    std::unordered_map<u32, u32> pointer_pointee;
    for (const auto& inst : insts) {
        const u32* x = &in[inst.at];
        if (inst.op == spv::OpTypeInt && x[2] == 32 && x[3] == 0 && !t_uint) t_uint = x[1];
        if (inst.op == spv::OpTypePointer && x[2] == spv::StorageClassPushConstant) pointer_pointee[x[1]] = x[3];
        if (inst.op == spv::OpVariable && x[3] == spv::StorageClassPushConstant) {
            push_var = x[2];
            push_struct = pointer_pointee[x[1]];
        }
        if (inst.op == spv::OpDecorate && x[2] == spv::DecorationBuiltIn && x[3] == spv::BuiltInViewIndex) {
            view_index = x[1];
        }
    }
    if (!view_index) {
        result.words.assign(in.begin(), in.end());
        return result;
    }
    if (push_struct) {
        for (const auto& inst : insts) {
            if (inst.op == spv::OpTypeStruct && in[inst.at + 1] == push_struct) push_struct_members = inst.count - 2;
        }
    }
    std::vector<u32> early_types, late_decls, annotations;
    if (!t_uint) {
        t_uint = fresh();
        put(early_types, spv::OpTypeInt, {t_uint, 32, 0});
    }
    const bool new_block = !push_struct;
    const u32 member = new_block ? 0 : push_struct_members;
    if (new_block) {
        push_struct = fresh();
        const u32 pointer = fresh();
        push_var = fresh();
        put(late_decls, spv::OpTypeStruct, {push_struct, t_uint});
        put(late_decls, spv::OpTypePointer, {pointer, spv::StorageClassPushConstant, push_struct});
        put(late_decls, spv::OpVariable, {pointer, push_var, spv::StorageClassPushConstant});
        put(annotations, spv::OpDecorate, {push_struct, spv::DecorationBlock});
    }
    annotations.push_back((5u << spv::WordCountShift) | spv::OpMemberDecorate);
    annotations.insert(annotations.end(), {push_struct, member, spv::DecorationOffset, offset});
    const u32 member_ptr = fresh(), member_index = fresh();
    put(late_decls, spv::OpTypePointer, {member_ptr, spv::StorageClassPushConstant, t_uint});
    put(late_decls, spv::OpConstant, {t_uint, member_index, member});
    std::vector<u32> out(in.begin(), in.begin() + 5);
    bool early_done = false, late_done = false, annotations_done = false;
    for (const auto& inst : insts) {
        const u32* x = &in[inst.at];
        if (!annotations_done && !is_preamble_or_debug(inst.op) && !is_annotation(inst.op)) {
            out.insert(out.end(), annotations.begin(), annotations.end());
            annotations_done = true;
        }
        if (!early_done && inst.op >= spv::OpTypeVoid && inst.op <= spv::OpTypeForwardPointer) {
            out.insert(out.end(), early_types.begin(), early_types.end());
            early_done = true;
        }
        if (!late_done && inst.op == spv::OpFunction) {
            if (!early_done) {
                out.insert(out.end(), early_types.begin(), early_types.end());
                early_done = true;
            }
            out.insert(out.end(), late_decls.begin(), late_decls.end());
            late_done = true;
        }
        if (inst.op == spv::OpEntryPoint && new_block && version >= 0x00010400u) {
            out.push_back(((inst.count + 1) << spv::WordCountShift) | spv::OpEntryPoint);
            out.insert(out.end(), x + 1, x + inst.count);
            out.push_back(push_var);
            continue;
        }
        if (inst.op == spv::OpTypeStruct && x[1] == push_struct && !new_block) {
            out.push_back(((inst.count + 1) << spv::WordCountShift) | spv::OpTypeStruct);
            out.insert(out.end(), x + 1, x + inst.count);
            out.push_back(t_uint);
            continue;
        }
        if (inst.op == spv::OpFunctionCall) {
            for (u32 w = 4; w < inst.count; ++w) {
                if (x[w] == view_index) return fail("ViewIndex passed to a function");
            }
        }
        if (inst.op == spv::OpLoad && x[3] == view_index) {
            const u32 pointer = fresh();
            put(out, spv::OpAccessChain, {member_ptr, pointer, push_var, member_index});
            if (x[1] == t_uint) {
                put(out, spv::OpLoad, {t_uint, x[2], pointer});
            } else {
                const u32 value = fresh();
                put(out, spv::OpLoad, {t_uint, value, pointer});
                put(out, spv::OpBitcast, {x[1], x[2], value});
            }
            continue;
        }
        out.insert(out.end(), x, x + inst.count);
    }
    if (!late_done) return fail("module has no function");
    out[3] = bound;
    result.words = std::move(out);
    return result;
}

namespace {

DispatchBaseResult complete_blend_sources(std::span<const u32> in,
                                         bool d3d_locations) {
    DispatchBaseResult result;
    const auto fail = [&](const char* why) {
        result.words.clear();
        result.failure = why;
        return result;
    };
    if (in.size() < 5 || in[0] != spv::MagicNumber) return fail("not a SPIR-V module");
    std::vector<Inst> insts;
    for (usize at = 5; at < in.size();) {
        const u32 count = in[at] >> spv::WordCountShift;
        if (!count || at + count > in.size()) return fail("truncated instruction stream");
        insts.push_back({at, count, static_cast<spv::Op>(in[at] & spv::OpCodeMask)});
        at += count;
    }
    std::unordered_map<u32, u32> output_pointer_pointee;  // OpTypePointer Output -> pointee
    std::unordered_map<u32, u32> output_variable_type;    // Output OpVariable -> pointer type
    std::unordered_map<u32, u32> location, index;
    for (const auto& inst : insts) {
        const u32* x = &in[inst.at];
        if (inst.op == spv::OpTypePointer && inst.count >= 4 && x[2] == spv::StorageClassOutput) {
            output_pointer_pointee[x[1]] = x[3];
        }
        if (inst.op == spv::OpVariable && inst.count >= 4 && x[3] == spv::StorageClassOutput) {
            output_variable_type[x[2]] = x[1];
        }
        if (inst.op == spv::OpDecorate && inst.count >= 4) {
            if (x[2] == spv::DecorationLocation) location[x[1]] = x[3];
            if (x[2] == spv::DecorationIndex) index[x[1]] = x[3];
        }
    }
    std::array<u32, 2> source_types{};
    std::unordered_set<u32> move_to_second_index;
    for (const auto& [variable, pointer] : output_variable_type) {
        const auto at = location.find(variable);
        if (at == location.end() || at->second > (d3d_locations ? 1u : 0u)) continue;
        const auto idx = index.find(variable);
        const u32 source = d3d_locations ? at->second :
                           idx == index.end() ? 0u : idx->second;
        if (source >= source_types.size()) continue;
        source_types[source] = pointer;
        if (d3d_locations && source == 1) {
            move_to_second_index.insert(variable);
        }
    }
    if (!d3d_locations && source_types[1] != 0) {
        result.words.assign(in.begin(), in.end());
        return result;
    }
    u32 bound = in[3];
    std::vector<u32> declarations, annotations;
    for (const u32 variable : move_to_second_index) {
        put(annotations, spv::OpDecorate, {variable, spv::DecorationIndex, 1});
    }
    std::vector<u32> added;
    if (source_types[0] == 0 || source_types[1] == 0) {
        u32 pointer = source_types[0] != 0 ? source_types[0] : source_types[1];
        u32 value_type = 0;
        if (pointer != 0) {
            const auto pointee = output_pointer_pointee.find(pointer);
            if (pointee == output_pointer_pointee.end()) {
                return fail("blend source has no Output pointer type");
            }
            value_type = pointee->second;
        } else {
            if (!d3d_locations) return fail("dual-source blending with no Location 0 fragment output");
            // D3D12 also accepts a shader with neither output. Metal needs
            // both declarations, so use a float4 for each undefined value.
            u32 float_type = 0;
            for (const auto& inst : insts) {
                const u32* x = &in[inst.at];
                if (inst.op == spv::OpTypeFloat && inst.count == 3 && x[2] == 32) {
                    float_type = x[1];
                } else if (inst.op == spv::OpTypeVector && inst.count == 4 &&
                           float_type != 0 && x[2] == float_type && x[3] == 4) {
                    value_type = x[1];
                }
            }
            if (float_type == 0) {
                float_type = bound++;
                put(declarations, spv::OpTypeFloat, {float_type, 32});
            }
            if (value_type == 0) {
                value_type = bound++;
                put(declarations, spv::OpTypeVector, {value_type, float_type, 4});
            }
            for (const auto& [candidate, pointee] : output_pointer_pointee) {
                if (pointee == value_type) pointer = candidate;
            }
            if (pointer == 0) {
                pointer = bound++;
                put(declarations, spv::OpTypePointer,
                    {pointer, spv::StorageClassOutput, value_type});
            }
        }
        const u32 zero = bound++;
        put(declarations, spv::OpConstantNull, {value_type, zero});
        for (u32 source = 0; source < source_types.size(); ++source) {
            if (source_types[source] != 0) continue;
            const u32 variable = bound++;
            added.push_back(variable);
            put(declarations, spv::OpVariable,
                {pointer, variable, spv::StorageClassOutput, zero});
            put(annotations, spv::OpDecorate, {variable, spv::DecorationLocation, 0});
            put(annotations, spv::OpDecorate, {variable, spv::DecorationIndex, source});
        }
    }

    std::vector<u32> out(in.begin(), in.begin() + 5);
    bool declared = false, annotated = false;
    for (const auto& inst : insts) {
        const u32* x = &in[inst.at];
        if (!annotated && !is_preamble_or_debug(inst.op) && !is_annotation(inst.op)) {
            out.insert(out.end(), annotations.begin(), annotations.end());
            annotated = true;
        }
        if (!declared && inst.op == spv::OpFunction) {
            out.insert(out.end(), declarations.begin(), declarations.end());
            declared = true;
        }
        if (!added.empty() && inst.op == spv::OpEntryPoint &&
            x[1] == spv::ExecutionModelFragment) {
            // Every SPIR-V version lists Output variables in the interface.
            const u32 count = inst.count + static_cast<u32>(added.size());
            out.push_back((count << spv::WordCountShift) | spv::OpEntryPoint);
            out.insert(out.end(), x + 1, x + inst.count);
            out.insert(out.end(), added.begin(), added.end());
            continue;
        }
        if (inst.op == spv::OpDecorate && inst.count >= 4 &&
            x[2] == spv::DecorationLocation && move_to_second_index.contains(x[1])) {
            out.insert(out.end(), x, x + inst.count);
            out[out.size() - inst.count + 3] = 0;
            continue;
        }
        out.insert(out.end(), x, x + inst.count);
    }
    if (!declared) return fail("module has no function");
    out[3] = bound;
    result.words = std::move(out);
    return result;
}

} // namespace

DispatchBaseResult apply_second_blend_source(std::span<const u32> in) {
    return complete_blend_sources(in, false);
}

DispatchBaseResult apply_d3d_blend_sources(std::span<const u32> in) {
    return complete_blend_sources(in, true);
}

namespace {

/// The module facts the cull-distance passes need.
struct Module {
    std::vector<Inst> insts;
    std::unordered_map<u32, u32> int_value;               // OpConstant of an integer type
    std::unordered_set<u32> int_types, float32_types;
    std::unordered_map<u32, std::pair<u32, u32>> pointer;  // id -> {storage, pointee}
    std::unordered_map<u32, std::pair<u32, u32>> array;    // id -> {element, length id}
    std::unordered_map<u32, std::vector<u32>> structs;
    std::unordered_map<u32, std::pair<u32, u32>> vector;   // id -> {component, count}
    std::unordered_map<u32, std::pair<u32, u32>> matrix;   // id -> {column, count}
    std::unordered_map<u32, u32> width;                    // scalar type -> bits
    std::unordered_map<u32, u32> variable_type;            // global OpVariable -> pointer type
    std::unordered_map<u32, u32> location;
    std::unordered_map<u32, std::unordered_map<u32, u32>> member_location;
    u32 t_bool = 0, t_uint = 0, t_float = 0;
    std::string failure;
};

bool parse(std::span<const u32> in, Module& m) {
    if (in.size() < 5 || in[0] != spv::MagicNumber) {
        m.failure = "not a SPIR-V module";
        return false;
    }
    for (usize at = 5; at < in.size();) {
        const u32 count = in[at] >> spv::WordCountShift;
        if (!count || at + count > in.size()) {
            m.failure = "truncated instruction stream";
            return false;
        }
        m.insts.push_back({at, count, static_cast<spv::Op>(in[at] & spv::OpCodeMask)});
        at += count;
    }
    bool in_function = false;
    for (const auto& inst : m.insts) {
        const u32* x = &in[inst.at];
        switch (inst.op) {
        case spv::OpFunction: in_function = true; break;
        case spv::OpFunctionEnd: in_function = false; break;
        case spv::OpTypeBool: if (!m.t_bool) m.t_bool = x[1]; break;
        case spv::OpTypeInt:
            m.int_types.insert(x[1]);
            m.width[x[1]] = x[2];
            if (x[2] == 32 && x[3] == 0 && !m.t_uint) m.t_uint = x[1];
            break;
        case spv::OpTypeFloat:
            m.width[x[1]] = x[2];
            if (x[2] == 32) {
                m.float32_types.insert(x[1]);
                if (!m.t_float) m.t_float = x[1];
            }
            break;
        case spv::OpTypeVector: m.vector[x[1]] = {x[2], x[3]}; break;
        case spv::OpTypeMatrix: m.matrix[x[1]] = {x[2], x[3]}; break;
        case spv::OpTypeArray: m.array[x[1]] = {x[2], x[3]}; break;
        case spv::OpTypeStruct: m.structs[x[1]].assign(x + 2, x + inst.count); break;
        case spv::OpTypePointer: m.pointer[x[1]] = {x[2], x[3]}; break;
        case spv::OpConstant:
            if (m.int_types.count(x[1])) m.int_value[x[2]] = x[3];
            break;
        case spv::OpVariable:
            if (!in_function) m.variable_type[x[2]] = x[1];
            break;
        case spv::OpDecorate:
            if (inst.count >= 4 && x[2] == spv::DecorationLocation) m.location[x[1]] = x[3];
            break;
        case spv::OpMemberDecorate:
            if (inst.count >= 5 && x[3] == spv::DecorationLocation) m.member_location[x[1]][x[2]] = x[4];
            break;
        default: break;
        }
    }
    return true;
}

/// Interface Locations a type occupies (Vulkan spec "Location Assignment").
u32 location_slots(const Module& m, u32 type) {
    if (const auto a = m.array.find(type); a != m.array.end()) {
        const auto length = m.int_value.find(a->second.second);
        return (length == m.int_value.end() ? 1u : length->second) * location_slots(m, a->second.first);
    }
    if (const auto x = m.matrix.find(type); x != m.matrix.end()) return x->second.second * location_slots(m, x->second.first);
    if (const auto s = m.structs.find(type); s != m.structs.end()) {
        u32 total = 0;
        for (const u32 member : s->second) total += location_slots(m, member);
        return total;
    }
    if (const auto v = m.vector.find(type); v != m.vector.end()) {
        const auto w = m.width.find(v->second.first);
        return w != m.width.end() && w->second == 64 && v->second.second > 2 ? 2u : 1u;
    }
    return 1;
}

u32 location_end(const Module& m, u32 storage) {
    u32 end = 0;
    for (const auto& [variable, pointer_type] : m.variable_type) {
        const auto p = m.pointer.find(pointer_type);
        if (p == m.pointer.end() || p->second.first != storage) continue;
        if (const auto l = m.location.find(variable); l != m.location.end()) {
            end = std::max(end, l->second + location_slots(m, p->second.second));
        }
        const auto s = m.structs.find(p->second.second);
        const auto ml = m.member_location.find(p->second.second);
        if (s != m.structs.end() && ml != m.member_location.end()) {
            for (const auto& [member, loc] : ml->second) {
                if (member < s->second.size()) end = std::max(end, loc + location_slots(m, s->second[member]));
            }
        }
    }
    return end;
}

struct CullTarget {
    u32 variable = 0;      // the Output variable (block or array)
    u32 block = 0;         // the gl_PerVertex struct, when the distances are a member
    u32 member = 0;
    u32 array_type = 0;
    u32 count = 0;
};

bool find_cull(std::span<const u32> in, const Module& m, CullTarget& t) {
    u32 standalone = 0;
    // A tessellation evaluation shader may have an input block of them too.
    std::unordered_map<u32, u32> blocks;
    for (const auto& inst : m.insts) {
        const u32* x = &in[inst.at];
        if (inst.op == spv::OpMemberDecorate && inst.count >= 5 && x[3] == spv::DecorationBuiltIn &&
            x[4] == spv::BuiltInCullDistance) {
            blocks[x[1]] = x[2];
        }
        if (inst.op == spv::OpDecorate && inst.count >= 4 && x[2] == spv::DecorationBuiltIn &&
            x[3] == spv::BuiltInCullDistance) {
            standalone = x[1];
        }
    }
    for (const auto& [variable, pointer_type] : m.variable_type) {
        const auto p = m.pointer.find(pointer_type);
        if (p == m.pointer.end() || p->second.first != spv::StorageClassOutput) continue;
        if (const auto block = blocks.find(p->second.second); block != blocks.end()) {
            t.variable = variable;
            t.block = block->first;
            t.member = block->second;
            t.array_type = m.structs.at(t.block).at(t.member);
        } else if (variable == standalone) {
            t.variable = variable;
            t.array_type = p->second.second;
        }
    }
    if (!t.variable) return false;
    // glslang declares CullDistance in every implicit gl_PerVertex block;
    // only a shader that reaches the distances writes any.
    bool used = false;
    for (const auto& inst : m.insts) {
        const u32* x = &in[inst.at];
        if (inst.op == spv::OpAccessChain || inst.op == spv::OpInBoundsAccessChain) {
            if (x[3] != t.variable) continue;
            if (!t.block) used = true;
            else if (inst.count >= 5 && m.int_value.count(x[4]) && m.int_value.at(x[4]) == t.member) used = true;
        } else if (!t.block && (inst.op == spv::OpStore || inst.op == spv::OpCopyMemory) && x[1] == t.variable) {
            used = true;
        } else if (inst.op == spv::OpLoad || inst.op == spv::OpStore || inst.op == spv::OpCopyMemory) {
            // The whole block or array moved at once also reaches them.
            const u32 pointer = inst.op == spv::OpLoad ? x[3] : (inst.op == spv::OpStore ? x[1] : x[2]);
            if (pointer == t.variable) used = true;
        }
        if (used) break;
    }
    if (!used) return false;
    const auto a = m.array.find(t.array_type);
    if (a == m.array.end()) return false;
    const auto length = m.int_value.find(a->second.second);
    t.count = length == m.int_value.end() ? 0u : length->second;
    return t.count != 0;
}

/// A stage whose outputs the rasterizer takes.
bool positions_vertices(u32 model) {
    return model == spv::ExecutionModelVertex || model == spv::ExecutionModelTessellationEvaluation;
}

u32 float_bits(float value) {
    u32 bits;
    std::memcpy(&bits, &value, sizeof bits);
    return bits;
}

} // namespace

u32 cull_distance_count(std::span<const u32> words) {
    Module m;
    if (!parse(words, m)) return 0;
    CullTarget t;
    return find_cull(words, m, t) ? t.count : 0u;
}

u32 interface_location_end(std::span<const u32> words, bool outputs) {
    Module m;
    if (!parse(words, m)) return 0;
    return location_end(m, outputs ? spv::StorageClassOutput : spv::StorageClassInput);
}

DispatchBaseResult apply_cull_distance_vertex(std::span<const u32> in, u32 first_location) {
    DispatchBaseResult result;
    const auto fail = [&](std::string why) {
        result.words.clear();
        result.failure = std::move(why);
        return result;
    };
    Module m;
    if (!parse(in, m)) return fail(m.failure);
    CullTarget t;
    if (!find_cull(in, m, t)) {
        result.words.assign(in.begin(), in.end());
        return result;
    }
    const u32 element = m.array.at(t.array_type).first;
    if (!m.float32_types.count(element)) return fail("CullDistance is not an array of 32-bit floats");
    if (t.block && t.member + 1 != m.structs.at(t.block).size()) {
        return fail("CullDistance is not the last member of its output block");
    }
    u32 entry_function = 0;
    for (const auto& inst : m.insts) {
        if (inst.op == spv::OpEntryPoint && positions_vertices(in[inst.at + 1])) entry_function = in[inst.at + 2];
    }
    if (!entry_function) return fail("no vertex entry point");

    u32 bound = in[3];
    const u32 version = in[1];
    const auto fresh = [&] { return bound++; };
    std::vector<u32> types, constants, globals, annotations;
    if (!m.t_bool) put(types, spv::OpTypeBool, {m.t_bool = fresh()});
    if (!m.t_uint) put(types, spv::OpTypeInt, {m.t_uint = fresh(), 32, 0});
    // Private and Output pointer types, reused when the module has them.
    std::unordered_map<u64, u32> pointers;
    for (const auto& [id, p] : m.pointer) pointers.emplace((u64{p.first} << 32) | p.second, id);
    const auto pointer_to = [&](u32 storage, u32 pointee) {
        const u64 key = (u64{storage} << 32) | pointee;
        if (const auto it = pointers.find(key); it != pointers.end()) return it->second;
        const u32 id = fresh();
        put(types, spv::OpTypePointer, {id, storage, pointee});
        pointers.emplace(key, id);
        return id;
    };
    const u32 private_array = pointer_to(spv::StorageClassPrivate, t.array_type);
    const u32 private_float = pointer_to(spv::StorageClassPrivate, element);
    const u32 output_float = pointer_to(spv::StorageClassOutput, element);
    const u32 zero = fresh(), one = fresh(), kept = fresh(), null_array = fresh();
    put(constants, spv::OpConstant, {element, zero, float_bits(0.0f)});
    put(constants, spv::OpConstant, {element, one, float_bits(1.0f)});
    put(constants, spv::OpConstant, {element, kept, float_bits(-1.0e6f)});
    put(constants, spv::OpConstantNull, {t.array_type, null_array});
    std::vector<u32> index(t.count), flag(t.count);
    for (u32 i = 0; i < t.count; ++i) {
        index[i] = fresh();
        put(constants, spv::OpConstant, {m.t_uint, index[i], i});
    }
    const u32 distances = fresh();
    put(globals, spv::OpVariable, {private_array, distances, spv::StorageClassPrivate, null_array});
    for (u32 i = 0; i < t.count; ++i) {
        flag[i] = fresh();
        put(globals, spv::OpVariable, {output_float, flag[i], spv::StorageClassOutput});
        put(annotations, spv::OpDecorate, {flag[i], spv::DecorationLocation, first_location + i});
        put(annotations, spv::OpDecorate, {flag[i], spv::DecorationNoPerspective});
    }

    // Pointers into the distances: access chains rooted at them (directly or
    // through another such chain) now walk the Private array instead.
    std::unordered_set<u32> redirected;
    for (const auto& inst : m.insts) {
        const u32* x = &in[inst.at];
        if (inst.op != spv::OpAccessChain && inst.op != spv::OpInBoundsAccessChain) continue;
        const bool from_block = x[3] == t.variable && t.block && inst.count >= 5 &&
                                m.int_value.count(x[4]) && m.int_value.at(x[4]) == t.member;
        const bool from_array = x[3] == t.variable && !t.block;
        if (from_block || from_array || redirected.count(x[3])) {
            const auto p = m.pointer.find(x[1]);
            if (p == m.pointer.end()) return fail("access chain result is not a pointer type");
            (void)pointer_to(spv::StorageClassPrivate, p->second.second);
            redirected.insert(x[2]);
        }
    }

    std::vector<u32> out(in.begin(), in.begin() + 5);
    bool declared = false, annotated = false;
    u32 function = 0;
    for (const auto& inst : m.insts) {
        const u32* x = &in[inst.at];
        if (!annotated && !is_preamble_or_debug(inst.op) && !is_annotation(inst.op)) {
            out.insert(out.end(), annotations.begin(), annotations.end());
            annotated = true;
        }
        if (!declared && inst.op == spv::OpFunction) {
            out.insert(out.end(), types.begin(), types.end());
            out.insert(out.end(), constants.begin(), constants.end());
            out.insert(out.end(), globals.begin(), globals.end());
            declared = true;
        }
        switch (inst.op) {
        case spv::OpEntryPoint: {
            if (!positions_vertices(x[1])) break;
            // Interface ids follow the NUL-terminated name.
            u32 w = 3;
            while (w < inst.count && (x[w] >> 24) != 0) ++w;
            ++w;
            std::vector<u32> words(x + 1, x + std::min<usize>(w, inst.count));
            for (u32 i = w; i < inst.count; ++i) {
                if (!t.block && x[i] == t.variable) continue;
                words.push_back(x[i]);
            }
            for (const u32 id : flag) words.push_back(id);
            if (version >= 0x00010400u) words.push_back(distances);
            out.push_back((static_cast<u32>(words.size() + 1) << spv::WordCountShift) | spv::OpEntryPoint);
            out.insert(out.end(), words.begin(), words.end());
            continue;
        }
        case spv::OpName:
            if (!t.block && x[1] == t.variable) continue;
            break;
        case spv::OpMemberName:
            if (t.block && x[1] == t.block && x[2] == t.member) continue;
            break;
        case spv::OpDecorate:
            if (!t.block && x[1] == t.variable) continue;
            break;
        case spv::OpMemberDecorate:
            if (t.block && x[1] == t.block && x[2] == t.member) continue;
            break;
        case spv::OpTypeStruct:
            if (t.block && x[1] == t.block) {
                out.push_back(((inst.count - 1) << spv::WordCountShift) | spv::OpTypeStruct);
                out.insert(out.end(), x + 1, x + inst.count - 1);
                continue;
            }
            break;
        case spv::OpVariable:
            if (!t.block && x[2] == t.variable) continue;
            break;
        case spv::OpFunction: function = x[2]; break;
        case spv::OpAccessChain:
        case spv::OpInBoundsAccessChain:
            if (redirected.count(x[2])) {
                const u32 type = pointer_to(spv::StorageClassPrivate, m.pointer.at(x[1]).second);
                const bool root = x[3] == t.variable;
                const u32 first_index = root && t.block ? 5u : 4u;
                out.push_back(((inst.count - (first_index - 4)) << spv::WordCountShift) | inst.op);
                out.push_back(type);
                out.push_back(x[2]);
                out.push_back(root ? distances : x[3]);
                out.insert(out.end(), x + first_index, x + inst.count);
                continue;
            }
            break;
        case spv::OpLoad:
            if (x[3] == t.variable) {
                if (t.block) return fail("the whole output block is loaded");
                put(out, spv::OpLoad, {x[1], x[2], distances});
                continue;
            }
            break;
        case spv::OpStore:
            if (x[1] == t.variable) {
                if (t.block) return fail("the whole output block is stored");
                out.push_back(x[0]);
                out.push_back(distances);
                out.insert(out.end(), x + 2, x + inst.count);
                continue;
            }
            break;
        case spv::OpCopyMemory:
        case spv::OpCopyMemorySized:
        case spv::OpPtrAccessChain:
        case spv::OpCopyObject:
            for (u32 w = 1; w < inst.count; ++w) {
                if (x[w] == t.variable || redirected.count(x[w])) return fail("cull distances copied as a pointer");
            }
            break;
        case spv::OpFunctionCall:
            for (u32 w = 4; w < inst.count; ++w) {
                if (x[w] == t.variable || redirected.count(x[w])) return fail("cull distances passed to a function");
            }
            break;
        case spv::OpReturn:
            if (function == entry_function) {
                for (u32 i = 0; i < t.count; ++i) {
                    const u32 at = fresh(), value = fresh(), negative = fresh(), selected = fresh();
                    put(out, spv::OpAccessChain, {private_float, at, distances, index[i]});
                    put(out, spv::OpLoad, {element, value, at});
                    put(out, spv::OpFOrdLessThan, {m.t_bool, negative, value, zero});
                    put(out, spv::OpSelect, {element, selected, negative, one, kept});
                    put(out, spv::OpStore, {flag[i], selected});
                }
            }
            break;
        default: break;
        }
        out.insert(out.end(), x, x + inst.count);
    }
    if (!declared) return fail("module has no function");
    out[3] = bound;
    result.words = std::move(out);
    return result;
}

DispatchBaseResult apply_cull_distance_fragment(std::span<const u32> in, u32 first_location, u32 count) {
    DispatchBaseResult result;
    const auto fail = [&](std::string why) {
        result.words.clear();
        result.failure = std::move(why);
        return result;
    };
    Module m;
    if (!parse(in, m)) return fail(m.failure);
    u32 entry_function = 0;
    for (const auto& inst : m.insts) {
        const u32* x = &in[inst.at];
        if (inst.op == spv::OpEntryPoint && x[1] == spv::ExecutionModelFragment) entry_function = x[2];
    }
    if (!entry_function) return fail("no fragment entry point");
    for (const auto& inst : m.insts) {
        const u32* x = &in[inst.at];
        // A discard after early fragment tests no longer undoes the depth
        // and stencil writes of a culled primitive.
        if (inst.op == spv::OpExecutionMode && x[1] == entry_function && x[2] == spv::ExecutionModeEarlyFragmentTests) {
            return fail("cull distances with early fragment tests");
        }
    }
    u32 bound = in[3];
    const u32 version = in[1];
    const auto fresh = [&] { return bound++; };
    std::vector<u32> types, globals, annotations;
    if (!m.t_bool) put(types, spv::OpTypeBool, {m.t_bool = fresh()});
    if (!m.t_float) put(types, spv::OpTypeFloat, {m.t_float = fresh(), 32});
    u32 input_float = 0;
    for (const auto& [id, p] : m.pointer) {
        if (p.first == spv::StorageClassInput && p.second == m.t_float) input_float = id;
    }
    if (!input_float) put(types, spv::OpTypePointer, {input_float = fresh(), spv::StorageClassInput, m.t_float});
    const u32 half = fresh();
    put(globals, spv::OpConstant, {m.t_float, half, float_bits(0.5f)});
    std::vector<u32> flag(count);
    for (u32 i = 0; i < count; ++i) {
        flag[i] = fresh();
        put(globals, spv::OpVariable, {input_float, flag[i], spv::StorageClassInput});
        put(annotations, spv::OpDecorate, {flag[i], spv::DecorationLocation, first_location + i});
        put(annotations, spv::OpDecorate, {flag[i], spv::DecorationNoPerspective});
    }

    std::vector<u32> out(in.begin(), in.begin() + 5);
    bool declared = false, annotated = false, in_entry = false, split = false;
    u32 entry_label = 0;
    for (usize n = 0; n < m.insts.size(); ++n) {
        const auto& inst = m.insts[n];
        const u32* x = &in[inst.at];
        if (!annotated && !is_preamble_or_debug(inst.op) && !is_annotation(inst.op)) {
            out.insert(out.end(), annotations.begin(), annotations.end());
            annotated = true;
        }
        if (!declared && inst.op == spv::OpFunction) {
            out.insert(out.end(), types.begin(), types.end());
            out.insert(out.end(), globals.begin(), globals.end());
            declared = true;
        }
        if (inst.op == spv::OpEntryPoint && x[1] == spv::ExecutionModelFragment) {
            out.push_back(((inst.count + count) << spv::WordCountShift) | spv::OpEntryPoint);
            out.insert(out.end(), x + 1, x + inst.count);
            out.insert(out.end(), flag.begin(), flag.end());
            continue;
        }
        if (inst.op == spv::OpFunction) in_entry = x[2] == entry_function;
        if (in_entry && !split && inst.op == spv::OpLabel) {
            // The entry block keeps its variables and gains the test; the
            // original label moves to the block that continues the shader, so
            // OpPhi references to it stay correct.
            entry_label = x[1];
            put(out, spv::OpLabel, {fresh()});
            usize next = n + 1;
            while (next < m.insts.size() &&
                   (m.insts[next].op == spv::OpVariable || m.insts[next].op == spv::OpLine ||
                    m.insts[next].op == spv::OpNoLine)) {
                const u32* y = &in[m.insts[next].at];
                out.insert(out.end(), y, y + m.insts[next].count);
                ++next;
            }
            u32 culled = 0;
            for (u32 i = 0; i < count; ++i) {
                const u32 value = fresh(), above = fresh();
                put(out, spv::OpLoad, {m.t_float, value, flag[i]});
                put(out, spv::OpFOrdGreaterThan, {m.t_bool, above, value, half});
                if (!culled) {
                    culled = above;
                } else {
                    const u32 either = fresh();
                    put(out, spv::OpLogicalOr, {m.t_bool, either, culled, above});
                    culled = either;
                }
            }
            const u32 discard = fresh();
            put(out, spv::OpSelectionMerge, {entry_label, spv::SelectionControlMaskNone});
            put(out, spv::OpBranchConditional, {culled, discard, entry_label});
            put(out, spv::OpLabel, {discard});
            if (version >= 0x00010600u) {
                put(out, spv::OpTerminateInvocation, {});
            } else {
                put(out, spv::OpKill, {});
            }
            put(out, spv::OpLabel, {entry_label});
            n = next - 1;
            split = true;
            continue;
        }
        out.insert(out.end(), x, x + inst.count);
    }
    if (!split || count == 0) return fail("fragment entry function has no body");
    out[3] = bound;
    result.words = std::move(out);
    return result;
}

DispatchBaseResult apply_fragment_invocation_count(std::span<const u32> in, u32 descriptor_set) {
    DispatchBaseResult result;
    const auto fail = [&](std::string why) {
        result.words.clear();
        result.failure = std::move(why);
        return result;
    };
    Module m;
    if (!parse(in, m)) return fail(m.failure);
    u32 entry_function = 0;
    usize entry_inst = 0;
    for (usize n = 0; n < m.insts.size(); ++n) {
        const u32* x = &in[m.insts[n].at];
        if (m.insts[n].op == spv::OpEntryPoint && x[1] == spv::ExecutionModelFragment) {
            if (entry_function) return fail("more than one fragment entry point");
            entry_function = x[2];
            entry_inst = n;
        }
    }
    if (!entry_function) return fail("no fragment entry point");
    // Built-ins the shader already declares are read, not declared twice.
    u32 helper_var = 0, lane_var = 0;
    for (const auto& inst : m.insts) {
        const u32* x = &in[inst.at];
        if (inst.op != spv::OpDecorate || inst.count < 4 || x[2] != spv::DecorationBuiltIn) continue;
        if (!m.variable_type.count(x[1])) continue;
        if (x[3] == spv::BuiltInHelperInvocation) helper_var = x[1];
        if (x[3] == spv::BuiltInSubgroupLocalInvocationId) lane_var = x[1];
    }
    u32 bound = in[3];
    const u32 version = std::max<u32>(in[1], 0x00010300u);
    const auto fresh = [&] { return bound++; };
    std::vector<u32> capabilities, types, globals, annotations;
    put(capabilities, spv::OpCapability, {spv::CapabilityGroupNonUniform});
    put(capabilities, spv::OpCapability, {spv::CapabilityGroupNonUniformBallot});
    if (!m.t_bool) put(types, spv::OpTypeBool, {m.t_bool = fresh()});
    if (!m.t_uint) put(types, spv::OpTypeInt, {m.t_uint = fresh(), 32, 0});
    u32 uvec4 = 0;
    for (const auto& [id, v] : m.vector) {
        if (v.first == m.t_uint && v.second == 4) uvec4 = id;
    }
    if (!uvec4) put(types, spv::OpTypeVector, {uvec4 = fresh(), m.t_uint, 4});
    const u32 input_bool = fresh(), input_uint = fresh(), word_array = fresh(), record_struct = fresh();
    const u32 record_ptr = fresh(), word_ptr = fresh();
    put(types, spv::OpTypePointer, {input_bool, spv::StorageClassInput, m.t_bool});
    put(types, spv::OpTypePointer, {input_uint, spv::StorageClassInput, m.t_uint});
    put(types, spv::OpTypeRuntimeArray, {word_array, m.t_uint});
    put(types, spv::OpTypeStruct, {record_struct, word_array});
    put(types, spv::OpTypePointer, {record_ptr, spv::StorageClassStorageBuffer, record_struct});
    put(types, spv::OpTypePointer, {word_ptr, spv::StorageClassStorageBuffer, m.t_uint});
    put(annotations, spv::OpDecorate, {word_array, spv::DecorationArrayStride, 4});
    put(annotations, spv::OpDecorate, {record_struct, spv::DecorationBlock});
    put(annotations, spv::OpMemberDecorate, {record_struct, 0, spv::DecorationOffset, 0});
    const u32 c0 = fresh(), c1 = fresh(), c_subgroup = fresh();
    put(globals, spv::OpConstant, {m.t_uint, c0, 0});
    put(globals, spv::OpConstant, {m.t_uint, c1, 1});  // also Scope Device
    put(globals, spv::OpConstant, {m.t_uint, c_subgroup, spv::ScopeSubgroup});
    const u32 record = fresh();
    put(globals, spv::OpVariable, {record_ptr, record, spv::StorageClassStorageBuffer});
    put(annotations, spv::OpDecorate, {record, spv::DecorationDescriptorSet, descriptor_set});
    put(annotations, spv::OpDecorate, {record, spv::DecorationBinding, 0});
    if (!helper_var) {
        helper_var = fresh();
        put(globals, spv::OpVariable, {input_bool, helper_var, spv::StorageClassInput});
        put(annotations, spv::OpDecorate, {helper_var, spv::DecorationBuiltIn, spv::BuiltInHelperInvocation});
    }
    if (!lane_var) {
        lane_var = fresh();
        put(globals, spv::OpVariable, {input_uint, lane_var, spv::StorageClassInput});
        put(annotations, spv::OpDecorate, {lane_var, spv::DecorationBuiltIn, spv::BuiltInSubgroupLocalInvocationId});
    }

    // The entry point's interface: Input variables always, every global used
    // from SPIR-V 1.4 on.
    std::vector<u32> interface_add;
    {
        const auto& inst = m.insts[entry_inst];
        const u32* x = &in[inst.at];
        u32 at = 3;
        while (at < inst.count) {
            const u32 word = x[at++];
            if ((word & 0xFF000000u) == 0 || (word & 0x00FF0000u) == 0 || (word & 0x0000FF00u) == 0 ||
                (word & 0x000000FFu) == 0) break;
        }
        const std::unordered_set<u32> listed(x + std::min<u32>(at, inst.count), x + inst.count);
        for (const u32 id : {helper_var, lane_var}) {
            if (!listed.count(id)) interface_add.push_back(id);
        }
        if (version >= 0x00010400u && !listed.count(record)) interface_add.push_back(record);
    }

    std::vector<u32> out(in.begin(), in.begin() + 5);
    out[1] = version;
    out.insert(out.end(), capabilities.begin(), capabilities.end());
    bool declared = false, annotated = false, in_entry = false, split = false;
    for (usize n = 0; n < m.insts.size(); ++n) {
        const auto& inst = m.insts[n];
        const u32* x = &in[inst.at];
        if (!annotated && !is_preamble_or_debug(inst.op) && !is_annotation(inst.op)) {
            out.insert(out.end(), annotations.begin(), annotations.end());
            annotated = true;
        }
        if (!declared && inst.op == spv::OpFunction) {
            out.insert(out.end(), types.begin(), types.end());
            out.insert(out.end(), globals.begin(), globals.end());
            declared = true;
        }
        if (n == entry_inst) {
            out.push_back(((inst.count + static_cast<u32>(interface_add.size())) << spv::WordCountShift) |
                          spv::OpEntryPoint);
            out.insert(out.end(), x + 1, x + inst.count);
            out.insert(out.end(), interface_add.begin(), interface_add.end());
            continue;
        }
        if (inst.op == spv::OpFunction) in_entry = x[2] == entry_function;
        if (in_entry && !split && inst.op == spv::OpLabel) {
            // The entry block keeps its variables and gains the count; the
            // original label moves to the block that continues the shader, so
            // OpPhi references to it stay correct.
            const u32 entry_label = x[1];
            put(out, spv::OpLabel, {fresh()});
            usize next = n + 1;
            while (next < m.insts.size() &&
                   (m.insts[next].op == spv::OpVariable || m.insts[next].op == spv::OpLine ||
                    m.insts[next].op == spv::OpNoLine)) {
                const u32* y = &in[m.insts[next].at];
                out.insert(out.end(), y, y + m.insts[next].count);
                ++next;
            }
            const u32 helper = fresh(), real = fresh(), ballot = fresh(), count = fresh(), first = fresh();
            const u32 lane = fresh(), is_first = fresh(), adds = fresh(), add_block = fresh();
            put(out, spv::OpLoad, {m.t_bool, helper, helper_var});
            put(out, spv::OpLogicalNot, {m.t_bool, real, helper});
            put(out, spv::OpGroupNonUniformBallot, {uvec4, ballot, c_subgroup, real});
            put(out, spv::OpGroupNonUniformBallotBitCount,
                {m.t_uint, count, c_subgroup, spv::GroupOperationReduce, ballot});
            put(out, spv::OpGroupNonUniformBallotFindLSB, {m.t_uint, first, c_subgroup, ballot});
            put(out, spv::OpLoad, {m.t_uint, lane, lane_var});
            put(out, spv::OpIEqual, {m.t_bool, is_first, lane, first});
            put(out, spv::OpLogicalAnd, {m.t_bool, adds, real, is_first});
            put(out, spv::OpSelectionMerge, {entry_label, spv::SelectionControlMaskNone});
            put(out, spv::OpBranchConditional, {adds, add_block, entry_label});
            put(out, spv::OpLabel, {add_block});
            const u32 low = fresh(), old = fresh(), sum = fresh(), wrapped = fresh(), carry_block = fresh();
            const u32 carried = fresh(), high = fresh(), ignored = fresh();
            put(out, spv::OpAccessChain, {word_ptr, low, record, c0, c0});
            put(out, spv::OpAtomicIAdd, {m.t_uint, old, low, c1, c0, count});
            put(out, spv::OpIAdd, {m.t_uint, sum, old, count});
            put(out, spv::OpULessThan, {m.t_bool, wrapped, sum, old});
            put(out, spv::OpSelectionMerge, {carried, spv::SelectionControlMaskNone});
            put(out, spv::OpBranchConditional, {wrapped, carry_block, carried});
            put(out, spv::OpLabel, {carry_block});
            put(out, spv::OpAccessChain, {word_ptr, high, record, c0, c1});
            put(out, spv::OpAtomicIAdd, {m.t_uint, ignored, high, c1, c0, c1});
            put(out, spv::OpBranch, {carried});
            put(out, spv::OpLabel, {carried});
            put(out, spv::OpBranch, {entry_label});
            put(out, spv::OpLabel, {entry_label});
            n = next - 1;
            split = true;
            continue;
        }
        out.insert(out.end(), x, x + inst.count);
    }
    if (!split) return fail("fragment entry function has no body");
    out[3] = bound;
    result.words = std::move(out);
    return result;
}

} // namespace vitreo::graphics
