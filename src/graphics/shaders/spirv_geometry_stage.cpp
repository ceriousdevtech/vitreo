// SPDX-License-Identifier: LGPL-2.1-only
#include "graphics/shaders/spirv_geometry_stage.hpp"
#include "graphics/shaders/spirv_stage_rewriter.hpp"

#include <functional>

/// @file spirv_geometry_stage.cpp
/// @brief The three passes of the geometry-shader emulation as SPIR-V
///        rewrites (spirv_geometry_stage.hpp), SPIR-V 1.0-1.6.

namespace vitreo::graphics {
namespace {

using namespace spirv_stage;

enum class Mode { VertexKernel, GeometryKernel, Passthrough, Reflect };

class Rewriter final : public StageRewriter {
public:
    Rewriter(std::span<const u32> words, std::string_view entry, Mode mode, spv::ExecutionModel model)
        : StageRewriter(words, entry, model), m_mode(mode) {}

private:
    /// Geometry execution modes.
    bool read_geometry_modes(GeometryStageInfo& info) {
        bool input = false, output = false, vertices = false;
        for (const auto& [function, mode] : m_modes) {
            if (function != m_entry_function || mode.empty()) continue;
            switch (mode[0]) {
            case spv::ExecutionModeInputPoints: info.input = GsInputPrimitive::Points; input = true; break;
            case spv::ExecutionModeInputLines: info.input = GsInputPrimitive::Lines; input = true; break;
            case spv::ExecutionModeInputLinesAdjacency: info.input = GsInputPrimitive::LinesAdjacency; input = true; break;
            case spv::ExecutionModeTriangles: info.input = GsInputPrimitive::Triangles; input = true; break;
            case spv::ExecutionModeInputTrianglesAdjacency:
                info.input = GsInputPrimitive::TrianglesAdjacency;
                input = true;
                break;
            case spv::ExecutionModeOutputPoints: info.output = GsOutputPrimitive::Points; output = true; break;
            case spv::ExecutionModeOutputLineStrip: info.output = GsOutputPrimitive::LineStrip; output = true; break;
            case spv::ExecutionModeOutputTriangleStrip: info.output = GsOutputPrimitive::TriangleStrip; output = true; break;
            case spv::ExecutionModeOutputVertices:
                if (mode.size() < 2) return fail_bool("OutputVertices without a count");
                info.max_vertices = mode[1];
                vertices = true;
                break;
            case spv::ExecutionModeInvocations:
                if (mode.size() < 2) return fail_bool("Invocations without a count");
                info.invocations = mode[1];
                break;
            default:
                break;
            }
        }
        // VUID-StandaloneSpirv-OpEntryPoint-...: a geometry entry point names
        // its input and output primitive and its vertex count.
        if (!input || !output || !vertices) return fail_bool("a geometry entry point without its primitive modes");
        // maxGeometryOutputVertices 256, maxGeometryShaderInvocations 32.
        if (info.max_vertices > 256 || info.invocations == 0 || info.invocations > 32) {
            return fail_bool("OutputVertices or Invocations past the device limits");
        }
        // Multiple vertex streams need geometryStreams (VK_EXT_transform_feedback).
        if (m_streams) return fail_bool("multiple geometry vertex streams");
        return true;
    }

    // ---- Planning ------------------------------------------------------------------

