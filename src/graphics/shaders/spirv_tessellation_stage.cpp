// SPDX-License-Identifier: LGPL-2.1-only
#include "graphics/shaders/spirv_tessellation_stage.hpp"
#include "graphics/shaders/spirv_geometry_stage.hpp"
#include "graphics/shaders/spirv_stage_rewriter.hpp"

#include <GLSL.std.450.h>

/// @file spirv_tessellation_stage.cpp
/// @brief The tessellation stages as SPIR-V rewrites
///        (spirv_tessellation_stage.hpp).
///
/// Interface variables that live in records are not copied to private
/// arrays: every load from and store to one, wherever it is in the shader,
/// becomes an access to the slot it names, so a shader reads only what it
/// uses, and invocations see each other's outputs as the spec orders them.

namespace vitreo::graphics {
namespace {

using namespace spirv_stage;

class TessRewriter final : public StageRewriter {
public:
    TessRewriter(std::span<const u32> words, std::string_view entry, TessellationStage stage)
        : StageRewriter(words, entry,
                        stage == TessellationStage::Control ? spv::ExecutionModelTessellationControl
                                                            : spv::ExecutionModelTessellationEvaluation) {}

    std::optional<TessellationStageInfo> reflect(std::string& failure) {
        if (!scan() || !read_modes() || !plan()) {
            failure = m_result.failure;
            return std::nullopt;
        }
        return m_info;
    }

    StageRewriteResult run_control(u32 set, const TessellationLayout& layout) {
        m_buffer_set = set;
        m_layout = layout;
        if (!scan() || !read_modes() || !plan()) return std::move(m_result);
        build_control();
        m_entry_modes.push_back({spv::ExecutionModeLocalSize,
                                 layout.patches_per_group() * layout.modes.output_vertices, 1, 1});
        return assemble(spv::ExecutionModelGLCompute);
    }

    StageRewriteResult run_evaluation(u32 set, const TessellationLayout& layout, std::optional<u32> primitive_id_location,
                                      u32 locations) {
        m_buffer_set = set;
        m_layout = layout;
        m_primitive_id_location = primitive_id_location;
        if (!scan() || !read_modes() || !plan()) return std::move(m_result);
        if (layout.form == TessellationForm::Kernel) {
            if (locations < m_location_end) {
                fail("the record holds fewer Locations than the shader uses");
                return std::move(m_result);
            }
            m_output_record = StageRecordLayout::whole(locations);
            place_leaves(m_output_leaves, m_output_record);
        }
        build_evaluation();
        switch (layout.form) {
        case TessellationForm::Patch: {
            invariant_positions();
            const auto& modes = layout.modes;
            m_entry_modes.push_back({*modes.domain == TessDomain::Triangles ? static_cast<u32>(spv::ExecutionModeTriangles)
                                                                           : static_cast<u32>(spv::ExecutionModeQuads)});
            m_entry_modes.push_back({modes.spacing == TessSpacing::Equal ? static_cast<u32>(spv::ExecutionModeSpacingEqual)
                                     : modes.spacing == TessSpacing::FractionalEven
                                         ? static_cast<u32>(spv::ExecutionModeSpacingFractionalEven)
                                         : static_cast<u32>(spv::ExecutionModeSpacingFractionalOdd)});
            m_entry_modes.push_back({*modes.clockwise ? static_cast<u32>(spv::ExecutionModeVertexOrderCw)
                                                     : static_cast<u32>(spv::ExecutionModeVertexOrderCcw)});
            m_entry_modes.push_back({spv::ExecutionModeOutputVertices, modes.output_vertices});
            return assemble(spv::ExecutionModelTessellationEvaluation);
        }
        case TessellationForm::Vertex:
            return assemble(spv::ExecutionModelVertex);
        case TessellationForm::Kernel:
            m_entry_modes.push_back({spv::ExecutionModeLocalSize, kGsKernelLocalSize, 1, 1});
            return assemble(spv::ExecutionModelGLCompute);
        }
        return std::move(m_result);
    }

private:
    // ---- Reading the module ------------------------------------------------------------

    bool read_modes() {
        auto& modes = m_info.modes;
        for (const auto& [function, mode] : m_modes) {
            if (function != m_entry_function || mode.empty()) continue;
            switch (mode[0]) {
            case spv::ExecutionModeTriangles: modes.domain = TessDomain::Triangles; break;
            case spv::ExecutionModeQuads: modes.domain = TessDomain::Quads; break;
            case spv::ExecutionModeIsolines: modes.domain = TessDomain::Isolines; break;
            case spv::ExecutionModeSpacingEqual: modes.spacing = TessSpacing::Equal; break;
            case spv::ExecutionModeSpacingFractionalEven: modes.spacing = TessSpacing::FractionalEven; break;
            case spv::ExecutionModeSpacingFractionalOdd: modes.spacing = TessSpacing::FractionalOdd; break;
            case spv::ExecutionModeVertexOrderCw: modes.clockwise = true; break;
            case spv::ExecutionModeVertexOrderCcw: modes.clockwise = false; break;
            case spv::ExecutionModePointMode: modes.point_mode = true; break;
            case spv::ExecutionModeOutputVertices:
                if (mode.size() < 2 || !mode[1] || mode[1] > 32) return fail_bool("OutputVertices past maxTessellationPatchSize");
                modes.output_vertices = mode[1];
                break;
            default: break;
            }
        }
        return true;
    }

    bool decorated(u32 id, u32 decoration) const {
        const auto found = m_decorations.find(id);
        return found != m_decorations.end() &&
               std::find(found->second.begin(), found->second.end(), decoration) != found->second.end();
    }

    /// The type of one element of @p var past its arrays.
    u32 element_type(u32 var) const {
        u32 type = pointee(var);
        while (type && m_types.at(type).op == spv::OpTypeArray) type = m_types.at(type).operands[0];
        return type;
    }

    /// Position is the same in every pipeline with this shader, as
    /// VertexPullLayout::invariant_position has it for the others.
    void invariant_positions() {
        for (const auto& leaf : m_output_leaves) {
            if (leaf.builtin != spv::BuiltInPosition) continue;
            const auto direct = m_builtin.find(leaf.var);
            if (direct != m_builtin.end()) {
                if (!decorated(leaf.var, spv::DecorationInvariant)) {
                    put(m_annotations, spv::OpDecorate, {leaf.var, spv::DecorationInvariant});
                }
                continue;
            }
            const u32 block = element_type(leaf.var);
            for (const auto& [member, builtin] : m_member_builtin) {
                if (member.first != block || builtin != spv::BuiltInPosition) continue;
                put(m_annotations, spv::OpMemberDecorate, {block, member.second, spv::DecorationInvariant});
            }
        }
    }

