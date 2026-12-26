// SPDX-License-Identifier: LGPL-2.1-only
#include "graphics/shaders/spirv_depth_bounds.hpp"

#define SPV_ENABLE_UTILITY_CODE
#include <spirv.hpp>

#include <cstring>
#include <initializer_list>
#include <map>
#include <unordered_map>

/// @file spirv_depth_bounds.cpp
/// @brief apply_depth_bounds_fragment (spirv_depth_bounds.hpp), SPIR-V
///        1.0-1.6. A new entry function runs the test, then calls the old
///        one, so the shader's own blocks are untouched; the old entry's
///        execution modes move to the new one.

namespace vitreo::graphics {
namespace {

u32 string_words(const u32* w, u32 max_words) {
    for (u32 i = 0; i < max_words; ++i) {
        const u32 v = w[i];
        if ((v & 0xFF) == 0 || ((v >> 8) & 0xFF) == 0 || ((v >> 16) & 0xFF) == 0 || ((v >> 24) & 0xFF) == 0) {
            return i + 1;
        }
    }
    return max_words;
}

class Bounder {
public:
    Bounder(std::span<const u32> words, std::string_view entry, u32 set, u32 samples)
        : m_in(words), m_entry(entry), m_set(set), m_samples(samples) {}

    DepthBoundsResult run() {
        if (m_in.size() < 5 || m_in[0] != spv::MagicNumber) return fail("not a SPIR-V module");
        if (m_samples == 0 || m_samples > 32) return fail("a sample count outside 1-32");
        m_version = m_in[1];
        m_bound = m_in[3];
        struct Inst {
            usize at;
            u32 count;
            spv::Op op;
        };
        std::vector<Inst> insts;
        for (usize at = 5; at < m_in.size();) {
            const u32 count = m_in[at] >> spv::WordCountShift;
            if (!count || at + count > m_in.size()) return fail("truncated instruction stream");
            insts.push_back({at, count, static_cast<spv::Op>(m_in[at] & spv::OpCodeMask)});
            at += count;
        }
        usize entry_index = ~usize{0}, first_function = ~usize{0};
        for (usize i = 0; i < insts.size(); ++i) {
            const u32* x = &m_in[insts[i].at];
            const u32 count = insts[i].count;
            switch (insts[i].op) {
            case spv::OpEntryPoint: {
                const char* name = reinterpret_cast<const char*>(x + 3);
                if (x[1] == spv::ExecutionModelFragment &&
                    std::string_view(name, strnlen(name, (count - 3) * 4)) == m_entry) {
                    entry_index = i;
                    m_old_entry = x[2];
                    const u32 n = string_words(x + 3, count - 3);
                    m_interface.assign(x + 3 + n, x + count);
                }
                break;
            }
            case spv::OpDecorate:
                if (count >= 4 && x[2] == spv::DecorationBuiltIn) m_builtin[x[1]] = x[3];
                break;
            case spv::OpFunction:
                if (first_function == ~usize{0}) first_function = i;
                if (x[2] == m_old_entry) m_void = x[1], m_void_fn = x[4];
                break;
            default:
                break;
            }
            if (insts[i].op >= spv::OpTypeVoid && insts[i].op <= spv::OpTypeForwardPointer && count >= 2 &&
                insts[i].op != spv::OpTypeStruct && insts[i].op != spv::OpTypeArray &&
                insts[i].op != spv::OpTypeRuntimeArray && insts[i].op != spv::OpTypeForwardPointer) {
                m_type_index[key_of(insts[i].op, std::vector<u32>(x + 2, x + count))] = x[1];
            }
            if (insts[i].op == spv::OpTypeArray && count >= 4) m_array_types[x[1]] = {x[2], x[3]};
            if (insts[i].op == spv::OpTypePointer && count >= 4) m_pointee[x[1]] = x[3];
            if (insts[i].op == spv::OpVariable && count >= 4) m_var_type[x[2]] = x[1], m_storage[x[2]] = x[3];
        }
        if (entry_index == ~usize{0} || first_function == ~usize{0} || !m_void_fn) {
            return fail("no fragment entry point of that name");
        }
        // Built-ins the entry point already has.
        for (const u32 var : m_interface) {
            const auto b = m_builtin.find(var);
            if (b == m_builtin.end() || !m_storage.contains(var)) continue;
            if (b->second == spv::BuiltInFragCoord && m_storage[var] == spv::StorageClassInput) m_frag_coord = var;
            if (b->second == spv::BuiltInLayer && m_storage[var] == spv::StorageClassInput) m_layer = var;
            if (b->second == spv::BuiltInSampleMask && m_storage[var] == spv::StorageClassOutput) m_sample_mask = var;
        }
        build();

        std::vector<u32> out(m_in.begin(), m_in.begin() + 5);
        bool annotations = false, decls = false, modes = false;
        for (usize i = 0; i < insts.size(); ++i) {
            const auto& inst = insts[i];
            const u32* x = &m_in[inst.at];
            const bool preamble = inst.op == spv::OpCapability || inst.op == spv::OpExtension ||
                                  inst.op == spv::OpExtInstImport || inst.op == spv::OpMemoryModel ||
                                  inst.op == spv::OpEntryPoint || inst.op == spv::OpExecutionMode ||
                                  inst.op == spv::OpExecutionModeId;
            const bool debug = inst.op == spv::OpString || inst.op == spv::OpSourceExtension ||
                               inst.op == spv::OpSource || inst.op == spv::OpSourceContinued ||
                               inst.op == spv::OpName || inst.op == spv::OpMemberName ||
                               inst.op == spv::OpModuleProcessed || inst.op == spv::OpNop;
            const bool annotation = inst.op == spv::OpDecorate || inst.op == spv::OpMemberDecorate ||
                                    inst.op == spv::OpDecorationGroup || inst.op == spv::OpGroupDecorate ||
                                    inst.op == spv::OpGroupMemberDecorate || inst.op == spv::OpDecorateId ||
                                    inst.op == spv::OpDecorateString || inst.op == spv::OpMemberDecorateString;
            if (!modes && !preamble) modes = true;
            if (!annotations && !preamble && !debug && !annotation) {
                out.insert(out.end(), m_annotations.begin(), m_annotations.end());
                annotations = true;
            }
            if (i == first_function && !decls) {
                out.insert(out.end(), m_decls.begin(), m_decls.end());
                decls = true;
            }
            if (i == entry_index) {
                const u32 n = string_words(x + 3, inst.count - 3);
                std::vector<u32> entry{x[1], m_new_entry};
                entry.insert(entry.end(), x + 3, x + 3 + n);
                entry.insert(entry.end(), m_interface.begin(), m_interface.end());
                entry.insert(entry.end(), m_added_interface.begin(), m_added_interface.end());
                put_v(out, spv::OpEntryPoint, entry);
                continue;
            }
            // The old entry's execution modes are the new entry's.
            if ((inst.op == spv::OpExecutionMode || inst.op == spv::OpExecutionModeId) && x[1] == m_old_entry) {
                out.insert(out.end(), x, x + inst.count);
                out[out.size() - inst.count + 1] = m_new_entry;
                continue;
            }
            out.insert(out.end(), x, x + inst.count);
        }
        out.insert(out.end(), m_functions.begin(), m_functions.end());
        if (!annotations || !decls) return fail("module layout could not be extended");
        out[3] = m_bound;
        m_result.words = std::move(out);
        return std::move(m_result);
    }

private:
    DepthBoundsResult fail(std::string why) {
        m_result.words.clear();
        m_result.failure = std::move(why);
        return std::move(m_result);
    }

