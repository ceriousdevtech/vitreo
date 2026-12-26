// SPDX-License-Identifier: LGPL-2.1-only
#include "graphics/shaders/spirv_vertex_pull.hpp"

#define SPV_ENABLE_UTILITY_CODE
#include <spirv.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <map>
#include <optional>
#include <unordered_map>
#include <unordered_set>

/// @file spirv_vertex_pull.cpp
/// @brief Vertex pulling for Vulkan vertex shaders (SPIR-V 1.0-1.6).
///
/// Layout (SPIR-V spec 2.4): new debug-free declarations (types, constants,
/// buffer and built-in variables) go after every existing global, before the
/// first OpFunction; decorations go with the module's annotations; the decode
/// code goes at the start of the entry function's first block, after its
/// OpVariable instructions. A replaced Input becomes a Private variable: its
/// Location/Component decorations are removed and every access chain into it
/// takes the Private pointer type.

namespace vitreo::graphics {
namespace {

struct Inst {
    usize at;
    u32 count;
    spv::Op op;
};

u32 word_count_of_string(const u32* w, u32 max_words) {
    // A literal string occupies ceil((len + 1) / 4) words.
    for (u32 i = 0; i < max_words; ++i) {
        const u32 v = w[i];
        if ((v & 0xFF) == 0 || ((v >> 8) & 0xFF) == 0 || ((v >> 16) & 0xFF) == 0 || ((v >> 24) & 0xFF) == 0) {
            return i + 1;
        }
    }
    return max_words;
}

class Puller {
public:
    Puller(std::span<const u32> words, std::string_view entry, const VertexPullLayout& layout)
        : m_in(words), m_entry(entry), m_layout(layout) {}

    VertexPullResult run() {
        if (m_in.size() < 5 || m_in[0] != spv::MagicNumber) return fail("not a SPIR-V module");
        m_version = m_in[1];
        m_bound = m_in[3];
        for (usize at = 5; at < m_in.size();) {
            const u32 count = m_in[at] >> spv::WordCountShift;
            if (!count || at + count > m_in.size()) return fail("truncated instruction stream");
            m_insts.push_back({at, count, static_cast<spv::Op>(m_in[at] & spv::OpCodeMask)});
            at += count;
        }
        if (!scan()) return std::move(m_result);
        if (!plan()) return std::move(m_result);
        emit_module();
        return std::move(m_result);
    }

private:
    /// Records the failure; m_result keeps it (scan/plan callers discard
    /// the returned copy and run() returns m_result).
    VertexPullResult fail(std::string why) {
        m_result.words.clear();
        m_result.failure = std::move(why);
        return m_result;
    }

    const u32* w(const Inst& i) const { return &m_in[i.at]; }

    // ---- Module scan --------------------------------------------------------

    struct Type {
        spv::Op op{spv::OpNop};
        std::vector<u32> operands;  // Everything after the result id.
    };

    bool scan() {
        for (usize index = 0; index < m_insts.size(); ++index) {
            const auto& inst = m_insts[index];
            const u32* x = w(inst);
            switch (inst.op) {
            case spv::OpExtInstImport: {
                const char* name = reinterpret_cast<const char*>(x + 2);
                if (std::strncmp(name, "GLSL.std.450", (inst.count - 2) * 4) == 0) m_glsl = x[1];
                m_last_import = index;
                break;
            }
            case spv::OpMemoryModel: m_memory_model = index; break;
            case spv::OpEntryPoint: {
                const char* name = reinterpret_cast<const char*>(x + 3);
                if (x[1] == spv::ExecutionModelVertex && std::string_view(name) == m_entry) {
                    m_entry_index = index;
                    m_entry_function = x[2];
                }
                break;
            }
            case spv::OpDecorate:
                if (inst.count >= 3) {
                    m_decorations[x[1]].push_back(index);
                    if (x[2] == spv::DecorationBuiltIn && inst.count >= 4) m_builtin[x[1]] = x[3];
                    if (x[2] == spv::DecorationLocation && inst.count >= 4) m_location[x[1]] = x[3];
                    if (x[2] == spv::DecorationComponent && inst.count >= 4) m_component[x[1]] = x[3];
                }
                break;
            case spv::OpMemberDecorate:
                if (inst.count >= 5 && x[3] == spv::DecorationBuiltIn) {
                    m_member_builtin[{x[1], x[2]}] = x[4];
                }
                break;
            case spv::OpFunction:
                if (m_first_function == ~usize{0}) m_first_function = index;
                if (x[2] == m_entry_function) m_entry_function_index = index;
                break;
            default:
                break;
            }
            // Types.
            if (inst.op >= spv::OpTypeVoid && inst.op <= spv::OpTypeForwardPointer && inst.op != spv::OpTypeForwardPointer) {
                if (inst.count >= 2) {
                    Type t{inst.op, std::vector<u32>(x + 2, x + inst.count)};
                    m_types[x[1]] = t;
                    if (inst.op != spv::OpTypeStruct && inst.op != spv::OpTypeArray &&
                        inst.op != spv::OpTypeRuntimeArray) {
                        m_type_index[key_of(inst.op, t.operands)] = x[1];
                    }
                }
            }
            bool has_result = false, has_type = false;
            spv::HasResultAndType(inst.op, &has_result, &has_type);
            if (has_result && has_type && inst.count >= 3) m_result_type[x[2]] = x[1];
            if (inst.op == spv::OpVariable && inst.count >= 4) m_variable_storage[x[2]] = x[3];
            if (inst.op == spv::OpConstant && inst.count >= 4) m_constant_value[x[2]] = x[3];
        }
        if (m_entry_index == ~usize{0} || m_entry_function_index == ~usize{0} || m_memory_model == ~usize{0}) {
            fail("no vertex entry point of that name");
            return false;
        }
        return true;
    }