    static bool level_builtin(u32 builtin) {
        return builtin == spv::BuiltInTessLevelOuter || builtin == spv::BuiltInTessLevelInner;
    }

    /// Whether @p var is one of the patch, not one element per vertex.
    bool per_patch(u32 var) const {
        if (decorated(var, spv::DecorationPatch)) return true;
        if (const auto b = m_builtin.find(var); b != m_builtin.end()) return level_builtin(b->second);
        const u32 type = element_type(var);
        const auto& t = m_types.at(type);
        for (u32 member = 0; t.op == spv::OpTypeStruct && member < t.operands.size(); ++member) {
            if (m_member_patch.contains({type, member})) return true;
            const auto b = m_member_builtin.find({type, member});
            if (b != m_member_builtin.end() && level_builtin(b->second)) return true;
        }
        return false;
    }

    /// 32-bit interface Locations @p type takes (spec "Location
    /// Assignment").
    u32 locations_of(u32 type) const {
        const auto& t = m_types.at(type);
        switch (t.op) {
        case spv::OpTypeArray: return array_length(t).value_or(1) * locations_of(t.operands[0]);
        case spv::OpTypeMatrix: return t.operands[1];
        case spv::OpTypeStruct: {
            u32 total = 0;
            for (const u32 member : t.operands) total += locations_of(member);
            return total;
        }
        default: return 1;
        }
    }

    /// Where records an interface variable's elements live.
    enum class Space : u8 { Inputs, Vertices, Patch, Levels };

    /// A place in an interface variable while its indices are followed.
    struct Node {
        u32 type{0};
        Space space{Space::Inputs};
        bool per_vertex{false};  // the vertex index comes next
        u32 builtin{~0u};
        std::optional<u32> location;
        u32 component{0};
        u32 slot{0};           // constant part, past the location's or built-in's
        u32 offset{0};         // id of the dynamic part, 0 for none
        u32 component_id{0};   // id of a dynamic component, 0 for none
        bool outside{false};   // past the patch's vertices: undefined
    };

    Node root(u32 var) const {
        Node node;
        node.type = pointee(var);
        node.per_vertex = !per_patch(var);
        const bool own = m_model == spv::ExecutionModelTessellationControl &&
                         m_variable_storage.at(var) == spv::StorageClassInput;
        node.space = own ? Space::Inputs : node.per_vertex ? Space::Vertices : Space::Patch;
        if (const auto b = m_builtin.find(var); b != m_builtin.end()) node.builtin = b->second;
        if (const auto l = m_location.find(var); l != m_location.end()) node.location = l->second;
        if (const auto c = m_component.find(var); c != m_component.end()) node.component = c->second;
        return node;
    }

    /// Vertices the records of @p space hold per patch.
    u32 vertices_of(Space space) const {
        return space == Space::Inputs ? m_layout.patch_control_points : m_layout.modes.output_vertices;
    }
    const StageRecordLayout& record_of(Space space) const {
        return space == Space::Inputs ? m_layout.control_inputs
               : space == Space::Patch ? m_layout.patch_outputs
                                       : m_layout.vertex_outputs;
    }

    Node member_of(Node node, u32 member) const {
        const u32 type = node.type;
        const auto& t = m_types.at(type);
        if (const auto b = m_member_builtin.find({type, member}); b != m_member_builtin.end()) {
            node.builtin = b->second;
        } else if (const auto l = m_member_location.find({type, member}); l != m_member_location.end()) {
            node.location = l->second;
        } else {
            // A member without a Location follows the one before it.
            u32 from = 0;
            for (u32 m = 0; m < member; ++m) {
                if (const auto e = m_member_location.find({type, m}); e != m_member_location.end()) {
                    node.location = e->second;
                    from = m;
                }
            }
            u32 at = node.location.value_or(0);
            for (u32 m = from; m < member; ++m) at += locations_of(t.operands[m]);
            if (node.location) node.location = at;
        }
        if (const auto c = m_member_component.find({type, member}); c != m_member_component.end()) {
            node.component = c->second;
        }
        node.type = t.operands[member];
        return node;
    }

    /// The element @p index (a constant) of @p node.
    Node child(Node node, u32 index) const {
        const auto& t = m_types.at(node.type);
        if (node.per_vertex) {
            node.per_vertex = false;
            node.outside = index >= vertices_of(node.space);
            node.slot += index * record_of(node.space).slots();
            node.type = t.operands[0];
            return node;
        }
        switch (t.op) {
        case spv::OpTypeStruct: return member_of(node, index);
        case spv::OpTypeArray:
            if (node.builtin != ~0u) {
                node.slot += index / 4;
                node.component += index % 4;
            } else if (node.location) {
                *node.location += index * locations_of(t.operands[0]);
            }
            break;
        case spv::OpTypeMatrix:
            if (node.location) *node.location += index;
            break;
        default:  // a vector
            node.component += index;
            break;
        }
        node.type = t.operands[0];
        return node;
    }

    /// The element of @p node at the index @p id.
    Node index_into(const Node& node, u32 id) {
        if (const auto constant = m_constant_value.find(id); constant != m_constant_value.end()) {
            return child(node, constant->second);
        }
        const u32 index = m_result_type.at(id) == t_uint() ? id : op1(spv::OpBitcast, t_uint(), id);
        const auto& t = m_types.at(node.type);
        Node next = child(node, 0);
        const auto offset = [&](u32 slots) {
            const u32 part = slots == 1 ? index : mul(index, c_uint(slots));
            next.offset = next.offset ? add(next.offset, part) : part;
        };
        if (node.per_vertex) {
            offset(record_of(node.space).slots());
        } else if (t.op == spv::OpTypeArray && node.builtin != ~0u) {
            const u32 part = op2(spv::OpShiftRightLogical, t_uint(), index, c_uint(2));
            next.offset = next.offset ? add(next.offset, part) : part;
            next.component_id = op2(spv::OpBitwiseAnd, t_uint(), index, c_uint(3));
        } else if (t.op == spv::OpTypeArray) {
            offset(locations_of(t.operands[0]));
        } else if (t.op == spv::OpTypeMatrix) {
            offset(1);
        } else {
            next.component_id = node.component ? add(index, c_uint(node.component)) : index;
        }
        return next;
    }