    bool plan() {
        if (m_model == spv::ExecutionModelGeometry) {
            if (!read_geometry_modes(m_info)) return false;
            m_input_vertices = m_info.input_vertices();
        }
        for (const u32 var : interface_of(spv::StorageClassInput)) {
            const auto b = m_builtin.find(var);
            const u32 builtin = b == m_builtin.end() ? ~0u : b->second;
            if (m_model == spv::ExecutionModelVertex) {
                // Pass A sets these itself.
                switch (builtin) {
                case spv::BuiltInVertexIndex: case spv::BuiltInInstanceIndex: case spv::BuiltInBaseVertex:
                case spv::BuiltInBaseInstance: case spv::BuiltInDrawIndex: case spv::BuiltInDeviceIndex:
                    m_vertex_builtins[var] = builtin;
                    m_replaced.insert(var);
                    continue;
                default:
                    if (m_mode == Mode::VertexKernel) return fail_bool("a vertex input the capture kernel cannot supply");
                    continue;
                }
            }
            if (m_model == spv::ExecutionModelGeometry) {
                m_replaced.insert(var);
                note_block_types(var);
                if (builtin == spv::BuiltInPrimitiveId || builtin == spv::BuiltInInvocationId ||
                    builtin == spv::BuiltInDeviceIndex) {
                    m_geometry_builtins[var] = builtin;
                    continue;
                }
                if (builtin != ~0u && builtin != spv::BuiltInPosition && builtin != spv::BuiltInPointSize &&
                    builtin != spv::BuiltInClipDistance && builtin != spv::BuiltInCullDistance) {
                    return fail_bool("a geometry input built-in this device does not offer");
                }
                if (!collect(var, m_input_vertices, m_input_leaves)) return false;
                continue;
            }
        }
        for (const u32 var : interface_of(spv::StorageClassOutput)) {
            const auto b = m_builtin.find(var);
            const u32 builtin = b == m_builtin.end() ? ~0u : b->second;
            if (!collect(var, 0, m_output_leaves)) return false;
            if (m_mode == Mode::Passthrough) {
                if (builtin == spv::BuiltInPrimitiveId) {
                    // A vertex stage cannot write PrimitiveId: a flat varying
                    // when the fragment shader reads it, else nothing.
                    if (m_primitive_id_location) {
                        m_primitive_id_output = var;
                    } else {
                        m_replaced.insert(var);
                    }
                }
                continue;
            }
            m_replaced.insert(var);
            note_block_types(var);
        }
        if (m_model == spv::ExecutionModelGeometry) {
            for (const auto& leaf : m_output_leaves) {
                if (leaf.builtin == spv::BuiltInPointSize) m_info.writes_point_size = written(leaf);
                if (leaf.builtin == spv::BuiltInLayer) m_info.writes_layer = written(leaf);
                if (leaf.builtin == spv::BuiltInViewportIndex) m_info.writes_viewport_index = written(leaf);
                if (leaf.builtin == spv::BuiltInPrimitiveId) m_info.writes_primitive_id = written(leaf);
            }
            m_info.location_end = m_location_end;
        }
        if (m_mode == Mode::Passthrough) {
            // Pass C keeps the outputs and drops the inputs' interface
            // decorations: they cannot share a block type.
            for (const u32 var : interface_of(spv::StorageClassOutput)) {
                if (m_replaced.contains(var)) continue;
                u32 type = pointee(var);
                while (type && m_types.at(type).op == spv::OpTypeArray) type = m_types.at(type).operands[0];
                if (m_block_types.contains(type)) return fail_bool("a geometry input and output share a block type");
            }
        }
        return true;
    }

    // ---- The new entry functions ----------------------------------------------------