    static std::string key_of(spv::Op op, const std::vector<u32>& operands) {
        std::string key(reinterpret_cast<const char*>(&op), sizeof(op));
        key.append(reinterpret_cast<const char*>(operands.data()), operands.size() * sizeof(u32));
        return key;
    }

    // ---- Planning ------------------------------------------------------------

    struct Input {
        u32 variable;
        u32 pointee;
        u32 location;
        u32 component;    // The Component decoration (0 when absent).
        u32 private_pointer;
        u32 replacement;  // The new Private variable.
    };

    /// Component type and count of a vertex input type (scalar or vector).
    struct Shape {
        u32 scalar_type;
        u32 components;
        bool is_float;
        bool is_signed;
        u32 width;
    };
    std::optional<Shape> shape_of(u32 type) const {
        const auto found = m_types.find(type);
        if (found == m_types.end()) return std::nullopt;
        const Type& t = found->second;
        if (t.op == spv::OpTypeVector) {
            auto inner = shape_of(t.operands[0]);
            if (!inner) return std::nullopt;
            inner->components = t.operands[1];
            return inner;
        }
        if (t.op == spv::OpTypeFloat) return Shape{type, 1, true, true, t.operands[0]};
        if (t.op == spv::OpTypeInt) return Shape{type, 1, false, t.operands[1] != 0, t.operands[0]};
        return std::nullopt;
    }

    bool plan() {
        // The entry point's interface.
        const u32* e = w(m_insts[m_entry_index]);
        const u32 name_words = word_count_of_string(e + 3, m_insts[m_entry_index].count - 3);
        for (u32 i = 3 + name_words; i < m_insts[m_entry_index].count; ++i) m_interface.push_back(e[i]);
        for (const u32 id : m_interface) {
            const auto storage = m_variable_storage.find(id);
            if (storage == m_variable_storage.end() || storage->second != spv::StorageClassInput) continue;
            if (m_builtin.contains(id)) {
                if (m_builtin[id] == spv::BuiltInVertexIndex) m_vertex_index = id;
                if (m_builtin[id] == spv::BuiltInInstanceIndex) m_instance_index = id;
                continue;
            }
            const auto location = m_location.find(id);
            if (location == m_location.end()) {
                fail("vertex input without a location (interface block inputs are not vertex attributes)");
                return false;
            }
            const auto pointer = m_types.find(m_result_type[id]);
            if (pointer == m_types.end() || pointer->second.op != spv::OpTypePointer) return fail_bool("input type");
            const auto component = m_component.find(id);
            m_inputs.push_back({id, pointer->second.operands[1], location->second,
                                component == m_component.end() ? 0u : component->second, 0, 0});
        }
        for (auto& input : m_inputs) {
            u32 location = input.location;
            if (!check_input(input.pointee, location, input.component)) return false;
        }
        return true;
    }

    /// The length of an OpTypeArray (its length is an OpConstant id).
    std::optional<u32> array_length(const Type& t) const {
        if (t.operands.size() < 2) return std::nullopt;
        const auto length = m_constant_value.find(t.operands[1]);
        if (length == m_constant_value.end() || !length->second) return std::nullopt;
        return length->second;
    }

    /// Checks one vertex input of `type` from Location `location` (advanced
    /// past every Location it consumes) at Component `component` (spec
    /// "Vertex Input Description"): a 32-bit scalar or vector takes one
    /// Location at its Component; a 32-bit float matrix takes one Location
    /// per column (no Component decoration); an array takes consecutive
    /// Locations per element, all at the array's Component.
    bool check_input(u32 type, u32& location, u32 component) {
        const auto found = m_types.find(type);
        if (found == m_types.end()) return fail_bool("input type");
        const Type& t = found->second;
        if (t.op == spv::OpTypeArray) {
            const auto length = array_length(t);
            if (!length) return fail_bool("a vertex input array without a constant length");
            for (u32 e = 0; e < *length; ++e) {
                if (!check_input(t.operands[0], location, component)) return false;
            }
            return true;
        }
        if (t.op == spv::OpTypeMatrix) {
            if (component != 0) return fail_bool("a Component decoration on a matrix vertex input");
            const auto column = shape_of(t.operands[0]);
            if (!column || !column->is_float) return fail_bool("a vertex input matrix of a non-float type");
            for (u32 c = 0; c < t.operands[1]; ++c) {
                if (!check_input(t.operands[0], location, 0)) return false;
            }
            return true;
        }
        const auto shape = shape_of(type);
        if (!shape) return fail_bool("a vertex input of a struct or other non-numeric type");
        // 16- and 64-bit inputs need storageInputOutput16 / a 64-bit format,
        // neither of which this device reports.
        if (shape->width != 32) return fail_bool("a vertex input that is not 32-bit");
        if (component + shape->components > 4) return fail_bool("a vertex input's Component range passes w");
        const auto attribute = std::find_if(m_layout.attributes.begin(), m_layout.attributes.end(),
                                            [&](const auto& a) { return a.location == location; });
        // VUID-VkGraphicsPipelineCreateInfo-Input-07904: every Location an
        // input consumes has an attribute.
        if (attribute == m_layout.attributes.end()) return fail_bool("a vertex input location has no attribute");
        const auto kind = attribute->format.kind;
        const bool float_format = kind == VertexComponentKind::Unorm || kind == VertexComponentKind::Snorm ||
                                  kind == VertexComponentKind::Uscaled || kind == VertexComponentKind::Sscaled ||
                                  kind == VertexComponentKind::Float;
        // VUID-VkGraphicsPipelineCreateInfo-Input-08733: the numeric types
        // agree -- floating-point against floating-point, integer against
        // integer. An integer input whose OpTypeInt Signedness differs from
        // the format's (SPIR-V: Signedness 0 has "no signedness semantics")
        // reads the format's 32-bit value bit for bit, as drivers do.
        if (float_format != shape->is_float) {
            return fail_bool("a vertex input's component type does not match its attribute format");
        }
        const auto binding = std::find_if(m_layout.bindings.begin(), m_layout.bindings.end(),
                                          [&](const auto& b) { return b.binding == attribute->binding; });
        if (binding == m_layout.bindings.end()) return fail_bool("an attribute names an undescribed binding");
        auto& uses = m_result.used_bindings;
        auto use = std::ranges::find(uses, binding->binding, &VertexPullBindingUse::binding);
        if (use == uses.end()) use = uses.insert(use, {binding->binding, binding->stride, 0});
        if (m_layout.robust) use->extent = std::max(use->extent, attribute->offset + attribute->format.bytes());
        ++location;
        return true;
    }