    /// Reads @p node's Locations or built-in into @p reads.
    void note_read(const Node& node, TessellationReads& reads) const {
        const auto& t = m_types.at(node.type);
        if (node.per_vertex) return note_read(child(node, 0), reads);
        if (t.op == spv::OpTypeStruct && node.builtin == ~0u) {
            for (u32 member = 0; member < t.operands.size(); ++member) note_read(child(node, member), reads);
            return;
        }
        if (node.builtin != ~0u) {
            switch (node.builtin) {
            case spv::BuiltInPosition: reads.position = true; break;
            case spv::BuiltInPointSize: reads.misc = true; break;
            case spv::BuiltInClipDistance: reads.clip = true; break;
            case spv::BuiltInCullDistance: reads.cull = true; break;
            case spv::BuiltInTessLevelOuter: case spv::BuiltInTessLevelInner: reads.levels = true; break;
            default: break;
            }
            return;
        }
        if (!node.location) return;
        auto& locations = node.space == Space::Patch ? reads.patch_locations : reads.vertex_locations;
        for (u32 i = 0; i < locations_of(node.type); ++i) {
            const u32 location = *node.location + i;
            const auto at = std::lower_bound(locations.begin(), locations.end(), location);
            if (at == locations.end() || *at != location) locations.insert(at, location);
        }
    }

    /// The part of the variable @p chain is known to stay in: its constant
    /// indices up to the first dynamic one past the vertex.
    Node known_part(const Chain& chain) const {
        Node node = root(chain.var);
        for (const u32 id : chain.indices) {
            const auto constant = m_constant_value.find(id);
            if (constant == m_constant_value.end() && !node.per_vertex) break;
            const auto& t = m_types.at(node.type);
            // Below a Location (a vector's components) nothing narrows.
            if (!node.per_vertex && t.op != spv::OpTypeStruct && t.op != spv::OpTypeArray) break;
            node = child(node, constant == m_constant_value.end() ? 0u : constant->second);
        }
        return node;
    }

    bool in_records(u32 var) const { return m_recorded.contains(var); }

    bool plan() {
        for (const auto& inst : m_insts) {
            const u32* x = w(inst);
            if (inst.op == spv::OpMemberDecorate && inst.count >= 4 && x[3] == spv::DecorationPatch) {
                m_member_patch.insert({x[1], x[2]});
            }
            if (inst.op == spv::OpExtInstImport && inst.count >= 3) {
                const char* name = reinterpret_cast<const char*>(x + 2);
                if (std::string_view(name, strnlen(name, (inst.count - 2) * 4)) == "GLSL.std.450") m_glsl = x[1];
            }
        }
        const bool control = m_model == spv::ExecutionModelTessellationControl;
        for (const u32 var : interface_of(spv::StorageClassInput)) {
            const auto b = m_builtin.find(var);
            if (b != m_builtin.end()) {
                switch (b->second) {
                case spv::BuiltInPrimitiveId: case spv::BuiltInPatchVertices: case spv::BuiltInDeviceIndex:
                    m_scalars[var] = b->second;
                    m_replaced.insert(var);
                    continue;
                case spv::BuiltInInvocationId:
                    if (!control) return fail_bool("InvocationId outside a control shader");
                    m_scalars[var] = b->second;
                    m_replaced.insert(var);
                    continue;
                case spv::BuiltInTessCoord:
                    m_tess_coord = var;
                    if (m_layout.form != TessellationForm::Patch) m_replaced.insert(var);
                    continue;
                case spv::BuiltInPosition: case spv::BuiltInPointSize: case spv::BuiltInClipDistance:
                case spv::BuiltInCullDistance: case spv::BuiltInTessLevelOuter: case spv::BuiltInTessLevelInner:
                    break;
                default:
                    return fail_bool("a tessellation input built-in this device does not offer");
                }
            }
            if (!record_variable(var)) return false;
        }
        for (const u32 var : interface_of(spv::StorageClassOutput)) {
            if (control) {
                if (!record_variable(var)) return false;
                continue;
            }
            // The evaluation shader's outputs: the next stage's.
            if (!collect(var, 0, m_output_leaves)) return false;
            if (m_layout.form == TessellationForm::Kernel) {
                m_replaced.insert(var);
                note_block_types(var);
            }
        }
        if (m_layout.form == TessellationForm::Kernel) {
            // No interface is left: what gl_in and gl_out are made of is
            // plain memory on both sides, so that the two alike (gl_PerVertex)
            // stay alike.
            for (const u32 var : m_recorded) note_block_types(var);
        }
        for (const auto& leaf : m_output_leaves) {
            if (leaf.builtin == spv::BuiltInPointSize && written(leaf)) m_info.writes_point_size = true;
        }
        m_info.output_location_end = m_location_end;

        for (const auto& inst : m_insts) {
            const u32* x = w(inst);
            const u32 source = inst.op == spv::OpLoad && inst.count >= 4         ? x[3]
                               : inst.op == spv::OpCopyMemory && inst.count >= 3 ? x[2]
                                                                                 : 0;
            const auto chain = source ? m_chains.find(source) : m_chains.end();
            if (chain == m_chains.end() || !in_records(chain->second.var)) continue;
            const bool output = m_variable_storage.at(chain->second.var) == spv::StorageClassOutput;
            note_read(known_part(chain->second), output ? m_info.outputs : m_info.inputs);
            // A value of a block type is no longer an interface block.
            u32 type = m_types.at(m_result_type.at(source)).operands[1];
            while (m_types.at(type).op == spv::OpTypeArray) type = m_types.at(type).operands[0];
            if (m_types.at(type).op == spv::OpTypeStruct) m_block_types.insert(type);
        }
        return true;
    }