    static std::string key_of(spv::Op op, const std::vector<u32>& operands) {
        std::string key(reinterpret_cast<const char*>(&op), sizeof(op));
        key.append(reinterpret_cast<const char*>(operands.data()), operands.size() * sizeof(u32));
        return key;
    }
    static void put(std::vector<u32>& out, spv::Op op, std::initializer_list<u32> operands) {
        out.push_back((static_cast<u32>(operands.size() + 1) << spv::WordCountShift) | op);
        out.insert(out.end(), operands);
    }
    static void put_v(std::vector<u32>& out, spv::Op op, const std::vector<u32>& operands) {
        out.push_back((static_cast<u32>(operands.size() + 1) << spv::WordCountShift) | op);
        out.insert(out.end(), operands.begin(), operands.end());
    }
    u32 fresh() { return m_bound++; }
    u32 type(spv::Op op, std::vector<u32> operands) {
        const auto key = key_of(op, operands);
        if (const auto found = m_type_index.find(key); found != m_type_index.end()) return found->second;
        const u32 id = fresh();
        std::vector<u32> all{id};
        all.insert(all.end(), operands.begin(), operands.end());
        put_v(m_decls, op, all);
        m_type_index[key] = id;
        if (op == spv::OpTypePointer) m_pointee[id] = operands[1];
        return id;
    }
    u32 t_float() { return type(spv::OpTypeFloat, {32}); }
    u32 t_int() { return type(spv::OpTypeInt, {32, 1}); }
    u32 t_uint() { return type(spv::OpTypeInt, {32, 0}); }
    u32 t_bool() { return type(spv::OpTypeBool, {}); }
    u32 t_ptr(u32 storage, u32 pointee) { return type(spv::OpTypePointer, {storage, pointee}); }
    u32 constant(u32 ty, u32 bits) {
        const auto key = std::make_pair(ty, bits);
        if (const auto found = m_constants.find(key); found != m_constants.end()) return found->second;
        const u32 id = fresh();
        put(m_decls, spv::OpConstant, {ty, id, bits});
        m_constants[key] = id;
        return id;
    }
    u32 op1(spv::Op op, u32 ty, u32 a) {
        const u32 id = fresh();
        put(m_functions, op, {ty, id, a});
        return id;
    }
    u32 op2(spv::Op op, u32 ty, u32 a, u32 b) {
        const u32 id = fresh();
        put(m_functions, op, {ty, id, a, b});
        return id;
    }
    u32 variable(u32 pointee, u32 storage) {
        const u32 id = fresh();
        const u32 pointer = t_ptr(storage, pointee);
        put(m_decls, spv::OpVariable, {pointer, id, storage});
        m_var_type[id] = pointer;
        m_storage[id] = storage;
        // SPIR-V 1.4+ lists every global an entry point uses; earlier
        // versions only its inputs and outputs.
        if (m_version >= 0x00010400u || storage == spv::StorageClassInput || storage == spv::StorageClassOutput) {
            m_added_interface.push_back(id);
        }
        return id;
    }