    bool fail_bool(const char* why) {
        fail(why);
        return false;
    }

    // ---- Emission helpers ----------------------------------------------------

    u32 fresh() { return m_bound++; }

    void put(std::vector<u32>& out, spv::Op op, std::initializer_list<u32> operands) {
        out.push_back((static_cast<u32>(operands.size() + 1) << spv::WordCountShift) | op);
        out.insert(out.end(), operands);
    }

    u32 type(spv::Op op, std::vector<u32> operands) {
        const auto key = key_of(op, operands);
        if (const auto found = m_type_index.find(key); found != m_type_index.end()) return found->second;
        const u32 id = fresh();
        m_decls.push_back((static_cast<u32>(operands.size() + 2) << spv::WordCountShift) | op);
        m_decls.push_back(id);
        m_decls.insert(m_decls.end(), operands.begin(), operands.end());
        m_type_index[key] = id;
        m_types[id] = Type{op, operands};
        return id;
    }
    u32 t_uint() { return type(spv::OpTypeInt, {32, 0}); }
    u32 t_int() { return type(spv::OpTypeInt, {32, 1}); }
    u32 t_float() { return type(spv::OpTypeFloat, {32}); }
    u32 t_bool() { return type(spv::OpTypeBool, {}); }
    u32 t_vec(u32 scalar, u32 n) { return n == 1 ? scalar : type(spv::OpTypeVector, {scalar, n}); }
    u32 t_ptr(u32 storage, u32 pointee) { return type(spv::OpTypePointer, {storage, pointee}); }

    u32 constant(u32 ty, u32 bits) {
        const auto key = std::make_pair(ty, bits);
        if (const auto found = m_constants.find(key); found != m_constants.end()) return found->second;
        const u32 id = fresh();
        put(m_decls, spv::OpConstant, {ty, id, bits});
        m_constants[key] = id;
        return id;
    }
    u32 c_uint(u32 v) { return constant(t_uint(), v); }
    u32 c_float(float v) {
        u32 bits;
        std::memcpy(&bits, &v, 4);
        return constant(t_float(), bits);
    }

    u32 op2(spv::Op op, u32 ty, u32 a, u32 b) {
        const u32 id = fresh();
        put(m_code, op, {ty, id, a, b});
        return id;
    }
    u32 op1(spv::Op op, u32 ty, u32 a) {
        const u32 id = fresh();
        put(m_code, op, {ty, id, a});
        return id;
    }
    u32 select(u32 ty, u32 cond, u32 a, u32 b) {
        const u32 id = fresh();
        put(m_code, spv::OpSelect, {ty, id, cond, a, b});
        return id;
    }
    u32 glsl() {
        if (!m_glsl) {
            m_glsl = fresh();
            m_new_glsl = true;
        }
        return m_glsl;
    }
    u32 ext(u32 ty, u32 instruction, std::initializer_list<u32> args) {
        const u32 id = fresh();
        m_code.push_back((static_cast<u32>(5 + args.size()) << spv::WordCountShift) | spv::OpExtInst);
        m_code.insert(m_code.end(), {ty, id, glsl(), instruction});
        m_code.insert(m_code.end(), args);
        return id;
    }

    /// Bits [shift, shift + bits) of `word` as an unsigned value.
    u32 field(u32 word, u32 shift, u32 bits) {
        u32 value = shift ? op2(spv::OpShiftRightLogical, t_uint(), word, c_uint(shift)) : word;
        if (bits < 32) value = op2(spv::OpBitwiseAnd, t_uint(), value, c_uint((1u << bits) - 1u));
        return value;
    }
    /// A `bits`-wide two's complement field as a signed integer.
    u32 sign_extend(u32 value, u32 bits) {
        if (bits == 32) return op1(spv::OpBitcast, t_int(), value);
        const u32 shifted = op2(spv::OpShiftLeftLogical, t_uint(), value, c_uint(32 - bits));
        const u32 as_int = op1(spv::OpBitcast, t_int(), shifted);
        return op2(spv::OpShiftRightArithmetic, t_int(), as_int, c_uint(32 - bits));
    }