    /// Checks that a record can hold @p var and marks it as living there.
    bool record_variable(u32 var) {
        const u32 type = pointee(var);
        if (!type) return fail_bool("interface variable type");
        if (!per_patch(var) && (m_types.at(type).op != spv::OpTypeArray || !array_length(m_types.at(type)))) {
            return fail_bool("a per-vertex tessellation variable that is not an array");
        }
        Node node = root(var);
        if (node.per_vertex) node = child(node, 0);
        if (!recordable(node)) return false;
        m_recorded.insert(var);
        m_replaced.insert(var);
        return true;
    }
    bool recordable(const Node& node) {
        const auto& t = m_types.at(node.type);
        if (node.builtin != ~0u) {
            const bool known = level_builtin(node.builtin) ||
                               builtin_place(StageRecordLayout::whole(0), node.builtin).has_value();
            return known || fail_bool("a tessellation built-in this device does not offer");
        }
        if (t.op == spv::OpTypeStruct) {
            for (u32 member = 0; member < t.operands.size(); ++member) {
                if (!recordable(member_of(node, member))) return false;
            }
            return true;
        }
        if (t.op == spv::OpTypeArray || t.op == spv::OpTypeMatrix) {
            if (t.op == spv::OpTypeArray && !array_length(t)) return fail_bool("an interface array without a constant length");
            return recordable(child(node, 0));
        }
        const auto shape = shape_of(node.type);
        if (!shape) return fail_bool("an interface variable of a non-numeric type");
        // 16- and 64-bit interface components need storageInputOutput16 /
        // shaderFloat64, neither offered.
        if (shape->width != 32) return fail_bool("an interface component that is not 32-bit");
        if (!node.location) return fail_bool("an interface variable without a Location");
        if (node.component + shape->count > 4) return fail_bool("an interface Component range past w");
        return true;
    }

    bool dropped(u32 id) const override { return m_recorded.contains(id); }

    // ---- Accesses to records --------------------------------------------------------------

    struct Slot {
        bool held{false};
        bool shared{false};  // Workgroup memory (a control shader's levels)
        u32 index{0};        // id
        u32 component{0};
    };

    Slot slot_of(const Node& node) {
        Slot at;
        if (node.outside) return at;
        u32 constant = node.slot;
        u32 base = node.space == Space::Inputs ? m_input_base : m_patch_base;
        at.component = node.component;
        if (level_builtin(node.builtin)) {
            constant += node.builtin == spv::BuiltInTessLevelInner ? 1u : 0u;
            if (m_model == spv::ExecutionModelTessellationControl) {
                at.shared = true;
                base = m_level_base;
            } else {
                if (!m_layout.levels) return at;
                constant += m_layout.levels_slot();
            }
        } else {
            const auto& record = record_of(node.space);
            if (node.builtin != ~0u) {
                const auto place = builtin_place(record, node.builtin);
                if (!place) return at;
                constant += place->first;
                at.component += place->second;
            } else {
                const auto slot = record.location_slot(*node.location);
                if (!slot) return at;
                constant += *slot;
            }
            if (node.space == Space::Patch) constant += m_layout.patch_record_slot();
        }
        at.held = true;
        at.index = load(t_uint(), base);
        if (constant) at.index = add(at.index, c_uint(constant));
        if (node.offset) at.index = add(at.index, node.offset);
        return at;
    }
    u32 slot_buffer_of(Space space) {
        return space == Space::Inputs ? slot_buffer(kGsBindingRecordsIn, false)
                                      : slot_buffer(kTessBindingPatches,
                                                    m_model == spv::ExecutionModelTessellationControl);
    }
    u32 pointer_to(const Node& node, const Slot& at) {
        if (!at.shared) return slot_pointer(slot_buffer_of(node.space), at.index);
        const u32 id = fresh();
        put(*m_code, spv::OpAccessChain,
            {t_ptr(spv::StorageClassWorkgroup, t_vec(t_uint(), 4)), id, m_levels, at.index});
        return id;
    }
    u32 component_pointer(const Node& node, const Slot& at, u32 component) {
        const u32 slot = pointer_to(node, at);
        const u32 id = fresh();
        const u32 ty = at.shared ? t_ptr(spv::StorageClassWorkgroup, t_uint()) : buffer_type(true).word;
        put(*m_code, spv::OpAccessChain, {ty, id, slot, component});
        return id;
    }

    /// The members or elements of @p node's type (a vector counts as one).
    u32 parts_of(const Node& node) const {
        const auto& t = m_types.at(node.type);
        switch (t.op) {
        case spv::OpTypeStruct: return static_cast<u32>(t.operands.size());
        case spv::OpTypeArray: return array_length(t).value_or(0);
        case spv::OpTypeMatrix: return t.operands[1];
        default: return 0;
        }
    }

    bool holds_array(u32 type) const {
        const auto& t = m_types.at(type);
        return t.op == spv::OpTypeArray ||
               (t.op == spv::OpTypeStruct &&
                std::any_of(t.operands.begin(), t.operands.end(), [&](u32 member) { return holds_array(member); }));
    }

    /// Stores what @p node holds at @p pointer, private memory of its type.
    void load_into(const Node& node, u32 pointer) {
        const u32 parts = parts_of(node);
        for (u32 i = 0; i < parts; ++i) {
            const Node part = child(node, i);
            const u32 id = fresh();
            put(*m_code, spv::OpAccessChain,
                {t_ptr(spv::StorageClassPrivate, part.type), id, pointer, c_uint(i)});
            load_into(part, id);
        }
        if (!parts) store(pointer, load_node(node));
    }

    /// The value of @p node, as the id @p wanted if one is given. An array
    /// must get its id where it is made: Metal's language has no array
    /// values, so a copy of one (OpCopyObject) or an array inside another
    /// composite's initializer does not translate.
    u32 load_node(const Node& node, u32 wanted = 0) {
        if (const u32 parts = parts_of(node)) {
            const u32 id = wanted ? wanted : fresh();
            bool nested = false;
            for (u32 i = 0; i < parts && !nested; ++i) nested = holds_array(child(node, i).type);
            if (nested) {
                const u32 whole = private_var(node.type);
                load_into(node, whole);
                put(*m_code, spv::OpLoad, {node.type, id, whole});
                return id;
            }
            std::vector<u32> operands{node.type, id};
            for (u32 i = 0; i < parts; ++i) operands.push_back(load_node(child(node, i)));
            put_v(*m_code, spv::OpCompositeConstruct, operands);
            return id;
        }
        if (wanted) {
            put(*m_code, spv::OpCopyObject, {node.type, wanted, load_node(node)});
            return wanted;
        }
        // What the shader writes nowhere is undefined (spec "Interface
        // Matching"): 0.
        const Slot at = slot_of(node);
        if (!at.held) return c_null(node.type);
        const auto shape = *shape_of(node.type);
        if (node.component_id) {
            const u32 bits = load(t_uint(), component_pointer(node, at, node.component_id));
            return shape.scalar == t_uint() ? bits : op1(spv::OpBitcast, node.type, bits);
        }
        const u32 value = load(t_vec(t_uint(), 4), pointer_to(node, at));
        return unpack(value, at.component, shape.count, node.type, shape.scalar);
    }