    void build() {
        // Resources: the depth copy and the bounds.
        const u32 image = type(spv::OpTypeImage, {t_float(), spv::Dim2D, 1, 1, m_samples > 1 ? 1u : 0u, 1,
                                                  spv::ImageFormatUnknown});
        const u32 image_var = variable(image, spv::StorageClassUniformConstant);
        put(m_annotations, spv::OpDecorate, {image_var, spv::DecorationDescriptorSet, m_set});
        put(m_annotations, spv::OpDecorate, {image_var, spv::DecorationBinding, 0});
        const u32 bounds = fresh();
        put(m_decls, spv::OpTypeStruct, {bounds, t_float(), t_float()});
        put(m_annotations, spv::OpDecorate, {bounds, spv::DecorationBlock});
        put(m_annotations, spv::OpMemberDecorate, {bounds, 0, spv::DecorationOffset, 0});
        put(m_annotations, spv::OpMemberDecorate, {bounds, 1, spv::DecorationOffset, 4});
        const u32 bounds_var = variable(bounds, spv::StorageClassUniform);
        put(m_annotations, spv::OpDecorate, {bounds_var, spv::DecorationDescriptorSet, m_set});
        put(m_annotations, spv::OpDecorate, {bounds_var, spv::DecorationBinding, 1});
        // Built-ins: the fragment's position and layer.
        const u32 vec4 = type(spv::OpTypeVector, {t_float(), 4});
        if (!m_frag_coord) {
            m_frag_coord = variable(vec4, spv::StorageClassInput);
            put(m_annotations, spv::OpDecorate, {m_frag_coord, spv::DecorationBuiltIn, spv::BuiltInFragCoord});
        }
        if (!m_layer) {
            m_layer = variable(t_int(), spv::StorageClassInput);
            put(m_annotations, spv::OpDecorate, {m_layer, spv::DecorationBuiltIn, spv::BuiltInLayer});
            put(m_annotations, spv::OpDecorate, {m_layer, spv::DecorationFlat});
        }
        const bool own_mask = m_samples > 1 && !m_sample_mask;
        if (own_mask) {
            const u32 one = constant(t_uint(), 1);
            const u32 array = fresh();
            put(m_decls, spv::OpTypeArray, {array, t_int(), one});
            m_array_types[array] = {t_int(), one};
            m_sample_mask = variable(array, spv::StorageClassOutput);
            put(m_annotations, spv::OpDecorate, {m_sample_mask, spv::DecorationBuiltIn, spv::BuiltInSampleMask});
        }

        // The new entry function.
        m_new_entry = fresh();
        put(m_functions, spv::OpFunction, {m_void, m_new_entry, 0, m_void_fn});
        put(m_functions, spv::OpLabel, {fresh()});
        const u32 position = op1(spv::OpLoad, vec4, m_frag_coord);
        const auto component = [&](u32 vec, u32 index, u32 ty) {
            const u32 id = fresh();
            put(m_functions, spv::OpCompositeExtract, {ty, id, vec, index});
            return id;
        };
        // FragCoord is the sample-free pixel centre (x + 0.5, y + 0.5).
        const u32 x = op1(spv::OpConvertFToS, t_int(), component(position, 0, t_float()));
        const u32 y = op1(spv::OpConvertFToS, t_int(), component(position, 1, t_float()));
        const u32 layer_type = m_pointee.at(m_var_type.at(m_layer));
        u32 layer = op1(spv::OpLoad, layer_type, m_layer);
        if (layer_type != t_int()) layer = op1(spv::OpBitcast, t_int(), layer);
        const u32 ivec3 = type(spv::OpTypeVector, {t_int(), 3});
        const u32 coordinate = fresh();
        put(m_functions, spv::OpCompositeConstruct, {ivec3, coordinate, x, y, layer});
        const auto bound = [&](u32 member) {
            const u32 pointer = fresh();
            put(m_functions, spv::OpAccessChain,
                {t_ptr(spv::StorageClassUniform, t_float()), pointer, bounds_var, constant(t_int(), member)});
            return op1(spv::OpLoad, t_float(), pointer);
        };
        const u32 low = bound(0), high = bound(1);
        const u32 texture = op1(spv::OpLoad, image, image_var);
        u32 mask = constant(t_uint(), 0);
        for (u32 s = 0; s < m_samples; ++s) {
            const u32 texel = fresh();
            if (m_samples > 1) {
                put(m_functions, spv::OpImageFetch,
                    {vec4, texel, texture, coordinate, spv::ImageOperandsSampleMask, constant(t_int(), s)});
            } else {
                put(m_functions, spv::OpImageFetch, {vec4, texel, texture, coordinate});
            }
            const u32 depth = component(texel, 0, t_float());
            // Za in [minDepthBounds, maxDepthBounds] (inclusive; a NaN
            // compares false).
            const u32 inside = op2(spv::OpLogicalAnd, t_bool(), op2(spv::OpFOrdGreaterThanEqual, t_bool(), depth, low),
                                   op2(spv::OpFOrdLessThanEqual, t_bool(), depth, high));
            const u32 bit = fresh();
            put(m_functions, spv::OpSelect, {t_uint(), bit, inside, constant(t_uint(), 1u << s), constant(t_uint(), 0)});
            mask = op2(spv::OpBitwiseOr, t_uint(), mask, bit);
        }
        // Every sample failed: nothing of the fragment remains.
        const u32 none = op2(spv::OpIEqual, t_bool(), mask, constant(t_uint(), 0));
        const u32 kill = fresh(), go = fresh();
        put(m_functions, spv::OpSelectionMerge, {go, 0});
        put(m_functions, spv::OpBranchConditional, {none, kill, go});
        put(m_functions, spv::OpLabel, {kill});
        put(m_functions, spv::OpKill, {});
        put(m_functions, spv::OpLabel, {go});
        u32 mask_pointer = 0;
        if (m_samples > 1) {
            const u32 array = m_pointee.at(m_var_type.at(m_sample_mask));
            const u32 element = m_array_types.at(array).first;
            mask_pointer = fresh();
            put(m_functions, spv::OpAccessChain,
                {t_ptr(spv::StorageClassOutput, element), mask_pointer, m_sample_mask, constant(t_int(), 0)});
            if (own_mask) {
                put(m_functions, spv::OpStore,
                    {mask_pointer, element == t_uint() ? mask : op1(spv::OpBitcast, element, mask)});
            }
        }
        const u32 call = fresh();
        put(m_functions, spv::OpFunctionCall, {m_void, call, m_old_entry});
        if (m_samples > 1 && !own_mask) {
            // The shader's own SampleMask, ANDed with the bounds.
            const u32 element = m_array_types.at(m_pointee.at(m_var_type.at(m_sample_mask))).first;
            u32 written = op1(spv::OpLoad, element, mask_pointer);
            if (element != t_uint()) written = op1(spv::OpBitcast, t_uint(), written);
            const u32 combined = op2(spv::OpBitwiseAnd, t_uint(), written, mask);
            put(m_functions, spv::OpStore,
                {mask_pointer, element == t_uint() ? combined : op1(spv::OpBitcast, element, combined)});
        }
        put(m_functions, spv::OpReturn, {});
        put(m_functions, spv::OpFunctionEnd, {});
    }

    std::span<const u32> m_in;
    std::string_view m_entry;
    u32 m_set;
    u32 m_samples;
    u32 m_version{0};
    u32 m_bound{0};
    u32 m_old_entry{0}, m_new_entry{0};
    u32 m_void{0}, m_void_fn{0};
    u32 m_frag_coord{0}, m_layer{0}, m_sample_mask{0};
    std::vector<u32> m_interface, m_added_interface;
    std::unordered_map<u32, u32> m_builtin, m_pointee, m_var_type, m_storage;
    std::unordered_map<u32, std::pair<u32, u32>> m_array_types;
    std::unordered_map<std::string, u32> m_type_index;
    std::map<std::pair<u32, u32>, u32> m_constants;
    std::vector<u32> m_decls, m_annotations, m_functions;
    DepthBoundsResult m_result;
};

} // namespace

DepthBoundsResult apply_depth_bounds_fragment(std::span<const u32> words, std::string_view entry, u32 descriptor_set,
                                              u32 samples) {
    return Bounder(words, entry, descriptor_set, samples).run();
}

} // namespace vitreo::graphics