    /// Converts an unsigned raw field to the attribute's component value
    /// (float for normalized/scaled/float formats, uint or int otherwise).
    u32 convert(u32 raw, u32 bits, VertexComponentKind kind) {
        switch (kind) {
        case VertexComponentKind::Unorm: {
            const u32 f = op1(spv::OpConvertUToF, t_float(), raw);
            if (bits == 32) return op2(spv::OpFDiv, t_float(), f, c_float(static_cast<float>(0xFFFFFFFFu)));
            // The reciprocal keeps 0 and 1 exact for every width used here.
            return op2(spv::OpFMul, t_float(), f, c_float(1.0f / static_cast<float>((1u << bits) - 1u)));
        }
        case VertexComponentKind::Snorm: {
            const u32 f = op1(spv::OpConvertSToF, t_float(), sign_extend(raw, bits));
            const u32 scaled = op2(spv::OpFMul, t_float(), f, c_float(1.0f / static_cast<float>((1u << (bits - 1)) - 1u)));
            // The most negative value reads -1.0 (spec "Conversion from
            // Normalized Fixed-Point to Floating-Point").
            return ext(t_float(), 40 /* FMax */, {scaled, c_float(-1.0f)});
        }
        case VertexComponentKind::Uscaled: return op1(spv::OpConvertUToF, t_float(), raw);
        case VertexComponentKind::Sscaled: return op1(spv::OpConvertSToF, t_float(), sign_extend(raw, bits));
        case VertexComponentKind::Uint: return raw;
        case VertexComponentKind::Sint: return sign_extend(raw, bits);
        case VertexComponentKind::Float:
            if (bits == 32) return op1(spv::OpBitcast, t_float(), raw);
            // 16-bit float: UnpackHalf2x16 of the low half.
            return op2(spv::OpCompositeExtract, t_float(), ext(t_vec(t_float(), 2), 62 /* UnpackHalf2x16 */, {raw}), 0);
        }
        return raw;
    }

    /// An unsigned 11- or 10-bit float (5-bit exponent, 6- or 5-bit
    /// mantissa, no sign) as float (spec "Unsigned 11-Bit/10-Bit
    /// Floating-Point Numbers").
    u32 small_float(u32 raw, u32 mantissa_bits) {
        const u32 mantissa = field(raw, 0, mantissa_bits);
        const u32 exponent = field(raw, mantissa_bits, 5);
        // Normal: ((e - 15 + 127) << 23) | (m << (23 - mb)).
        const u32 biased = op2(spv::OpIAdd, t_uint(), exponent, c_uint(112));
        const u32 normal_bits = op2(spv::OpBitwiseOr, t_uint(), op2(spv::OpShiftLeftLogical, t_uint(), biased, c_uint(23)),
                                    op2(spv::OpShiftLeftLogical, t_uint(), mantissa, c_uint(23 - mantissa_bits)));
        // Infinity / NaN: exponent 31.
        const u32 special_bits = op2(spv::OpBitwiseOr, t_uint(), c_uint(0x7F800000u),
                                     op2(spv::OpShiftLeftLogical, t_uint(), mantissa, c_uint(23 - mantissa_bits)));
        // Denormal: m * 2^(-14 - mb).
        const u32 denormal = op2(spv::OpFMul, t_float(), op1(spv::OpConvertUToF, t_float(), mantissa),
                                 c_float(1.0f / static_cast<float>(1u << (14 + mantissa_bits))));
        const u32 is_zero_exp = op2(spv::OpIEqual, t_bool(), exponent, c_uint(0));
        const u32 is_special = op2(spv::OpIEqual, t_bool(), exponent, c_uint(31));
        const u32 regular = op1(spv::OpBitcast, t_float(), select(t_uint(), is_special, special_bits, normal_bits));
        return select(t_float(), is_zero_exp, denormal, regular);
    }

    // ---- Module emission ------------------------------------------------------