    void store_node(const Node& node, u32 value) {
        if (const u32 parts = parts_of(node)) {
            for (u32 i = 0; i < parts; ++i) {
                const Node part = child(node, i);
                const u32 element = fresh();
                put(*m_code, spv::OpCompositeExtract, {part.type, element, value, i});
                store_node(part, element);
            }
            return;
        }
        const Slot at = slot_of(node);
        if (!at.held) return;  // nothing reads it
        const auto shape = *shape_of(node.type);
        const u32 bits = shape.scalar == t_uint() ? value : op1(spv::OpBitcast, t_vec(t_uint(), shape.count), value);
        if (node.component_id) {
            store(component_pointer(node, at, node.component_id), bits);
        } else if (shape.count == 4) {
            store(pointer_to(node, at), bits);
        } else {
            for (u32 c = 0; c < shape.count; ++c) {
                u32 part = bits;
                if (shape.count > 1) {
                    part = fresh();
                    put(*m_code, spv::OpCompositeExtract, {t_uint(), part, bits, c});
                }
                store(component_pointer(node, at, c_uint(at.component + c)), part);
            }
        }
    }

    Node node_of(const Chain& chain) {
        Node node = root(chain.var);
        for (const u32 id : chain.indices) node = index_into(node, id);
        return node;
    }

    bool rewrite_instruction(const Inst& inst, const u32* x) override {
        const auto recorded = [&](u32 pointer) -> const Chain* {
            const auto chain = m_chains.find(pointer);
            return chain != m_chains.end() && in_records(chain->second.var) ? &chain->second : nullptr;
        };
        switch (inst.op) {
        case spv::OpLoad:
            if (const Chain* chain = recorded(x[3])) {
                load_node(node_of(*chain), x[2]);
                return true;
            }
            return false;
        case spv::OpStore:
            if (const Chain* chain = recorded(x[1])) {
                store_node(node_of(*chain), x[2]);
                return true;
            }
            return false;
        case spv::OpCopyMemory: {
            const Chain* const target = recorded(x[1]);
            const Chain* const source = recorded(x[2]);
            if (!target && !source) return false;
            const u32 type = m_types.at(m_result_type.at(x[2])).operands[1];
            const u32 value = source ? load_node(node_of(*source)) : load(type, x[2]);
            if (target) {
                store_node(node_of(*target), value);
            } else {
                store(x[1], value);
            }
            return true;
        }
        case spv::OpControlBarrier:
            // The patch's invocations are threads of one threadgroup, and
            // what they share is their outputs (spec "Tessellation Control
            // Shader Execution").
            if (m_model != spv::ExecutionModelTessellationControl) return false;
            barrier();
            return true;
        case spv::OpMemoryBarrier:
            if (m_model != spv::ExecutionModelTessellationControl) return false;
            put(*m_code, spv::OpMemoryBarrier, {c_uint(spv::ScopeWorkgroup), c_uint(kPatchMemory)});
            return true;
        default:
            return false;
        }
    }

    static constexpr u32 kPatchMemory = u32{spv::MemorySemanticsAcquireReleaseMask} |
                                        u32{spv::MemorySemanticsUniformMemoryMask} |
                                        u32{spv::MemorySemanticsWorkgroupMemoryMask};
    void barrier() {
        const u32 workgroup = c_uint(spv::ScopeWorkgroup);
        put(*m_code, spv::OpControlBarrier, {workgroup, workgroup, c_uint(kPatchMemory)});
    }

    // ---- The new entry functions -------------------------------------------------------------

    u32 c_float(float value) {
        u32 bits;
        std::memcpy(&bits, &value, sizeof(bits));
        const auto key = std::make_pair(t_float(), bits);
        if (const auto found = m_constants.find(key); found != m_constants.end()) return found->second;
        const u32 id = fresh();
        put(m_decls, spv::OpConstant, {t_float(), id, bits});
        m_constants[key] = id;
        return id;
    }
    u32 t_float() { return type(spv::OpTypeFloat, {32}); }
    u32 glsl(u32 instruction, u32 ty, std::initializer_list<u32> operands) {
        if (!m_glsl) {
            m_glsl = fresh();
            m_import_glsl = m_glsl;
        }
        const u32 id = fresh();
        std::vector<u32> all{ty, id, m_glsl, instruction};
        all.insert(all.end(), operands.begin(), operands.end());
        put_v(*m_code, spv::OpExtInst, all);
        return id;
    }
    u32 land(u32 a, u32 b) { return op2(spv::OpLogicalAnd, t_bool(), a, b); }
    u32 lor(u32 a, u32 b) { return op2(spv::OpLogicalOr, t_bool(), a, b); }
    u32 sub(u32 a, u32 b) { return op2(spv::OpISub, t_uint(), a, b); }

    void set_scalars(u32 primitive_id, u32 patch_vertices, u32 invocation) {
        for (const auto& [var, builtin] : m_scalars) {
            store_scalar(var, builtin == spv::BuiltInPrimitiveId    ? primitive_id
                              : builtin == spv::BuiltInPatchVertices ? patch_vertices
                              : builtin == spv::BuiltInInvocationId  ? invocation
                                                                     : c_uint(0));  // DeviceIndex: one device
        }
    }

    void build_control() {
        const u32 vertices = m_layout.modes.output_vertices;
        const u32 per_group = m_layout.patches_per_group();
        const u32 assembly = word_buffer(kGsBindingAssembly, false);
        m_input_base = private_var(t_uint());
        m_patch_base = private_var(t_uint());
        m_level_base = private_var(t_uint());
        const u32 levels = type(spv::OpTypeArray, {t_vec(t_uint(), 4), c_uint(per_group * 2)});
        m_levels = fresh();
        put(m_decls, spv::OpVariable, {t_ptr(spv::StorageClassWorkgroup, levels), m_levels, spv::StorageClassWorkgroup});
        if (m_version >= 0x00010400u) m_added_interface.push_back(m_levels);

        m_code = &m_functions;
        m_new_entry = begin_function();
        const u32 thread = thread_index();
        const u32 patch = op2(spv::OpUDiv, t_uint(), thread, c_uint(vertices));
        const u32 invocation = op2(spv::OpUMod, t_uint(), thread, c_uint(vertices));
        const u32 patches = load_word(assembly, c_uint(kTessHeadPatches));
        const u32 inside = op2(spv::OpULessThan, t_bool(), patch, patches);
        // The last threadgroup's patches past the draw's run a copy of its
        // last one (every thread must reach the shader's barriers) into
        // blocks of their own, which nothing reads.
        const u32 source = select(t_uint(), inside, patch, sub(patches, c_uint(1)));
        store(m_input_base, mul(source, c_uint(m_layout.patch_control_points * m_layout.control_inputs.slots())));
        store(m_patch_base, mul(patch, c_uint(m_layout.patch_slots())));
        store(m_level_base, mul(op2(spv::OpUMod, t_uint(), patch, c_uint(per_group)), c_uint(2)));
        const u32 per_instance = load_word(assembly, c_uint(kTessHeadPatchesPerInstance));
        set_scalars(op2(spv::OpUMod, t_uint(), source, per_instance), c_uint(m_layout.patch_control_points), invocation);
        call(m_entry_function);
        if (vertices > 1) barrier();
        const u32 finish = label(), done = label();
        branch_if(land(inside, op2(spv::OpIEqual, t_bool(), invocation, c_uint(0))), finish, done, done);
        begin_block(finish);
        build_factors(patch);
        branch(done);
        begin_block(done);
        end_function();
    }