    /// Pass A.
    void build_vertex_kernel() {
        const u32 records = slot_buffer(kGsBindingRecordsIn, true);
        const u32 params = word_buffer(kGsBindingParams, false);
        const u32 assembly = word_buffer(kGsBindingAssembly, false);
        const u32 indices = word_buffer(kGsBindingIndexData, false);
        m_code = &m_functions;
        m_new_entry = begin_function();
        const u32 t = thread_index();
        guard_threads(t, load_word(params, c_uint(kGsParamThreads)));
        const u32 positions = load_word(assembly, c_uint(kGsHeadPositions));
        const u32 instances = load_word(assembly, c_uint(kGsHeadInstances));
        const u32 overflow = load_word(assembly, c_uint(kGsHeadOverflow));
        const u32 has_positions = op2(spv::OpINotEqual, t_bool(), positions, c_uint(0));
        const u32 divisor = select(t_uint(), has_positions, positions, c_uint(1));
        const u32 instance = op2(spv::OpUDiv, t_uint(), t, divisor);
        const u32 position = op2(spv::OpUMod, t_uint(), t, divisor);
        const u32 valid = op2(spv::OpLogicalAnd, t_bool(),
                              op2(spv::OpLogicalAnd, t_bool(), has_positions,
                                  op2(spv::OpIEqual, t_bool(), overflow, c_uint(0))),
                              op2(spv::OpULessThan, t_bool(), instance, instances));
        const u32 work = label(), done = label();
        branch_if(valid, work, done, done);
        begin_block(work);
        const u32 first = load_word(assembly, c_uint(kGsHeadFirst));
        const u32 vertex_offset = load_word(assembly, c_uint(kGsHeadVertexOffset));
        const u32 first_instance = load_word(assembly, c_uint(kGsHeadFirstInstance));
        const u32 indexed = op2(spv::OpINotEqual, t_bool(), load_word(params, c_uint(kGsParamIndexed)), c_uint(0));
        const u32 wide = op2(spv::OpINotEqual, t_bool(), load_word(params, c_uint(kGsParamIndex32)), c_uint(0));
        const u32 restart = op2(spv::OpINotEqual, t_bool(), load_word(params, c_uint(kGsParamRestart)), c_uint(0));
        const u32 bias = load_word(params, c_uint(kGsParamIndexBias));
        // The index at position: its byte, its word, its bits (spec "Index
        // Buffer": firstIndex + position).
        const u32 element = add(first, position);
        const u32 size = select(t_uint(), wide, c_uint(4), c_uint(2));
        const u32 byte = add(bias, mul(element, size));
        const u32 word_index = select(t_uint(), indexed, op2(spv::OpShiftRightLogical, t_uint(), byte, c_uint(2)),
                                      c_uint(0));
        const u32 word = load_word(indices, word_index);
        const u32 shift = op2(spv::OpShiftLeftLogical, t_uint(), op2(spv::OpBitwiseAnd, t_uint(), byte, c_uint(2)),
                              c_uint(3));
        const u32 narrow = op2(spv::OpBitwiseAnd, t_uint(), op2(spv::OpShiftRightLogical, t_uint(), word, shift),
                               c_uint(0xFFFF));
        const u32 index = select(t_uint(), wide, word, narrow);
        const u32 restart_value = select(t_uint(), wide, c_uint(0xFFFFFFFFu), c_uint(0xFFFF));
        const u32 cut = op2(spv::OpLogicalAnd, t_bool(), op2(spv::OpLogicalAnd, t_bool(), indexed, restart),
                            op2(spv::OpIEqual, t_bool(), index, restart_value));
        const u32 run = label(), skip = label();
        branch_if(cut, skip, run, skip);
        begin_block(run);
        const u32 vertex_index = select(t_uint(), indexed, add(index, vertex_offset), element);
        const u32 base_vertex = select(t_uint(), indexed, vertex_offset, first);
        for (const auto& [var, builtin] : m_vertex_builtins) {
            switch (builtin) {
            case spv::BuiltInVertexIndex: store_scalar(var, vertex_index); break;
            case spv::BuiltInInstanceIndex: store_scalar(var, add(first_instance, instance)); break;
            case spv::BuiltInBaseVertex: store_scalar(var, base_vertex); break;
            case spv::BuiltInBaseInstance: store_scalar(var, first_instance); break;
            case spv::BuiltInDrawIndex: store_scalar(var, load_word(params, c_uint(kGsParamDrawIndex))); break;
            default: store_scalar(var, c_uint(0)); break;  // DeviceIndex: one device
            }
        }
        call(m_entry_function);
        const u32 record = add(mul(instance, positions), position);
        store_record(m_output_leaves, records, mul(record, c_uint(m_records.slots())));
        branch(skip);
        begin_block(skip);
        branch(done);
        begin_block(done);
        end_function();
    }