    void emit_module() {
        // Types the replaced inputs need and their Private variables.
        // Each replaced input keeps its id, redeclared Private after its new
        // pointer type (a type may not be forward-referenced).
        for (auto& input : m_inputs) {
            input.private_pointer = t_ptr(spv::StorageClassPrivate, input.pointee);
            input.replacement = input.variable;
            put(m_decls, spv::OpVariable, {input.private_pointer, input.variable, spv::StorageClassPrivate});
        }
        // Built-in index inputs.
        const u32 int_input = t_ptr(spv::StorageClassInput, t_int());
        if (!m_vertex_index) {
            m_vertex_index = fresh();
            put(m_decls, spv::OpVariable, {int_input, m_vertex_index, spv::StorageClassInput});
            put(m_annotations, spv::OpDecorate, {m_vertex_index, spv::DecorationBuiltIn, spv::BuiltInVertexIndex});
            m_added_interface.push_back(m_vertex_index);
        }
        if (!m_instance_index) {
            m_instance_index = fresh();
            put(m_decls, spv::OpVariable, {int_input, m_instance_index, spv::StorageClassInput});
            put(m_annotations, spv::OpDecorate, {m_instance_index, spv::DecorationBuiltIn, spv::BuiltInInstanceIndex});
            m_added_interface.push_back(m_instance_index);
        }
        // One word buffer per used binding.
        const bool storage_buffer_class = m_version >= 0x00010300u;
        const u32 storage = storage_buffer_class ? spv::StorageClassStorageBuffer : spv::StorageClassUniform;
        const u32 words = fresh();
        put(m_decls, spv::OpTypeRuntimeArray, {words, t_uint()});
        const u32 block = fresh();
        put(m_decls, spv::OpTypeStruct, {block, words});
        put(m_annotations, spv::OpDecorate, {words, spv::DecorationArrayStride, 4});
        put(m_annotations, spv::OpDecorate, {block, storage_buffer_class ? spv::DecorationBlock : spv::DecorationBufferBlock});
        put(m_annotations, spv::OpMemberDecorate, {block, 0, spv::DecorationOffset, 0});
        put(m_annotations, spv::OpMemberDecorate, {block, 0, spv::DecorationNonWritable});
        const u32 block_ptr = t_ptr(storage, block);
        const u32 word_ptr = t_ptr(storage, t_uint());
        for (const auto& [binding, stride, extent] : m_result.used_bindings) {
            const u32 var = fresh();
            put(m_decls, spv::OpVariable, {block_ptr, var, storage});
            put(m_annotations, spv::OpDecorate, {var, spv::DecorationDescriptorSet, m_layout.descriptor_set});
            put(m_annotations, spv::OpDecorate, {var, spv::DecorationBinding, binding});
            m_buffers[binding] = var;
            if (m_version >= 0x00010400u) m_added_interface.push_back(var);
        }
        u32 params = 0;
        if (!m_result.used_bindings.empty()) {
            params = fresh();
            put(m_decls, spv::OpVariable, {block_ptr, params, storage});
            put(m_annotations, spv::OpDecorate, {params, spv::DecorationDescriptorSet, m_layout.descriptor_set});
            put(m_annotations, spv::OpDecorate, {params, spv::DecorationBinding, m_layout.params_binding});
            if (m_version >= 0x00010400u) m_added_interface.push_back(params);
        }
        m_params = params;
        m_word_ptr = word_ptr;
        // Decode code.
        m_vertex = op1(spv::OpBitcast, t_uint(), op1(spv::OpLoad, t_int(), m_vertex_index));
        m_instance = op1(spv::OpBitcast, t_uint(), op1(spv::OpLoad, t_int(), m_instance_index));
        for (const auto& input : m_inputs) {
            u32 location = input.location;
            const u32 value = build_input(input.pointee, location, input.component);
            put(m_code, spv::OpStore, {input.replacement, value});
        }

        // Assemble.
        std::vector<u32> out(m_in.begin(), m_in.begin() + 5);
        std::unordered_set<u32> replaced;
        for (const auto& input : m_inputs) replaced.insert(input.variable);
        // Access chains rooted at a replaced input take Private pointer types.
        std::unordered_map<u32, u32> chain_retype;
        const auto private_of = [&](u32 pointer_type) {
            const auto& t = m_types.at(pointer_type);
            return t_ptr(spv::StorageClassPrivate, t.operands[1]);
        };
        std::unordered_set<u32> private_pointers(replaced.begin(), replaced.end());
        for (const auto& inst : m_insts) {
            const u32* x = w(inst);
            if ((inst.op == spv::OpAccessChain || inst.op == spv::OpInBoundsAccessChain || inst.op == spv::OpCopyObject) &&
                inst.count >= 4 && private_pointers.contains(x[3])) {
                chain_retype[x[2]] = private_of(x[1]);
                private_pointers.insert(x[2]);
            }
        }
        const bool keep_private_in_interface = m_version >= 0x00010400u;
        bool decls_emitted = false;
        bool code_emitted = false;
        bool in_entry = false;
        bool entry_first_block = false;
        for (usize index = 0; index < m_insts.size(); ++index) {
            const auto& inst = m_insts[index];
            const u32* x = w(inst);
            // New annotations close the annotation section: emit them before
            // the first type, constant or global (logical layout: preamble,
            // debug, annotations, then declarations), whether or not the
            // module's own last annotation was one this pass dropped.
            if (!m_annotations_emitted && !is_preamble_or_debug(inst.op) && !is_annotation(inst.op)) {
                emit_annotations(out);
            }
            if (index == m_first_function && !decls_emitted) {
                out.insert(out.end(), m_decls.begin(), m_decls.end());
                decls_emitted = true;
            }
            switch (inst.op) {
            case spv::OpMemoryModel:
                if (m_new_glsl) {
                    const char name[] = "GLSL.std.450";
                    out.push_back((static_cast<u32>(2 + 4) << spv::WordCountShift) | spv::OpExtInstImport);
                    out.push_back(m_glsl);
                    u32 packed[4]{};
                    std::memcpy(packed, name, sizeof(name));
                    out.insert(out.end(), packed, packed + 4);
                }
                out.insert(out.end(), x, x + inst.count);
                continue;
            case spv::OpEntryPoint:
                if (index == m_entry_index) {
                    const u32 name_words = word_count_of_string(x + 3, inst.count - 3);
                    std::vector<u32> entry(x + 1, x + 3 + name_words);
                    for (const u32 id : m_interface) {
                        if (replaced.contains(id) && !keep_private_in_interface) continue;
                        entry.push_back(id);
                    }
                    entry.insert(entry.end(), m_added_interface.begin(), m_added_interface.end());
                    out.push_back((static_cast<u32>(entry.size() + 1) << spv::WordCountShift) | spv::OpEntryPoint);
                    out.insert(out.end(), entry.begin(), entry.end());
                    continue;
                }
                break;
            case spv::OpDecorate:
                // A Private variable carries no interface decorations.
                if (replaced.contains(x[1]) && (x[2] == spv::DecorationLocation || x[2] == spv::DecorationComponent)) {
                    continue;
                }
                break;
            case spv::OpFunction:
                in_entry = x[2] == m_entry_function;
                break;
            case spv::OpLabel:
                if (in_entry && !code_emitted) entry_first_block = true;
                break;
            case spv::OpVariable:
                // Redeclared with the declarations (after its Private type).
                if (replaced.contains(x[2])) continue;
                break;
            default:
                break;
            }
            // The decode code follows the first block's OpVariables.
            if (entry_first_block && inst.op != spv::OpLabel && inst.op != spv::OpVariable) {
                // Annotations must precede the types, so they were emitted
                // with the declarations section; insert the code here.
                out.insert(out.end(), m_code.begin(), m_code.end());
                entry_first_block = false;
                code_emitted = true;
            }
            if ((inst.op == spv::OpAccessChain || inst.op == spv::OpInBoundsAccessChain || inst.op == spv::OpCopyObject) &&
                chain_retype.contains(x[2])) {
                out.insert(out.end(), x, x + inst.count);
                out[out.size() - inst.count + 1] = chain_retype[x[2]];
                continue;
            }
            out.insert(out.end(), x, x + inst.count);
        }
        if (!m_annotations_emitted) {
            fail("module has no annotation section to extend");
            return;
        }
        out[3] = m_bound;
        m_result.words = std::move(out);
    }