    /// The patch's levels as the tessellator takes them (spec "Tessellator
    /// Patch Discard", "Tessellator Spacing"): a relevant outer level that
    /// is not above 0, or NaN, discards the patch; levels are clamped to
    /// the spacing's range; an inner level of 1 beside a level above 1 is
    /// taken as 1 + epsilon.
    void build_factors(u32 patch) {
        const auto& modes = m_layout.modes;
        const TessDomain domain = *modes.domain;
        const u32 outer_count = domain == TessDomain::Triangles ? 3 : domain == TessDomain::Quads ? 4 : 2;
        const u32 inner_count = domain == TessDomain::Triangles ? 1 : domain == TessDomain::Quads ? 2 : 0;
        const u32 uvec4 = t_vec(t_uint(), 4);
        std::array<u32, 2> slots{};
        for (u32 s = 0; s < 2; ++s) {
            const u32 pointer = fresh();
            put(*m_code, spv::OpAccessChain, {t_ptr(spv::StorageClassWorkgroup, uvec4), pointer, m_levels,
                                              add(load(t_uint(), m_level_base), c_uint(s))});
            slots[s] = load(uvec4, pointer);
        }
        if (m_layout.levels) {
            // The evaluation shader reads the levels as written.
            const u32 at = add(load(t_uint(), m_patch_base), c_uint(m_layout.levels_slot()));
            const u32 patches = slot_buffer(kTessBindingPatches, true);
            store(slot_pointer(patches, at), slots[0]);
            store(slot_pointer(patches, add(at, c_uint(1))), slots[1]);
        }
        const auto range = [&](TessSpacing spacing) {
            return spacing == TessSpacing::Equal           ? std::pair{1.0f, 64.0f}
                   : spacing == TessSpacing::FractionalEven ? std::pair{2.0f, 64.0f}
                                                            : std::pair{1.0f, 63.0f};
        };
        const auto spacing_of = [&](u32 outer) {
            // The number of isolines is spaced equally whatever the mode.
            return domain == TessDomain::Isolines && outer == 0 ? TessSpacing::Equal : *modes.spacing;
        };
        const auto clamp = [&](u32 value, TessSpacing spacing) {
            const auto [low, high] = range(spacing);
            return glsl(GLSLstd450FClamp, t_float(), {value, c_float(low), c_float(high)});
        };
        // Above 0 and not NaN, on the bits: 1 to +infinity.
        const auto positive = [&](u32 bits) {
            return op2(spv::OpULessThan, t_bool(), sub(bits, c_uint(1)), c_uint(0x7F800000u));
        };
        std::vector<u32> outer, inner;
        u32 alive = 0;
        for (u32 i = 0; i < outer_count; ++i) {
            const u32 bits = unpack(slots[0], i, 1, t_uint(), t_uint());
            const u32 above = positive(bits);
            alive = alive ? land(alive, above) : above;
            outer.push_back(clamp(op1(spv::OpBitcast, t_float(), bits), spacing_of(i)));
        }
        for (u32 i = 0; i < inner_count; ++i) {
            const u32 bits = unpack(slots[1], i, 1, t_uint(), t_uint());
            const u32 value = op1(spv::OpBitcast, t_float(), select(t_uint(), positive(bits), bits, c_uint(0)));
            inner.push_back(clamp(value, *modes.spacing));
        }
        if (inner_count && *modes.spacing != TessSpacing::FractionalEven) {
            u32 split = 0;
            for (const auto* list : {&outer, &inner}) {
                for (const u32 level : *list) {
                    const u32 above = op2(spv::OpFOrdGreaterThan, t_bool(), level, c_float(1.0f));
                    split = split ? lor(split, above) : above;
                }
            }
            // The next half-precision value; a whole segment more once
            // rounded.
            const u32 raised = select(t_float(), split, c_float(1.0009765625f), c_float(1.0f));
            for (u32& level : inner) level = glsl(GLSLstd450FMax, t_float(), {level, raised});
        }
        const u32 factors = word_buffer(kTessBindingFactors, true);
        const u32 words = m_layout.factor_words();
        const u32 at = mul(patch, c_uint(words));
        std::vector<u32> all = outer;
        all.insert(all.end(), inner.begin(), inner.end());
        const bool half = m_layout.form == TessellationForm::Patch;
        const u32 vec2 = t_vec(t_float(), 2);
        for (u32 i = 0; i < words; ++i) {
            u32 bits = 0;
            if (half) {
                const u32 pair = fresh();
                put(*m_code, spv::OpCompositeConstruct, {vec2, pair, all[2 * i], all[2 * i + 1]});
                bits = glsl(GLSLstd450PackHalf2x16, t_uint(), {pair});
            } else {
                bits = op1(spv::OpBitcast, t_uint(), all[i]);
            }
            store_word(factors, add(at, c_uint(i)), select(t_uint(), alive, bits, c_uint(0)));
        }
        build_statistics(alive, outer, inner);
    }

    u32 unpack_float(u32 vec2) {
        const u32 id = fresh();
        put(*m_code, spv::OpCompositeExtract, {t_float(), id, vec2, 0});
        return id;
    }