    /// Pass B.
    void build_geometry_kernel() {
        const u32 records_in = slot_buffer(kGsBindingRecordsIn, false);
        const u32 params = word_buffer(kGsBindingParams, false);
        const u32 assembly = word_buffer(kGsBindingAssembly, false);
        m_records_out = slot_buffer(kGsBindingRecordsOut, true);
        m_indices_out = word_buffer(kGsBindingIndicesOut, true);
        const u32 statistics = word_buffer(kGsBindingStatistics, true);
        m_total = private_var(t_uint());
        m_strip = private_var(t_uint());
        m_cursor = private_var(t_uint());
        m_vertex_base = private_var(t_uint());
        m_index_base = private_var(t_uint());

        m_code = &m_functions;
        build_emit();
        build_end_primitive();

        const u32 max_vertices = m_info.max_vertices;
        const u32 per_invocation = m_info.indices_per_invocation();
        const u32 invocations = m_info.invocations;
        m_new_entry = begin_function();
        const u32 g = thread_index();
        guard_threads(g, load_word(params, c_uint(kGsParamThreads)));
        const u32 positions = load_word(assembly, c_uint(kGsHeadPositions));
        const u32 instances = load_word(assembly, c_uint(kGsHeadInstances));
        const u32 primitives = load_word(assembly, c_uint(kGsHeadPrimitives));
        const u32 overflow = load_word(assembly, c_uint(kGsHeadOverflow));
        const u32 per_instance = mul(primitives, c_uint(invocations));
        const u32 any = op2(spv::OpINotEqual, t_bool(), per_instance, c_uint(0));
        const u32 divisor = select(t_uint(), any, per_instance, c_uint(1));
        const u32 instance = op2(spv::OpUDiv, t_uint(), g, divisor);
        const u32 rest = op2(spv::OpUMod, t_uint(), g, divisor);
        const u32 primitive = op2(spv::OpUDiv, t_uint(), rest, c_uint(invocations));
        const u32 invocation = op2(spv::OpUMod, t_uint(), rest, c_uint(invocations));
        const u32 valid = op2(spv::OpLogicalAnd, t_bool(),
                              op2(spv::OpLogicalAnd, t_bool(), any, op2(spv::OpIEqual, t_bool(), overflow, c_uint(0))),
                              op2(spv::OpULessThan, t_bool(), instance, instances));
        // Thread g owns vertices [1 + g * max, ...) and index slots
        // [g * per_invocation, ...): input primitive, then invocation order.
        store(m_vertex_base, add(c_uint(1), mul(g, c_uint(max_vertices))));
        store(m_index_base, mul(g, c_uint(per_invocation)));
        const u32 work = label(), fill = label();
        branch_if(valid, work, fill, fill);
        begin_block(work);
        const u32 vertices = m_info.input_vertices();
        const u32 table = add(c_uint(kGsHeadWords), mul(primitive, c_uint(vertices)));
        const u32 instance_base = mul(instance, positions);
        std::vector<u32> records;
        for (u32 k = 0; k < vertices; ++k) {
            const u32 position = load_word(assembly, add(table, c_uint(k)));
            records.push_back(mul(add(instance_base, position), c_uint(m_records.slots())));
        }
        for (u32 k = 0; k < vertices; ++k) {
            std::vector<Leaf> of_vertex;
            for (const auto& leaf : m_input_leaves) {
                if (leaf.vertex == static_cast<i32>(k)) of_vertex.push_back(leaf);
            }
            load_record(of_vertex, records_in, records[k]);
        }
        u32 primitive_id = primitive;
        if (m_layout.primitive_id_from_records) {
            const u32 misc = load(t_vec(t_uint(), 4),
                                  slot_pointer(records_in, add(records[0], c_uint(m_records.misc_slot()))));
            primitive_id = unpack(misc, 3, 1, t_uint(), t_uint());
        }
        for (const auto& [var, builtin] : m_geometry_builtins) {
            // PrimitiveId counts the instance's primitives from 0 (spec
            // "PrimitiveId": restarts with each instance); InvocationId the
            // invocation; DeviceIndex is 0 on one device.
            store_scalar(var, builtin == spv::BuiltInPrimitiveId ? primitive_id
                              : builtin == spv::BuiltInInvocationId ? invocation
                                                                    : c_uint(0));
        }
        call(m_entry_function);
        // Statistics: one invocation, and the primitives it produced; with
        // kGsStatisticsClipping those primitives reach the clipper too.
        const u32 flags = load_word(params, c_uint(kGsParamStatistics));
        const u32 counting = op2(spv::OpINotEqual, t_bool(), op2(spv::OpBitwiseAnd, t_uint(), flags,
                                                                 c_uint(kGsStatisticsCount)), c_uint(0));
        const u32 count = label(), counted = label();
        branch_if(counting, count, counted, counted);
        begin_block(count);
        const u32 produced = op2(spv::OpUDiv, t_uint(), load(t_uint(), m_cursor),
                                 c_uint(gs_list_vertices(m_info.output)));
        const u32 clipped = select(t_uint(), op2(spv::OpINotEqual, t_bool(), op2(spv::OpBitwiseAnd, t_uint(), flags,
                                                                                 c_uint(kGsStatisticsClipping)),
                                                 c_uint(0)),
                                   produced, c_uint(0));
        for (const auto& [word, value] : {std::pair{0u, c_uint(1)}, std::pair{1u, produced}, std::pair{2u, clipped}}) {
            const u32 id = fresh();
            put(*m_code, spv::OpAtomicIAdd,
                {t_uint(), id, word_pointer(statistics, c_uint(word)), c_uint(spv::ScopeDevice), c_uint(0), value});
        }
        branch(counted);
        begin_block(counted);
        branch(fill);
        // Every index slot the thread did not use names the dead vertex.
        begin_block(fill);
        const u32 header = label(), check = label(), body = label(), cont = label(), exit = label();
        branch(header);
        begin_block(header);
        put(*m_code, spv::OpLoopMerge, {exit, cont, 0});
        branch(check);
        begin_block(check);
        const u32 i = load(t_uint(), m_cursor);
        branch_if_loop(op2(spv::OpULessThan, t_bool(), i, c_uint(per_invocation)), body, exit);
        begin_block(body);
        store_word(m_indices_out, add(load(t_uint(), m_index_base), i), c_uint(0));
        store(m_cursor, add(i, c_uint(1)));
        branch(cont);
        begin_block(cont);
        branch(header);
        begin_block(exit);
        end_function();
    }
    void branch_if_loop(u32 cond, u32 yes, u32 no) { put(*m_code, spv::OpBranchConditional, {cond, yes, no}); }