    u32 param_word(u32 index) {
        const u32 pointer = fresh();
        put(m_code, spv::OpAccessChain, {m_word_ptr, pointer, m_params, c_uint(0), c_uint(index)});
        return op1(spv::OpLoad, t_uint(), pointer);
    }

    u32 load_word(u32 buffer, u32 index) {
        const u32 pointer = fresh();
        put(m_code, spv::OpAccessChain, {m_word_ptr, pointer, buffer, c_uint(0), index});
        return op1(spv::OpLoad, t_uint(), pointer);
    }
    u32 add(u32 value, u32 constant_value) {
        return constant_value ? op2(spv::OpIAdd, t_uint(), value, c_uint(constant_value)) : value;
    }
    u32 times(u32 value, u32 constant_value) {
        return constant_value == 1 ? value : op2(spv::OpIMul, t_uint(), value, c_uint(constant_value));
    }

    /// A binding's index and, with robustBufferAccess, whether its range
    /// holds that index.
    struct Source {
        u32 buffer{0};
        u32 index{0};
        u32 inside{0};
        u32 bias{0};
    };
    Source& source_of(const VertexPullBinding& b) {
        auto& source = m_sources[b.binding];
        if (source.buffer) return source;
        source.buffer = m_buffers[b.binding];
        // Stride 0: every index reads the first element.
        source.index = !b.stride ? c_uint(0) : b.per_instance ? m_instance : m_vertex;
        if (m_layout.robust) {
            source.inside = op2(spv::OpULessThan, t_bool(), source.index, param_word(2 * b.binding + 1));
        }
        return source;
    }

    /// Where an attribute starts (spec "Vertex Input Address Calculation").
    struct Place {
        u32 buffer{0};
        u32 at{0};         // A word index with `words`, else a byte index.
        u32 bias{0};       // With `words`: the bytes the start lies past it; 0 = none.
        bool words{false};
    };
    Place place_of(const VertexPullAttribute& a, const VertexPullBinding& b) {
        auto& source = source_of(b);
        // The address of every component is a multiple of its size, and that
        // of a packed format a multiple of 4: only 8- and 16-bit components
        // can start past a word boundary.
        const bool whole_words = a.format.packing != VertexPacking::Components || a.format.component_bits == 32;
        Place place{source.buffer, 0, 0, b.stride % 4 == 0 && a.offset % 4 == 0};
        if (!source.bias && !(place.words && whole_words)) source.bias = param_word(2 * b.binding);
        if (place.words) {
            place.at = b.stride ? add(times(source.index, b.stride / 4), a.offset / 4) : c_uint(a.offset / 4);
            if (!whole_words) place.bias = source.bias;
        } else {
            place.at = b.stride ? add(times(source.index, b.stride), a.offset) : c_uint(a.offset);
            place.at = op2(spv::OpIAdd, t_uint(), place.at, source.bias);
        }
        // An index past the range reads the binding's first bytes, and
        // chosen() drops them.
        if (m_layout.robust) place.at = select(t_uint(), source.inside, place.at, c_uint(0));
        return place;
    }

    /// Bytes [4 * word, 4 * word + bytes) of an attribute of `size`-byte
    /// components, in the low bytes of a word; the bytes above are undefined.
    u32 attribute_word(const Place& place, u32 word, u32 bytes, u32 size) {
        const auto shifted = [&](u32 low, u32 shift, u32 last) {
            const u32 value = op2(spv::OpShiftRightLogical, t_uint(), low, shift);
            if (bytes == size) return value;  // One component lies in one word.
            // The bytes from the next word on; none for a shift of 0.
            const u32 high = op2(spv::OpShiftLeftLogical, t_uint(), load_word(place.buffer, last), c_uint(1));
            return op2(spv::OpBitwiseOr, t_uint(), value,
                       op2(spv::OpShiftLeftLogical, t_uint(), high,
                           op2(spv::OpISub, t_uint(), c_uint(31), shift)));
        };
        if (place.words) {
            const u32 at = add(place.at, word);
            const u32 low = load_word(place.buffer, at);
            if (!place.bias) return low;
            // The word of the last byte, so that no fetch passes the range.
            const u32 last = op2(spv::OpIAdd, t_uint(), at,
                                 op2(spv::OpShiftRightLogical, t_uint(), add(place.bias, bytes - 1), c_uint(2)));
            const u32 value = shifted(low, op2(spv::OpShiftLeftLogical, t_uint(), place.bias, c_uint(3)), last);
            return select(t_uint(), op2(spv::OpIEqual, t_bool(), place.bias, c_uint(0)), low, value);
        }
        const u32 at = add(place.at, 4 * word);
        const u32 low = load_word(place.buffer, op2(spv::OpShiftRightLogical, t_uint(), at, c_uint(2)));
        if (size == 4) return low;
        const u32 shift = op2(spv::OpShiftLeftLogical, t_uint(), op2(spv::OpBitwiseAnd, t_uint(), at, c_uint(3)), c_uint(3));
        return shifted(low, shift, op2(spv::OpShiftRightLogical, t_uint(), add(at, bytes - 1), c_uint(2)));
    }