    /// The segments the tessellator divides a clamped level into.
    u32 segments(u32 level, TessSpacing spacing) {
        if (m_layout.form == TessellationForm::Patch) {
            // Metal's tessellator takes the level in half precision.
            const u32 pair = fresh();
            const u32 vec2 = t_vec(t_float(), 2);
            put(*m_code, spv::OpCompositeConstruct, {vec2, pair, level, level});
            level = unpack_float(glsl(GLSLstd450UnpackHalf2x16, vec2, {glsl(GLSLstd450PackHalf2x16, t_uint(), {pair})}));
        }
        const auto ceil = [&](u32 value) {
            return op1(spv::OpConvertFToU, t_uint(), glsl(GLSLstd450Ceil, t_float(), {value}));
        };
        if (spacing == TessSpacing::Equal) return ceil(level);
        const u32 one = c_uint(1);
        const u32 shifted = spacing == TessSpacing::FractionalOdd ? op2(spv::OpFSub, t_float(), level, c_float(1.0f)) : level;
        const u32 even = op2(spv::OpShiftLeftLogical, t_uint(), ceil(op2(spv::OpFMul, t_float(), shifted, c_float(0.5f))), one);
        return spacing == TessSpacing::FractionalOdd ? add(even, one) : even;
    }

    /// Adds the patch, the points and the primitives its levels make to the
    /// statistics record (spec "Primitive Generation": concentric rings; an
    /// inner triangle of m segments a side has floor(3 m^2 / 2) triangles).
    void build_statistics(u32 alive, const std::vector<u32>& outer, const std::vector<u32>& inner) {
        const auto& modes = m_layout.modes;
        const u32 params = word_buffer(kGsBindingParams, false);
        const u32 flags = load_word(params, c_uint(kGsParamStatistics));
        const u32 count = label(), counted = label();
        branch_if(op2(spv::OpINotEqual, t_bool(), flags, c_uint(0)), count, counted, counted);
        begin_block(count);
        const u32 one = c_uint(1), two = c_uint(2), three = c_uint(3);
        const u32 one_half = c_uint(1);
        u32 points = 0, primitives = 0;
        if (*modes.domain == TessDomain::Isolines) {
            const u32 lines = segments(outer[0], TessSpacing::Equal);
            const u32 along = segments(outer[1], *modes.spacing);
            points = mul(lines, add(along, one));
            primitives = mul(lines, along);
        } else {
            u32 edge = 0;
            for (const u32 level : outer) {
                const u32 n = segments(level, *modes.spacing);
                edge = edge ? add(edge, n) : n;
            }
            const u32 n = segments(inner[0], *modes.spacing);
            // A single segment everywhere is the undivided patch.
            const u32 whole = op2(spv::OpIEqual, t_bool(), n, one);
            if (*modes.domain == TessDomain::Triangles) {
                const u32 m = sub(n, two);
                const u32 square = mul(m, m);
                const u32 triangles = add(add(edge, mul(three, m)),
                                          op2(spv::OpShiftRightLogical, t_uint(), mul(three, square), one_half));
                // Rings of 3m, 3(m - 2), ... points, and the centre.
                const u32 odd = op2(spv::OpBitwiseAnd, t_uint(), m, one);
                const u32 h = op2(spv::OpShiftRightLogical, t_uint(), add(m, one), one_half);
                const u32 rings_odd = mul(three, mul(h, h));
                const u32 rings_even = add(mul(three, mul(h, add(h, one))), one);
                const u32 is_odd = op2(spv::OpINotEqual, t_bool(), odd, c_uint(0));
                points = select(t_uint(), whole, three,
                                add(edge, select(t_uint(), is_odd, rings_odd, rings_even)));
                primitives = select(t_uint(), whole, one, triangles);
            } else {
                const u32 v = segments(inner[1], *modes.spacing);
                const u32 a = sub(n, two), b = sub(v, two);
                points = select(t_uint(), whole, c_uint(4), add(edge, mul(add(a, one), add(b, one))));
                primitives = select(t_uint(), whole, two, add(edge, mul(two, add(add(a, b), mul(a, b)))));
            }
        }
        if (modes.point_mode) primitives = points;
        const u32 zero = c_uint(0);
        points = select(t_uint(), alive, points, zero);
        primitives = select(t_uint(), alive, primitives, zero);
        const auto has = [&](u32 bit) {
            return op2(spv::OpINotEqual, t_bool(), op2(spv::OpBitwiseAnd, t_uint(), flags, c_uint(bit)), zero);
        };
        const u32 counting = has(kGsStatisticsCount), clipping = has(kGsStatisticsClipping);
        const u32 statistics = word_buffer(kGsBindingStatistics, true);
        for (const auto& [word, value] : {std::pair{kTessStatisticsPatches, select(t_uint(), counting, one, zero)},
                                          std::pair{kTessStatisticsEvaluations, select(t_uint(), counting, points, zero)},
                                          std::pair{2u, select(t_uint(), clipping, primitives, zero)}}) {
            const u32 id = fresh();
            put(*m_code, spv::OpAtomicIAdd,
                {t_uint(), id, word_pointer(statistics, c_uint(word)), c_uint(spv::ScopeDevice), zero, value});
        }
        branch(counted);
        begin_block(counted);
    }