    /// EmitVertex: the outputs become vertex `total` of the thread's region;
    /// the strip's completed primitive joins the index region (spec
    /// "Triangle Strips": triangle i is (i, i + 1 + i % 2, i + 2 - i % 2);
    /// "Line Strips": line i is (i, i + 1)). Vertices past OutputVertices
    /// are dropped (the spec leaves them undefined).
    void build_emit() {
        m_emit = begin_function();
        const u32 total = load(t_uint(), m_total);
        const u32 room = op2(spv::OpULessThan, t_bool(), total, c_uint(m_info.max_vertices));
        const u32 emit = label(), done = label();
        branch_if(room, emit, done, done);
        begin_block(emit);
        const u32 v = add(load(t_uint(), m_vertex_base), total);
        store_record(m_output_leaves, m_records_out, mul(v, c_uint(m_records.slots())));
        const u32 strip = add(load(t_uint(), m_strip), c_uint(1));
        store(m_strip, strip);
        const u32 cursor = load(t_uint(), m_cursor);
        const u32 slot = add(load(t_uint(), m_index_base), cursor);
        const u32 need = gs_list_vertices(m_info.output);
        const u32 append = label(), appended = label();
        branch_if(op2(spv::OpUGreaterThanEqual, t_bool(), strip, c_uint(need)), append, appended, appended);
        begin_block(append);
        if (need == 1) {
            store_word(m_indices_out, slot, v);
        } else if (need == 2) {
            store_word(m_indices_out, slot, op2(spv::OpISub, t_uint(), v, c_uint(1)));
            store_word(m_indices_out, add(slot, c_uint(1)), v);
        } else {
            const u32 n = op2(spv::OpISub, t_uint(), strip, c_uint(3));
            const u32 odd = op2(spv::OpINotEqual, t_bool(), op2(spv::OpBitwiseAnd, t_uint(), n, c_uint(1)), c_uint(0));
            const u32 previous = op2(spv::OpISub, t_uint(), v, c_uint(1));
            store_word(m_indices_out, slot, op2(spv::OpISub, t_uint(), v, c_uint(2)));
            store_word(m_indices_out, add(slot, c_uint(1)), select(t_uint(), odd, v, previous));
            store_word(m_indices_out, add(slot, c_uint(2)), select(t_uint(), odd, previous, v));
        }
        store(m_cursor, add(cursor, c_uint(need)));
        branch(appended);
        begin_block(appended);
        store(m_total, add(total, c_uint(1)));
        branch(done);
        begin_block(done);
        end_function();
    }

    /// EndPrimitive: the next vertex starts a new strip.
    void build_end_primitive() {
        m_end_primitive = begin_function();
        store(m_strip, c_uint(0));
        end_function();
    }