    /// The GLSL.std.450 instruction that converts a whole word of `bits`-bit
    /// components of `kind`, 0 when there is none.
    static u32 word_unpack(VertexComponentKind kind, u32 bits) {
        if (bits == 8) {
            if (kind == VertexComponentKind::Snorm) return 63;  // UnpackSnorm4x8
            if (kind == VertexComponentKind::Unorm) return 64;  // UnpackUnorm4x8
        } else if (bits == 16) {
            if (kind == VertexComponentKind::Snorm) return 60;  // UnpackSnorm2x16
            if (kind == VertexComponentKind::Unorm) return 61;  // UnpackUnorm2x16
            if (kind == VertexComponentKind::Float) return 62;  // UnpackHalf2x16
        }
        return 0;
    }

    /// The attribute at `location` as its four components (spec "Vertex
    /// Input Extraction": components the format lacks read 0, the fourth
    /// 1), whatever chosen() makes of them, and the scalar type they have:
    /// float for normalized, scaled and float formats, uint or int for
    /// integer formats.
    std::pair<std::array<u32, 4>, u32> decode_location(const VertexPullAttribute& a, const VertexPullBinding& b) {
        const auto& f = a.format;
        const Place place = place_of(a, b);
        const bool float_out = f.kind != VertexComponentKind::Uint && f.kind != VertexComponentKind::Sint;
        const u32 scalar = float_out ? t_float() : (f.kind == VertexComponentKind::Sint ? t_int() : t_uint());
        std::array<u32, 4> components{};
        const u32 count = f.packing == VertexPacking::Components
                              ? f.components
                              : (f.packing == VertexPacking::Packed11_11_10 ? 3u : 4u);
        if (f.packing == VertexPacking::Components) {
            const u32 size = f.component_bits / 8u, in_word = 4u / size;
            const u32 unpack = word_unpack(f.kind, f.component_bits);
            for (u32 first = 0; first < count; first += in_word) {
                const u32 n = std::min(in_word, count - first);
                const u32 word = attribute_word(place, first / in_word, n * size, size);
                const u32 converted = unpack ? ext(t_vec(t_float(), in_word), unpack, {word}) : 0;
                for (u32 c = 0; c < n; ++c) {
                    components[first + c] = unpack ? op2(spv::OpCompositeExtract, t_float(), converted, c)
                                                   : convert(field(word, c * f.component_bits, f.component_bits),
                                                             f.component_bits, f.kind);
                }
            }
        } else if (f.packing == VertexPacking::Packed2101010) {
            const u32 word = attribute_word(place, 0, 4, 4);
            for (u32 c = 0; c < 4; ++c) {
                const u32 bits = c == 3 ? 2u : 10u;
                components[c] = convert(field(word, c * 10u, bits), bits, f.kind);
            }
        } else {
            const u32 word = attribute_word(place, 0, 4, 4);
            components[0] = small_float(field(word, 0, 11), 6);
            components[1] = small_float(field(word, 11, 11), 6);
            components[2] = small_float(field(word, 22, 10), 5);
        }
        if (f.swap_rb && count >= 3) std::swap(components[0], components[2]);
        for (u32 c = count; c < 4; ++c) components[c] = missing(scalar, c);
        return {components, scalar};
    }

    /// Component `c` where there is none: 0, and 1 for the fourth.
    u32 missing(u32 scalar, u32 c) {
        if (c != 3) return constant(scalar, 0);
        return scalar == t_float() ? c_float(1.0f) : constant(scalar, 1);
    }

    u32 composite(u32 ty, std::span<const u32> parts) {
        const u32 value = fresh();
        m_code.push_back((static_cast<u32>(3 + parts.size()) << spv::WordCountShift) | spv::OpCompositeConstruct);
        m_code.insert(m_code.end(), {ty, value});
        m_code.insert(m_code.end(), parts.begin(), parts.end());
        return value;
    }

    /// `parts` (components `component` on of an attribute, `scalar` each)
    /// where the binding's range holds the index, else the missing()
    /// components. One select of the whole vector: the compiler turns a
    /// scalar one around a fetch into a branch, which costs a vertex shader
    /// up to a third of its time.
    std::vector<u32> chosen(std::vector<u32> parts, u32 scalar, u32 component, u32 inside) {
        const u32 wanted = static_cast<u32>(parts.size());
        std::vector<u32> otherwise;
        for (u32 c = 0; c < wanted; ++c) otherwise.push_back(missing(scalar, component + c));
        if (wanted == 1) {
            parts.push_back(parts[0]);
            otherwise.push_back(otherwise[0]);
        }
        const u32 n = static_cast<u32>(parts.size());
        const u32 vector = t_vec(scalar, n);
        const std::vector<u32> conditions(n, inside);
        const u32 condition = composite(t_vec(t_bool(), n), conditions);
        const u32 value = composite(vector, parts);
        const u32 result = select(vector, condition, value, composite(vector, otherwise));
        parts.resize(wanted);
        for (u32 c = 0; c < wanted; ++c) parts[c] = op2(spv::OpCompositeExtract, scalar, result, c);
        return parts;
    }