    void build_evaluation() {
        const bool native = m_layout.form == TessellationForm::Patch;
        const u32 assembly = word_buffer(kGsBindingAssembly, false);
        m_patch_base = private_var(t_uint());
        u32 primitive_output = 0;
        if (m_primitive_id_location) {
            // A flat varying: the fragment shader's PrimitiveId is the
            // patch's.
            primitive_output = fresh();
            put(m_decls, spv::OpVariable, {t_ptr(spv::StorageClassOutput, t_int()), primitive_output,
                                           spv::StorageClassOutput});
            put(m_annotations, spv::OpDecorate, {primitive_output, spv::DecorationLocation, *m_primitive_id_location});
            put(m_annotations, spv::OpDecorate, {primitive_output, spv::DecorationFlat});
            m_added_interface.push_back(primitive_output);
        }
        m_code = &m_functions;
        m_new_entry = begin_function();
        const bool wants_id = primitive_output || m_layout.form == TessellationForm::Kernel ||
                              std::any_of(m_scalars.begin(), m_scalars.end(),
                                          [](const auto& s) { return s.second == spv::BuiltInPrimitiveId; });
        u32 patch = 0, primitive_id = 0, point_index = 0;
        if (native) {
            const u32 input = builtin_input(t_int(), spv::BuiltInPrimitiveId);
            patch = sub(op1(spv::OpBitcast, t_uint(), load(t_int(), input)),
                        load_word(assembly, c_uint(kTessHeadFirstPatch)));
            if (wants_id) {
                primitive_id = op2(spv::OpUMod, t_uint(), patch,
                                   load_word(assembly, c_uint(kTessHeadPatchesPerInstance)));
            }
        } else {
            if (m_layout.form == TessellationForm::Vertex) {
                const u32 input = builtin_input(t_int(), spv::BuiltInVertexIndex);
                point_index = op1(spv::OpBitcast, t_uint(), load(t_int(), input));
            } else {
                point_index = thread_index();
                guard_threads(point_index, load_word(assembly, c_uint(kTessHeadPoints)));
            }
            const u32 points = slot_buffer(kTessBindingPoints, false);
            const u32 point = load(t_vec(t_uint(), 4), slot_pointer(points, point_index));
            patch = unpack(point, 2, 1, t_uint(), t_uint());
            primitive_id = unpack(point, 3, 1, t_uint(), t_uint());
            if (m_tess_coord) {
                const u32 u = unpack(point, 0, 1, t_float(), t_float());
                const u32 v = unpack(point, 1, 1, t_float(), t_float());
                // Exact: both are 16.16 fixed point.
                const u32 third = *m_layout.modes.domain == TessDomain::Triangles
                                      ? op2(spv::OpFSub, t_float(), op2(spv::OpFSub, t_float(), c_float(1.0f), u), v)
                                      : c_float(0.0f);
                const u32 value = fresh();
                put(*m_code, spv::OpCompositeConstruct, {t_vec(t_float(), 3), value, u, v, third});
                store(m_tess_coord, value);
            }
        }
        store(m_patch_base, mul(patch, c_uint(m_layout.patch_slots())));
        set_scalars(wants_id ? primitive_id : c_uint(0), c_uint(m_layout.modes.output_vertices), 0);
        if (primitive_output) store(primitive_output, op1(spv::OpBitcast, t_int(), primitive_id));
        call(m_entry_function);
        if (m_layout.form == TessellationForm::Kernel) {
            // The patch's PrimitiveId goes with every vertex to the geometry
            // shader.
            const u32 id = private_var(t_uint());
            store(id, primitive_id);
            Leaf leaf{id, {}, t_uint(), t_uint(), 1, false, 0, 3, spv::BuiltInPrimitiveId, -1,
                      m_output_record.misc_slot()};
            auto leaves = m_output_leaves;
            std::erase_if(leaves, [](const Leaf& l) { return l.builtin == spv::BuiltInPrimitiveId; });
            m_variable_storage[id] = spv::StorageClassPrivate;
            leaves.push_back(std::move(leaf));
            store_record(leaves, slot_buffer(kGsBindingRecordsOut, true),
                         mul(point_index, c_uint(m_output_record.slots())));
        }
        end_function();
    }

    TessellationStageInfo m_info;
    TessellationLayout m_layout;
    std::optional<u32> m_primitive_id_location;
    std::set<std::pair<u32, u32>> m_member_patch;
    std::set<u32> m_recorded;           // variables living in records
    std::map<u32, u32> m_scalars;       // built-in inputs the entry function sets
    u32 m_tess_coord{0};
    StageRecordLayout m_output_record;
    std::vector<Leaf> m_output_leaves;
    u32 m_input_base{0}, m_patch_base{0}, m_level_base{0};
    u32 m_levels{0};
};

} // namespace

std::optional<TessellationStageInfo> reflect_tessellation_stage(std::span<const u32> words, std::string_view entry,
                                                                TessellationStage stage, std::string& failure) {
    return TessRewriter(words, entry, stage).reflect(failure);
}

std::optional<TessellationModes> merge_tessellation_modes(const TessellationModes& control,
                                                          const TessellationModes& evaluation) {
    TessellationModes merged;
    const auto merge = [](const auto& a, const auto& b, auto& out) {
        if (a && b && *a != *b) return false;
        out = a ? a : b;
        return true;
    };
    if (!merge(control.domain, evaluation.domain, merged.domain) || !merged.domain ||
        !merge(control.spacing, evaluation.spacing, merged.spacing) ||
        !merge(control.clockwise, evaluation.clockwise, merged.clockwise)) return std::nullopt;
    if (control.output_vertices && evaluation.output_vertices &&
        control.output_vertices != evaluation.output_vertices) return std::nullopt;
    merged.output_vertices = control.output_vertices ? control.output_vertices : evaluation.output_vertices;
    if (!merged.output_vertices) return std::nullopt;
    if (!merged.spacing) merged.spacing = TessSpacing::Equal;
    if (!merged.clockwise) merged.clockwise = false;
    merged.point_mode = control.point_mode || evaluation.point_mode;
    return merged;
}

TessellationLayout plan_tessellation(const TessellationStageInfo& control, const TessellationStageInfo& evaluation,
                                     const TessellationModes& modes, u32 patch_control_points, TessellationForm form) {
    const auto merge = [](const std::vector<u32>& a, const std::vector<u32>& b) {
        std::vector<u32> out;
        std::set_union(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
        return out;
    };
    TessellationLayout layout;
    layout.modes = modes;
    layout.form = form;
    layout.patch_control_points = patch_control_points;
    const auto& in = control.inputs;
    layout.control_inputs = {in.vertex_locations, in.position, in.misc, in.clip, in.cull};
    const auto &a = evaluation.inputs, &b = control.outputs;
    layout.vertex_outputs = {merge(a.vertex_locations, b.vertex_locations), a.position || b.position, a.misc || b.misc,
                             a.clip || b.clip, a.cull || b.cull};
    layout.patch_outputs.locations = merge(a.patch_locations, b.patch_locations);
    layout.levels = a.levels;
    return layout;
}

StageRewriteResult rewrite_tessellation_control_as_kernel(std::span<const u32> words, std::string_view entry,
                                                          u32 descriptor_set, const TessellationLayout& layout) {
    return TessRewriter(words, entry, TessellationStage::Control).run_control(descriptor_set, layout);
}

StageRewriteResult rewrite_tessellation_evaluation(std::span<const u32> words, std::string_view entry,
                                                   u32 descriptor_set, const TessellationLayout& layout,
                                                   std::optional<u32> primitive_id_location) {
    return TessRewriter(words, entry, TessellationStage::Evaluation)
        .run_evaluation(descriptor_set, layout, primitive_id_location, 0);
}

StageRewriteResult rewrite_tessellation_evaluation_as_kernel(std::span<const u32> words, std::string_view entry,
                                                             u32 descriptor_set, const TessellationLayout& layout,
                                                             u32 locations) {
    return TessRewriter(words, entry, TessellationStage::Evaluation).run_evaluation(descriptor_set, layout, {}, locations);
}

} // namespace vitreo::graphics