    /// Pass C.
    void build_passthrough() {
        const u32 records = slot_buffer(kGsBindingRecordsOut, false);
        m_code = &m_functions;
        m_new_entry = begin_function();
        const u32 vertex_input = builtin_input(t_int(), spv::BuiltInVertexIndex);
        const u32 v = op1(spv::OpBitcast, t_uint(), load(t_int(), vertex_input));
        std::vector<Leaf> outputs;
        for (const auto& leaf : m_output_leaves) {
            if (m_replaced.contains(leaf.var)) continue;
            // Built-ins the shader never writes stay unwritten (an unwritten
            // ClipDistance member would otherwise clip with junk).
            if (leaf.builtin != ~0u && leaf.builtin != spv::BuiltInPosition && !written(leaf)) continue;
            outputs.push_back(leaf);
        }
        load_record(outputs, records, mul(v, c_uint(m_records.slots())));
        end_function();
    }

    // ---- Hooks of assemble() ----------------------------------------------------------

    /// Pass C keeps none of the guest's functions, nor the geometry inputs
    /// only they used.
    bool keeps_functions() const override { return m_mode != Mode::Passthrough; }
    bool dropped(u32 id) const override {
        return m_mode == Mode::Passthrough && m_replaced.contains(id) &&
               m_variable_storage.at(id) == spv::StorageClassInput;
    }
    bool drops_decoration(const u32* x) const override {
        return m_primitive_id_output && x[1] == m_primitive_id_output && x[2] == spv::DecorationBuiltIn;
    }
    bool rewrite_instruction(const Inst& inst, const u32*) override {
        if (inst.op != spv::OpEmitVertex && inst.op != spv::OpEndPrimitive) return false;
        if (m_mode == Mode::GeometryKernel) call(inst.op == spv::OpEmitVertex ? m_emit : m_end_primitive);
        return true;
    }

    // ---- Drivers ----------------------------------------------------------------------

public:
    StageRewriteResult run(const GeometryKernelLayout& layout, std::optional<u32> primitive_id_location = {}) {
        m_layout = layout;
        m_buffer_set = layout.descriptor_set;
        m_primitive_id_location = primitive_id_location;
        if (!scan() || !plan()) return std::move(m_result);
        if (layout.records.locations < m_location_end) {
            fail("the record holds fewer Locations than the shader uses");
            return std::move(m_result);
        }
        return build(StageRecordLayout::whole(layout.records.locations));
    }
    /// Pass A into records that may hold only some of the outputs.
    StageRewriteResult run_capture(u32 set, const StageRecordLayout& records) {
        m_buffer_set = set;
        if (!scan() || !plan()) return std::move(m_result);
        return build(records);
    }

private:
    StageRewriteResult build(StageRecordLayout records) {
        m_records = std::move(records);
        place_leaves(m_input_leaves, m_records);
        place_leaves(m_output_leaves, m_records);
        if (m_mode != Mode::Passthrough) {
            m_entry_modes.push_back({spv::ExecutionModeLocalSize, kGsKernelLocalSize, 1, 1});
        }
        switch (m_mode) {
        case Mode::VertexKernel:
            build_vertex_kernel();
            return assemble(spv::ExecutionModelGLCompute);
        case Mode::GeometryKernel:
            build_geometry_kernel();
            return assemble(spv::ExecutionModelGLCompute);
        case Mode::Passthrough:
            build_passthrough();
            // The PrimitiveId output becomes a flat varying.
            if (m_primitive_id_output) {
                put(m_annotations, spv::OpDecorate,
                    {m_primitive_id_output, spv::DecorationLocation, *m_primitive_id_location});
                put(m_annotations, spv::OpDecorate, {m_primitive_id_output, spv::DecorationFlat});
            }
            if (m_info.writes_layer || m_info.writes_viewport_index) {
                m_extra_capabilities.push_back(spv::CapabilityShaderViewportIndexLayerEXT);
                m_extra_extension = "SPV_EXT_shader_viewport_index_layer";
            }
            return assemble(spv::ExecutionModelVertex);
        default:
            fail("not a rewrite mode");
            return std::move(m_result);
        }
    }

public:
    std::optional<GeometryStageInfo> reflect(std::string& failure) {
        if (!scan() || !plan()) {
            failure = m_result.failure;
            return std::nullopt;
        }
        return m_info;
    }