    /// The value of an input of `type` from Location `location` (advanced
    /// past the Locations it consumes) at Component `component`: a scalar
    /// or vector reads the attribute's components [component, component +
    /// n); a matrix is its columns from consecutive Locations; an array its
    /// elements from consecutive Locations, each at `component`.
    u32 build_input(u32 type, u32& location, u32 component) {
        const Type t = m_types.at(type);
        if (t.op == spv::OpTypeArray || t.op == spv::OpTypeMatrix) {
            const u32 length = t.op == spv::OpTypeArray ? *array_length(t) : t.operands[1];
            std::vector<u32> parts;
            for (u32 e = 0; e < length; ++e) parts.push_back(build_input(t.operands[0], location, component));
            return composite(type, parts);
        }
        const auto shape = *shape_of(type);
        const auto& a = *std::ranges::find(m_layout.attributes, location++, &VertexPullAttribute::location);
        const auto& b = *std::ranges::find(m_layout.bindings, a.binding, &VertexPullBinding::binding);
        const auto [components, scalar] = decode_location(a, b);
        std::vector<u32> parts(components.begin() + component, components.begin() + component + shape.components);
        if (m_layout.robust) parts = chosen(std::move(parts), scalar, component, m_sources[b.binding].inside);
        // An integer input of the other signedness takes the same bits.
        if (scalar != shape.scalar_type) {
            for (u32& part : parts) part = op1(spv::OpBitcast, shape.scalar_type, part);
        }
        return shape.components == 1 ? parts[0] : composite(type, parts);
    }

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

    void emit_annotations(std::vector<u32>& out) {
        if (m_layout.invariant_position) {
            for (const auto& [id, builtin] : m_builtin) {
                if (builtin == spv::BuiltInPosition) put(out, spv::OpDecorate, {id, spv::DecorationInvariant});
            }
            for (const auto& [member, builtin] : m_member_builtin) {
                if (builtin == spv::BuiltInPosition) {
                    put(out, spv::OpMemberDecorate, {member.first, member.second, spv::DecorationInvariant});
                }
            }
        }
        out.insert(out.end(), m_annotations.begin(), m_annotations.end());
        m_annotations_emitted = true;
    }

    std::span<const u32> m_in;
    std::string_view m_entry;
    const VertexPullLayout& m_layout;
    u32 m_version{0};
    u32 m_bound{0};
    std::vector<Inst> m_insts;
    usize m_entry_index{~usize{0}};
    usize m_entry_function_index{~usize{0}};
    usize m_first_function{~usize{0}};
    usize m_memory_model{~usize{0}};
    usize m_last_import{~usize{0}};
    u32 m_entry_function{0};
    u32 m_glsl{0};
    bool m_new_glsl{false};
    u32 m_vertex_index{0};
    u32 m_instance_index{0};
    bool m_annotations_emitted{false};
    std::vector<u32> m_interface;
    std::vector<u32> m_added_interface;
    std::vector<Input> m_inputs;
    std::unordered_map<u32, Type> m_types;
    std::unordered_map<std::string, u32> m_type_index;
    std::map<std::pair<u32, u32>, u32> m_constants;
    std::unordered_map<u32, u32> m_result_type;
    std::unordered_map<u32, u32> m_variable_storage;
    std::unordered_map<u32, u32> m_constant_value;
    std::unordered_map<u32, std::vector<usize>> m_decorations;
    std::unordered_map<u32, u32> m_builtin;
    std::map<std::pair<u32, u32>, u32> m_member_builtin;
    std::unordered_map<u32, u32> m_location;
    std::unordered_map<u32, u32> m_component;
    u32 m_params{0};
    u32 m_word_ptr{0};
    u32 m_vertex{0};
    u32 m_instance{0};
    std::unordered_map<u32, u32> m_buffers;
    std::unordered_map<u32, Source> m_sources;
    std::vector<u32> m_decls;
    std::vector<u32> m_annotations;
    std::vector<u32> m_code;
    VertexPullResult m_result;
};

} // namespace

VertexPullResult apply_vertex_pull(std::span<const u32> words, std::string_view entry_point,
                                   const VertexPullLayout& layout) {
    return Puller(words, entry_point, layout).run();
}

std::optional<u32> vertex_pull_free_set(std::span<const u32> words, u32 set_count) {
    if (words.size() < 5 || words[0] != spv::MagicNumber || set_count == 0) return std::nullopt;
    std::vector<bool> used(set_count, false);
    for (usize at = 5; at < words.size();) {
        const u32 count = words[at] >> spv::WordCountShift;
        if (!count || at + count > words.size()) return std::nullopt;
        if ((words[at] & spv::OpCodeMask) == spv::OpDecorate && count >= 4 &&
            words[at + 2] == spv::DecorationDescriptorSet && words[at + 3] < set_count) {
            used[words[at + 3]] = true;
        }
        at += count;
    }
    for (u32 set = set_count; set-- > 0;) {
        if (!used[set]) return set;
    }
    return std::nullopt;
}

} // namespace vitreo::graphics