    std::optional<u32> vertex_location_end(std::string& failure) {
        if (!scan() || !plan()) {
            failure = m_result.failure;
            return std::nullopt;
        }
        return m_location_end;
    }

private:
    Mode m_mode;
    GeometryKernelLayout m_layout{};
    StageRecordLayout m_records;
    std::optional<u32> m_primitive_id_location;
    GeometryStageInfo m_info{};
    u32 m_input_vertices{0};
    std::vector<Leaf> m_input_leaves;
    std::vector<Leaf> m_output_leaves;
    std::map<u32, u32> m_vertex_builtins;
    std::map<u32, u32> m_geometry_builtins;
    u32 m_primitive_id_output{0};
    u32 m_records_out{0}, m_indices_out{0};
    u32 m_total{0}, m_strip{0}, m_cursor{0}, m_vertex_base{0}, m_index_base{0};
    u32 m_emit{0}, m_end_primitive{0};
};

} // namespace

std::optional<GeometryStageInfo> reflect_geometry_stage(std::span<const u32> words, std::string_view entry,
                                                        std::string& failure) {
    return Rewriter(words, entry, Mode::Reflect, spv::ExecutionModelGeometry).reflect(failure);
}

std::optional<u32> vertex_output_location_end(std::span<const u32> words, std::string_view entry,
                                              std::string& failure) {
    return Rewriter(words, entry, Mode::Reflect, spv::ExecutionModelVertex).vertex_location_end(failure);
}

std::optional<FragmentPrimitiveIdUse> fragment_primitive_id_use(std::span<const u32> words, std::string_view entry) {
    if (words.size() < 5 || words[0] != spv::MagicNumber) return std::nullopt;
    // Input variables of the fragment entry point, their Locations (each
    // consumes as many as its type needs) and built-ins.
    std::vector<u32> interface;
    std::unordered_map<u32, u32> storage, location, builtin, result_type, constants;
    std::unordered_map<u32, std::pair<spv::Op, std::vector<u32>>> types;
    std::map<std::pair<u32, u32>, u32> member_location;
    for (usize at = 5; at < words.size();) {
        const u32 count = words[at] >> spv::WordCountShift;
        if (!count || at + count > words.size()) return std::nullopt;
        const auto op = static_cast<spv::Op>(words[at] & spv::OpCodeMask);
        const u32* x = &words[at];
        if (op == spv::OpEntryPoint && x[1] == spv::ExecutionModelFragment) {
            const char* name = reinterpret_cast<const char*>(x + 3);
            if (std::string_view(name, strnlen(name, (count - 3) * 4)) == entry) {
                const u32 n = string_words(x + 3, count - 3);
                interface.assign(x + 3 + n, x + count);
            }
        }
        if (op == spv::OpVariable && count >= 4) storage[x[2]] = x[3], result_type[x[2]] = x[1];
        if (op == spv::OpDecorate && count >= 4 && x[2] == spv::DecorationLocation) location[x[1]] = x[3];
        if (op == spv::OpDecorate && count >= 4 && x[2] == spv::DecorationBuiltIn) builtin[x[1]] = x[3];
        if (op == spv::OpMemberDecorate && count >= 5 && x[3] == spv::DecorationLocation) {
            member_location[{x[1], x[2]}] = x[4];
        }
        if (op == spv::OpConstant && count >= 4) constants[x[2]] = x[3];
        if (op >= spv::OpTypeVoid && op <= spv::OpTypeForwardPointer && count >= 2) {
            types[x[1]] = {op, std::vector<u32>(x + 2, x + count)};
        }
        at += count;
    }
    // Locations a type consumes (32-bit components: matrices one per
    // column, arrays one per element, structs the sum of their members).
    std::function<u32(u32)> locations = [&](u32 type) -> u32 {
        const auto t = types.find(type);
        if (t == types.end()) return 1;
        const auto& [op, operands] = t->second;
        if (op == spv::OpTypeArray && operands.size() >= 2) {
            const auto n = constants.find(operands[1]);
            return (n == constants.end() ? 1 : n->second) * locations(operands[0]);
        }
        if (op == spv::OpTypeMatrix) return operands[1];
        if (op == spv::OpTypeStruct) {
            u32 total = 0;
            for (const u32 member : operands) total += locations(member);
            return total;
        }
        return 1;
    };
    FragmentPrimitiveIdUse use;
    for (const u32 var : interface) {
        if (!storage.contains(var) || storage[var] != spv::StorageClassInput) continue;
        if (builtin.contains(var)) {
            if (builtin[var] == spv::BuiltInPrimitiveId) use.reads = true;
            continue;
        }
        const auto pointer = types.find(result_type[var]);
        const u32 ty = pointer == types.end() ? 0 : pointer->second.second[1];
        if (location.contains(var)) {
            use.free_location = std::max(use.free_location, location[var] + locations(ty));
        }
        for (const auto& [key, value] : member_location) {
            if (key.first == ty) use.free_location = std::max(use.free_location, value + 1);
        }
    }
    return use;
}

StageRewriteResult rewrite_vertex_as_capture_kernel(std::span<const u32> words, std::string_view entry,
                                                    const GeometryKernelLayout& layout) {
    return Rewriter(words, entry, Mode::VertexKernel, spv::ExecutionModelVertex).run(layout);
}

StageRewriteResult rewrite_vertex_as_capture_kernel(std::span<const u32> words, std::string_view entry,
                                                    u32 descriptor_set, const StageRecordLayout& records) {
    return Rewriter(words, entry, Mode::VertexKernel, spv::ExecutionModelVertex).run_capture(descriptor_set, records);
}

StageRewriteResult rewrite_geometry_as_kernel(std::span<const u32> words, std::string_view entry,
                                              const GeometryKernelLayout& layout) {
    return Rewriter(words, entry, Mode::GeometryKernel, spv::ExecutionModelGeometry).run(layout);
}

StageRewriteResult rewrite_geometry_as_passthrough_vertex(std::span<const u32> words, std::string_view entry,
                                                          const GeometryKernelLayout& layout,
                                                          std::optional<u32> primitive_id_location) {
    return Rewriter(words, entry, Mode::Passthrough, spv::ExecutionModelGeometry).run(layout, primitive_id_location);
}

StageRewriteResult rewrite_fragment_primitive_id(std::span<const u32> words, std::string_view entry, u32 location) {
    StageRewriteResult result;
    if (words.size() < 5 || words[0] != spv::MagicNumber) {
        result.failure = "not a SPIR-V module";
        return result;
    }
    // The PrimitiveId input of the entry point.
    std::vector<u32> interface;
    std::unordered_map<u32, u32> storage, builtin;
    for (usize at = 5; at < words.size();) {
        const u32 count = words[at] >> spv::WordCountShift;
        if (!count || at + count > words.size()) {
            result.failure = "truncated instruction stream";
            return result;
        }
        const auto op = static_cast<spv::Op>(words[at] & spv::OpCodeMask);
        const u32* x = &words[at];
        if (op == spv::OpEntryPoint && x[1] == spv::ExecutionModelFragment) {
            const char* name = reinterpret_cast<const char*>(x + 3);
            if (std::string_view(name, strnlen(name, (count - 3) * 4)) == entry) {
                const u32 n = string_words(x + 3, count - 3);
                interface.assign(x + 3 + n, x + count);
            }
        }
        if (op == spv::OpVariable && count >= 4) storage[x[2]] = x[3];
        if (op == spv::OpDecorate && count >= 4 && x[2] == spv::DecorationBuiltIn) builtin[x[1]] = x[3];
        at += count;
    }
    u32 target = 0;
    for (const u32 var : interface) {
        if (storage.contains(var) && storage[var] == spv::StorageClassInput && builtin.contains(var) &&
            builtin[var] == spv::BuiltInPrimitiveId) target = var;
    }
    if (!target) {
        result.words.assign(words.begin(), words.end());
        return result;
    }
    // BuiltIn PrimitiveId becomes Location `location`, Flat.
    std::vector<u32> out(words.begin(), words.begin() + 5);
    for (usize at = 5; at < words.size();) {
        const u32 count = words[at] >> spv::WordCountShift;
        const auto op = static_cast<spv::Op>(words[at] & spv::OpCodeMask);
        const u32* x = &words[at];
        if (op == spv::OpDecorate && x[1] == target && x[2] == spv::DecorationFlat) {
            // Added with the Location below.
        } else if (op == spv::OpDecorate && x[1] == target && x[2] == spv::DecorationBuiltIn) {
            out.insert(out.end(), {(4u << spv::WordCountShift) | spv::OpDecorate, target, spv::DecorationLocation,
                                   location, (3u << spv::WordCountShift) | spv::OpDecorate, target,
                                   spv::DecorationFlat});
        } else {
            out.insert(out.end(), x, x + count);
        }
        at += count;
    }
    result.words = std::move(out);
    return result;
}

} // namespace vitreo::graphics
