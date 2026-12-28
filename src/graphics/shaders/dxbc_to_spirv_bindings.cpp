// SPDX-License-Identifier: LGPL-2.1-only

/// @file dxbc_to_spirv_bindings.cpp
/// @brief Register binding and the descriptor model.

#include "graphics/shaders/dxbc_to_spirv_internal.hpp"

#include <cstring>
#include "graphics/shaders/sampler_features.hpp"

#include <algorithm>
#include <bit>
#include <vector>

namespace vitreo::graphics::dxbc_spirv_detail {

namespace {

/// fxc's register letter of a class (b/t/u/s).
const char* register_letter(DxbcRegisterClass cls) {
    switch (cls) {
    case DxbcRegisterClass::ConstantBuffer: return "b";
    case DxbcRegisterClass::ShaderResource: return "t";
    case DxbcRegisterClass::UnorderedAccess: return "u";
    case DxbcRegisterClass::Sampler: return "s";
    }
    return "?";
}

/// The descriptor set a class keeps without a remap (0 = b#, 1 = t#,
/// 2 = s#, 3 = u#; BACKEND_MAX_DESCRIPTOR_SETS' register spaces).
u32 identity_descriptor_set(DxbcRegisterClass cls) {
    switch (cls) {
    case DxbcRegisterClass::ConstantBuffer: return 0u;
    case DxbcRegisterClass::ShaderResource: return 1u;
    case DxbcRegisterClass::Sampler: return 2u;
    case DxbcRegisterClass::UnorderedAccess: return 3u;
    }
    return 0u;
}

}  // namespace

bool DxbcTranslator::resolve_register_run(DxbcRegisterClass cls, u32 space,
                                          u32 lower, u32 count, u32& set,
                                          u32& binding, u32& covered) const {
    const bool unbounded = count == kDxbcUnboundedRange;
    if (m_options.register_remap.empty()) {
        // One binding per register in the class's own set; space 0 is the
        // only space that model has.
        if (space != 0u) return false;
        set = identity_descriptor_set(cls);
        binding = lower;
        covered = unbounded ? 0u : count;
        return true;
    }
    // The run that starts latest still covering `reg`. An earlier unbounded
    // run covers every register above its base, and the first match would
    // bind a later range inside that array. The later run is the table slot
    // assigned to that base (DxbcRegisterRemap).
    const auto entry_holding = [&](u32 reg) -> const DxbcRegisterRemap* {
        const DxbcRegisterRemap* best = nullptr;
        for (const auto& entry : m_options.register_remap) {
            if (entry.register_class != cls || entry.space != space ||
                reg < entry.first_register) {
                continue;
            }
            if (entry.register_count != kDxbcUnboundedRange &&
                reg - entry.first_register >= entry.register_count) {
                continue;
            }
            if (best == nullptr ||
                entry.first_register > best->first_register) {
                best = &entry;
            }
        }
        return best;
    };
    const DxbcRegisterRemap* entry = entry_holding(lower);
    if (entry == nullptr) return false;
    set = entry->descriptor_set;
    binding = entry->first_slot + (lower - entry->first_register);
    // Follow runs that continue this one in both register and binding.
    const u64 wanted_end = unbounded ? ~u64{0} : u64{lower} + count;
    for (;;) {
        if (entry->register_count == kDxbcUnboundedRange) {
            covered = unbounded ? 0u : count;
            return true;
        }
        const u64 end = u64{entry->first_register} + entry->register_count;
        if (!unbounded && wanted_end <= end) {
            covered = count;
            return true;
        }
        const DxbcRegisterRemap* next = nullptr;
        if (end <= 0xFFFFFFFFull) {
            next = entry_holding(static_cast<u32>(end));
        }
        if (next == nullptr || next->first_register != end ||
            next->descriptor_set != entry->descriptor_set ||
            u64{next->first_slot} !=
                u64{entry->first_slot} + entry->register_count) {
            if (!unbounded) return false;
            covered = static_cast<u32>(end - lower);
            return true;
        }
        entry = next;
    }
}

bool DxbcTranslator::resolve_bindings() {
    if (descriptor_table_translation()) {
        // Keyed by a D3D11 register and filled from the D3D11 frontend's
        // push block: in a descriptor-table translation the key is a range
        // ID or an array element, so none of them has a meaning here.
        if (m_options.border_twin_samplers != 0 ||
            m_options.minmax_samplers != 0 ||
            m_options.rgb32_buffer_srvs != 0 ||
            m_options.single_sample_ms_srvs != 0 ||
            m_options.guard_buffer_bounds ||
            m_options.guard_constant_buffers ||
            m_options.typed_buffer_bias) {
            return fail("descriptor-table translation: border twins, min/max "
                        "samplers, rgb32/single-sample views, typed-buffer "
                        "biases and the push-block bounds guards are keyed "
                        "by D3D11 register");
        }
        // fxc 10.1 cannot compile class linkage for 5.1 (an internal
        // compiler error, measured); D3D12 has no class linkage at all.
        if (dxbc_uses_class_linkage(m_container)) {
            return fail("descriptor-table translation: class linkage");
        }
    }
    bool has_heap_windows = false;
    for (const auto& declaration : m_container.binding_declarations) {
        const std::string what =
            std::string(register_letter(declaration.register_class)) +
            std::to_string(declaration.lower) +
            (declaration.is_array()
                 ? ":" + (declaration.unbounded()
                              ? std::string("*")
                              : std::to_string(declaration.upper))
                 : std::string()) +
            " space " + std::to_string(declaration.space);
        u32 set = 0, binding = 0, covered = 0;
        if (!resolve_register_run(declaration.register_class,
                                  declaration.space, declaration.lower,
                                  declaration.count(), set, binding,
                                  covered)) {
            return fail(m_options.register_remap.empty()
                            ? what + ": a register space other than 0 needs "
                                     "a register remap"
                            : what + " is not on consecutive bindings of the "
                                     "register remap");
        }
        for (const auto& existing : m_result.bindings) {
            if (existing.descriptor_set == set && existing.binding == binding) {
                return fail(what + " overlaps another range's binding");
            }
        }
        ResourceRange range{};
        range.resolved.declaration = declaration;
        range.resolved.descriptor_set = set;
        range.resolved.binding = binding;
        // A 5.1 register the frontend put in the heap window is a window of
        // one element: its operands name range and element as an array's.
        range.is_array = m_container.is_sm51_plus() &&
                         (declaration.is_array() ||
                          (m_options.heap_window.enabled &&
                           set == m_options.heap_window.descriptor_set));
        range.resolved.descriptor_count = range.is_array ? covered : 1u;
        if (is_heap_window(range)) {
            has_heap_windows = true;
            range.heap_window_uint_alias =
                declaration.register_class == DxbcRegisterClass::UnorderedAccess &&
                declaration.opcode == static_cast<u32>(Sm4Opcode::DCL_UNORDERED_ACCESS_VIEW_TYPED) &&
                uses_uint_uav_view(declaration.range_id, declaration.return_type & 0xFu);
            m_result.heap_window_uint_alias |= range.heap_window_uint_alias;
            range.heap_window_array_view = declaration.array_texture();
            m_result.heap_window_array_views |= range.heap_window_array_view;
            // dcl_resource_buffer: `ld` may take the view's texture buffer
            // from the auxiliary region (typed_texture_begin).
            m_heap_window_typed_srv |=
                declaration.register_class == DxbcRegisterClass::ShaderResource &&
                declaration.dimension == 1u;
        }
        if (!m_ranges
                 .emplace(std::pair{declaration.register_class,
                                    declaration.range_id},
                          range)
                 .second) {
            return fail(what + " is declared twice");
        }
        // Rasterizer-ordered views (dcl_uav_*_rov, OpcodeToken0 bit 17).
        // With options.rasterizer_ordered_views the frontend orders them
        // through the MSL compile (raster order groups), which exist for
        // fragment functions only. Without it a descriptor-table
        // translation refuses them (that frontend does not claim
        // ROVsSupported); a D3D11 translation still ignores the bit, as its
        // OPTIONS2 reports ROVs unsupported.
        if (declaration.rasterizer_ordered && m_options.rasterizer_ordered_views &&
            m_container.stage != ShaderStage::Fragment) {
            return fail(what + ": rasterizer-ordered UAV outside a pixel shader");
        }
        if (descriptor_table_translation() && declaration.rasterizer_ordered &&
            !m_options.rasterizer_ordered_views) {
            return fail(what + ": rasterizer-ordered UAV is not implemented");
        }
        m_result.bindings.push_back(range.resolved);
    }
    if (has_heap_windows) {
        // All bindings in this argument buffer use one length, including
        // the regions identified by the scans above.
        const u32 length = heap_window_length();
        for (auto& binding : m_result.bindings) {
            if (binding.descriptor_set != m_options.heap_window.descriptor_set) continue;
            auto& range = m_ranges.at({binding.declaration.register_class,
                                       binding.declaration.range_id});
            if (!is_heap_window(range)) continue;
            range.resolved.descriptor_count = binding.descriptor_count = length;
        }
    }
    return true;
}

u32 DxbcTranslator::declare_resource(DxbcRegisterClass cls, u32 key,
                                     u32 pointer_type, SpvStorageClass storage,
                                     DescriptorKind kind,
                                     const std::string& name) {
    const auto found = m_ranges.find({cls, key});
    ResourceRange* range = found == m_ranges.end() ? nullptr : &found->second;
    u32 set = 0, binding = 0, count = 1;
    bool array = false;
    if (range != nullptr) {
        set = range->resolved.descriptor_set;
        binding = range->resolved.binding;
        array = range->is_array;
        count = range->resolved.descriptor_count;
    } else {
        // A register the program does not declare (an RDEF-only array
        // element, a class instance's): space 0.
        u32 covered = 0;
        if (!resolve_register_run(cls, 0u, key, 1u, set, binding, covered)) {
            (void)fail(std::string(register_letter(cls)) +
                       std::to_string(key) + " is not in the register remap");
            return 0;
        }
        if (m_options.heap_window.enabled && set == m_options.heap_window.descriptor_set) {
            // An undeclared heap binding has no array operand proof.
            m_unproven_table_heap_access = true;
        }
    }
    u32 variable_type = pointer_type;
    if (array) {
        const u32 element = m_builder.pointee_type(pointer_type);
        const u32 array_type = count == 0u
            ? m_builder.emit_type_runtime_array(element)
            : m_builder.emit_type_array(
                  element, m_builder.emit_constant_int(m_type_uint, count));
        if (count == 0u) {
            m_builder.emit_capability(SpvCapability::RuntimeDescriptorArray);
        }
        switch (kind) {
        case DescriptorKind::UniformBuffer:
            m_builder.emit_capability(
                SpvCapability::UniformBufferArrayDynamicIndexing);
            break;
        case DescriptorKind::StorageBuffer:
            m_builder.emit_capability(
                SpvCapability::StorageBufferArrayDynamicIndexing);
            break;
        case DescriptorKind::SampledImage:
        case DescriptorKind::Sampler:
            m_builder.emit_capability(
                SpvCapability::SampledImageArrayDynamicIndexing);
            break;
        case DescriptorKind::StorageImage:
            m_builder.emit_capability(
                SpvCapability::StorageImageArrayDynamicIndexing);
            break;
        case DescriptorKind::UniformTexelBuffer:
            m_builder.emit_capability(
                SpvCapability::UniformTexelBufferArrayDynamicIndexing);
            break;
        case DescriptorKind::StorageTexelBuffer:
            m_builder.emit_capability(
                SpvCapability::StorageTexelBufferArrayDynamicIndexing);
            break;
        }
        variable_type = m_builder.emit_type_pointer(storage, array_type);
        if (m_options.heap_window.enabled &&
            set == m_options.heap_window.descriptor_set) {
            declare_heap_window_base();
        }
    }
    const u32 variable = m_builder.emit_variable(variable_type, storage);
    // 5.1 names a resource by its range: T3 rather than t3.
    std::string spelled = name;
    if (m_container.is_sm51_plus() && !spelled.empty()) {
        spelled[0] = static_cast<char>(std::toupper(
            static_cast<unsigned char>(spelled[0])));
        if (spelled.size() > 1 && spelled[1] == 'b') spelled[1] = 'B';
    }
    m_builder.emit_name(variable, spelled);
    m_builder.emit_decorate(variable, SpvDecoration::DescriptorSet, set);
    m_builder.emit_decorate(variable, SpvDecoration::Binding, binding);
    if (range != nullptr) {
        if (range->variable != 0 && is_heap_window(*range)) {
            m_unproven_table_heap_access = true;
        }
        range->variable = variable;
        range->element_pointer_type = pointer_type;
        range->kind = kind;
    }
    return variable;
}

void DxbcTranslator::declare_heap_window_base() {
    if (m_heap_window_base_var != 0) return;
    // SPIRV-Cross aliases the arrays that share an argument-buffer index by
    // casting each to the type of the first one it meets (variable order),
    // and a cast may add qualifiers but never drop them: a read-only
    // buffer array first would leave a UAV array unable to alias it. This
    // writable buffer array of the window's length, declared before every
    // window array (lower id) and never read, is that first one, so every
    // texture, buffer and constant-buffer array casts from it.
    const u32 words = m_builder.emit_type_runtime_array(m_type_uint);
    m_builder.emit_decorate(words, SpvDecoration::ArrayStride, 4u);
    const u32 block = m_builder.emit_type_struct({words});
    m_builder.emit_decorate(block, SpvDecoration::Block);
    m_builder.emit_member_decorate(block, 0, SpvDecoration::Offset, 0);
    const u32 array = m_builder.emit_type_array(
        block,
        m_builder.emit_constant_int(m_type_uint, heap_window_length()));
    m_heap_window_base_var = m_builder.emit_variable(
        m_builder.emit_type_pointer(SpvStorageClass::StorageBuffer, array),
        SpvStorageClass::StorageBuffer);
    m_builder.emit_name(m_heap_window_base_var, "vitreo_heap_window_base");
    m_builder.emit_decorate(m_heap_window_base_var, SpvDecoration::DescriptorSet,
                            m_options.heap_window.descriptor_set);
    m_builder.emit_decorate(m_heap_window_base_var, SpvDecoration::Binding,
                            kDescriptorHeapWindowBaseBinding);
    m_entry_interface.push_back(m_heap_window_base_var);
}

u32 DxbcTranslator::heap_window_length() {
    if (m_heap_window_length < 0) {
        // Decided before the first window array is declared: tiled status
        // may read a window element's residency companion, and a counter
        // instruction may move a window element's counter.
        const bool aux = m_options.heap_window.enabled &&
                         (m_heap_window_typed_srv || m_options.tiled_status.enabled ||
                          !scan_uav_counters().empty());
        const bool more = m_result.heap_window_array_views || m_result.heap_window_uint_alias;
        const u32 regions = aux || more
                                ? descriptor_heap_window_regions(m_result.heap_window_array_views,
                                                                 m_result.heap_window_uint_alias)
                                : 1u;
        m_heap_window_length = static_cast<i32>(regions * kDescriptorHeapWindowLength);
    }
    return static_cast<u32>(m_heap_window_length);
}

u32 DxbcTranslator::declare_heap_window_aux(u32 binding, u32 element_type,
                                            SpvStorageClass storage,
                                            const std::string& name) {
    const u32 length = heap_window_length();
    if (length < 2u * kDescriptorHeapWindowLength) {
        (void)fail("heap window: an auxiliary array without the auxiliary "
                   "window length");
        return 0;
    }
    m_result.heap_window_aux = true;
    return declare_heap_window_overlay(kDescriptorHeapWindowAuxBinding + binding,
                                       element_type, storage, name);
}

u32 DxbcTranslator::declare_heap_window_overlay(u32 binding, u32 element_type,
                                                SpvStorageClass storage,
                                                const std::string& name) {
    declare_heap_window_base();
    const u32 array = m_builder.emit_type_array(
        element_type, m_builder.emit_constant_int(m_type_uint, heap_window_length()));
    const u32 variable = m_builder.emit_variable(
        m_builder.emit_type_pointer(storage, array), storage);
    m_builder.emit_name(variable, name);
    m_builder.emit_decorate(variable, SpvDecoration::DescriptorSet,
                            m_options.heap_window.descriptor_set);
    m_builder.emit_decorate(variable, SpvDecoration::Binding, binding);
    return variable;
}

u32 DxbcTranslator::heap_window_aux_index(u32 slot) {
    return heap_window_region_index(slot, 1u);
}

u32 DxbcTranslator::heap_window_region_index(u32 slot, u32 region) {
    const u32 limit = heap_window_limit();
    if (limit == 0) return 0;
    u32 offset = m_builder.emit_iadd(
        m_type_uint, limit,
        m_builder.emit_constant_int(m_type_uint, kDescriptorHeapWindowExtraSlots));
    if (region != 1u) {
        offset = m_builder.emit_imul(m_type_uint, offset,
                                     m_builder.emit_constant_int(m_type_uint, region));
    }
    return m_builder.emit_iadd(m_type_uint, slot, offset);
}

u32 DxbcTranslator::rdef_cbuffer_vectors(u32 key) const {
    for (const auto& rb : m_container.resource_bindings) {
        if (rb.type != 0u) continue;  // D3D_SIT_CBUFFER
        if (m_container.is_sm51_plus() ? rb.range_id != key
                                       : rb.bind_point != key) {
            continue;
        }
        for (const auto& cb : m_container.constant_buffers) {
            if (cb.name == rb.name && cb.size_bytes != 0u) {
                return (cb.size_bytes + 15u) / 16u;
            }
        }
    }
    return 0u;
}

void DxbcTranslator::update_descriptor_bound_flow(Sm4Opcode opcode) {
    switch (opcode) {
    case Sm4Opcode::IF:
        m_descriptor_bound_branches.push_back({m_descriptor_bounds, std::nullopt});
        return;
    case Sm4Opcode::ELSE: {
        if (m_descriptor_bound_branches.empty()) break;
        auto& branch = m_descriptor_bound_branches.back();
        branch.then_arm = std::move(m_descriptor_bounds);
        m_descriptor_bounds = branch.entry;
        return;
    }
    case Sm4Opcode::ENDIF: {
        if (m_descriptor_bound_branches.empty()) break;
        const auto& branch = m_descriptor_bound_branches.back();
        const auto& other = branch.then_arm ? *branch.then_arm : branch.entry;
        for (auto& [reg, lanes] : m_descriptor_bounds) {
            const auto found = other.find(reg);
            for (u32 lane = 0; lane < lanes.size(); ++lane) {
                auto& current = lanes[lane];
                if (!current || found == other.end() || !found->second[lane]) {
                    current.reset();
                    continue;
                }
                const auto& alternate = *found->second[lane];
                if (*current == alternate) continue;
                // A zero path imposes no additional constraint on the
                // maximum of two unsigned values.
                if (current->scale == 0 && current->add == 0) current = alternate;
                else if (alternate.scale != 0 || alternate.add != 0) current.reset();
            }
        }
        m_descriptor_bound_branches.pop_back();
        return;
    }
    default:
        break;
    }
    // Switches, back edges, calls and exits do not transfer the proof.
    m_descriptor_bounds.clear();
    for (auto& branch : m_descriptor_bound_branches) {
        branch.entry.clear();
        if (branch.then_arm) branch.then_arm->clear();
    }
}

void DxbcTranslator::forget_descriptor_bounds(const Sm4Operand& dst) {
    if (dst.index0_relative) {
        m_descriptor_bounds.clear();
        return;
    }
    const auto found = m_descriptor_bounds.find(dst.index0);
    if (found == m_descriptor_bounds.end()) return;
    const u32 mask = dst.write_mask ? dst.write_mask : 0xFu;
    for (u32 lane = 0; lane < 4; ++lane) {
        if (mask & (1u << lane)) found->second[lane].reset();
    }
}

DxbcTranslator::DescriptorBoundLanes DxbcTranslator::descriptor_instruction_bounds(
    Sm4Opcode opcode, Sm4Operand& destination) {
    DescriptorBoundLanes result{};
    u32 sources = 0;
    switch (opcode) {
    case Sm4Opcode::MOV: sources = 1; break;
    case Sm4Opcode::UMIN: case Sm4Opcode::IADD:
    case Sm4Opcode::IMUL: case Sm4Opcode::UMUL: sources = 2; break;
    case Sm4Opcode::IMAD: case Sm4Opcode::UMAD: sources = 3; break;
    default: return result;
    }

    // Use the same normalized operand form as the actual lowering.
    auto scan = m_decoder;
    if (opcode == Sm4Opcode::IMUL || opcode == Sm4Opcode::UMUL) {
        Sm4Operand high;
        if (!scan.decode_operand(high) || high.type != Sm4OperandType::Null) return result;
    }
    if (!scan.decode_operand(destination) || destination.type != Sm4OperandType::Temp ||
        destination.index0_relative) return result;
    std::array<Sm4Operand, 3> operands;
    for (u32 i = 0; i < sources; ++i) {
        if (!scan.decode_operand(operands[i])) return result;
    }
    const auto source = [&](const Sm4Operand& op, u32 lane) -> std::optional<DescriptorBound> {
        if (op.modifier != 0 || op.index0_relative || op.index1_relative || op.register_relative)
            return std::nullopt;
        const u32 component = op.num_components == 1 ? 0u : (op.swizzle >> (lane * 2u)) & 3u;
        if (op.type == Sm4OperandType::Immediate32) {
            return DescriptorBound{.add = std::bit_cast<u32>(op.immediate[lane])};
        }
        if (op.type == Sm4OperandType::Temp) {
            const auto found = m_descriptor_bounds.find(op.index0);
            if (found != m_descriptor_bounds.end()) return found->second[component];
        }
        if (op.type == Sm4OperandType::ConstantBuffer && op.index1 < 4096u) {
            const auto* range = find_range(DxbcRegisterClass::ConstantBuffer, op.index0);
            if (!range || is_heap_window(*range)) return std::nullopt;
            const auto& d = range->resolved.declaration;
            const u32 reg = op.has_register_index ? op.register_index : op.index0;
            if (reg >= d.lower && reg <= d.upper)
                return DescriptorBound{d.space, reg, op.index1 * 4u + component, 1u, 0u};
        }
        return std::nullopt;
    };
    const u32 written = destination.write_mask ? destination.write_mask : 0xFu;
    for (u32 lane = 0; lane < result.size(); ++lane) {
        if (!(written & (1u << lane))) continue;
        auto a = source(operands[0], lane);
        if (opcode == Sm4Opcode::MOV) {
            result[lane] = a;
            continue;
        }
        auto b = source(operands[1], lane);
        if (opcode == Sm4Opcode::UMIN) {
            // Either known operand is an upper bound on unsigned min.
            result[lane] = a ? a : b;
            continue;
        }
        if (!a || !b || (a->scale != 0 && b->scale != 0)) continue;
        if (a->scale == 0) std::swap(a, b);
        const bool add = opcode == Sm4Opcode::IADD;
        const u32 factor = add ? 1u : b->add;
        const auto tail = sources == 3 ? source(operands[2], lane)
                                       : std::optional<DescriptorBound>(DescriptorBound{});
        if (!tail || tail->scale != 0) continue;
        const u64 scale = static_cast<u64>(a->scale) * factor;
        const u64 offset = static_cast<u64>(a->add) * factor + (add ? b->add : tail->add);
        if (scale > UINT32_MAX || offset > UINT32_MAX) continue;
        a->scale = static_cast<u32>(scale);
        a->add = static_cast<u32>(offset);
        result[lane] = a;
    }
    return result;
}

std::optional<DxbcTranslator::DescriptorBound> DxbcTranslator::descriptor_offset_bound(
    const Sm4Operand& op, u32 lower) const {
    if (m_in_subroutine || !m_loop_stack.empty() || !m_switch_stack.empty() ||
        !op.has_register_index || !op.register_relative || op.index0_relative ||
        op.register_relative_type != Sm4OperandType::Temp ||
        op.register_relative_component >= 4u || op.register_index < lower) return std::nullopt;
    const auto found = m_descriptor_bounds.find(op.register_relative_register);
    if (found == m_descriptor_bounds.end()) return std::nullopt;
    auto result = found->second[op.register_relative_component];
    const u32 offset = op.register_index - lower;
    if (!result || result->add > UINT32_MAX - offset) return std::nullopt;
    result->add += offset;
    return result;
}

void DxbcTranslator::forget_descriptor_index_residues(const Sm4Operand& dst) {
    if (m_descriptor_index_residues.empty()) return;
    if (dst.index0_relative) {
        m_descriptor_index_residues.clear();
        return;
    }
    const auto found = m_descriptor_index_residues.find(dst.index0);
    if (found == m_descriptor_index_residues.end()) return;
    const u32 written = dst.write_mask == 0 ? 0xFu : dst.write_mask;
    for (u32 i = 0; i < 4; ++i) {
        if (written & (1u << i)) found->second[i] = 0xFu;
    }
    if (std::all_of(found->second.begin(), found->second.end(),
                    [](u8 residues) { return residues == 0xFu; })) {
        m_descriptor_index_residues.erase(found);
    }
}

void DxbcTranslator::note_descriptor_index_imad(const Sm4Operand& dst, const Sm4Operand& a,
                                                const Sm4Operand& b, const Sm4Operand& c) {
    if (!m_options.heap_window.enabled || m_saturate_destination ||
        dst.type != Sm4OperandType::Temp || dst.index0_relative ||
        c.type != Sm4OperandType::Immediate32 ||
        (a.type != Sm4OperandType::Immediate32 && b.type != Sm4OperandType::Immediate32)) {
        return;
    }
    const auto& multiplier = a.type == Sm4OperandType::Immediate32 ? a : b;
    const auto literal_bits = [](const Sm4Operand& src, u32 lane) {
        const u32 bits = std::bit_cast<u32>(src.immediate[lane]);
        return src.modifier == 1u ? 0u - bits : bits;
    };
    const u32 written = dst.write_mask == 0 ? 0xFu : dst.write_mask;
    for (u32 lane = 0; lane < 4; ++lane) {
        if ((written & (1u << lane)) == 0u) continue;
        const u32 factor = literal_bits(multiplier, lane) & 3u;
        if (factor & 1u) continue;  // an odd factor permits all four residues
        const u32 shift = literal_bits(c, lane) & 3u;
        // Wrapping at 32 bits preserves these residues. A multiple of four
        // fixes both low bits, and a factor of two fixes only the low bit.
        const u32 possible = factor == 0u ? 1u << shift : 0x5u << (shift & 1u);
        auto& residues = m_descriptor_index_residues.try_emplace(
            dst.index0, std::array<u8, 4>{0xFu, 0xFu, 0xFu, 0xFu}).first->second;
        residues[lane] = static_cast<u8>(possible);
    }
}

u8 DxbcTranslator::descriptor_index_residues(const Sm4Operand& operand, u32 lower) const {
    if (!operand.register_relative || operand.index0_relative ||
        operand.register_relative_type != Sm4OperandType::Temp ||
        operand.register_relative_component >= 4u) return 0xFu;
    const auto found = m_descriptor_index_residues.find(operand.register_relative_register);
    if (found == m_descriptor_index_residues.end()) return 0xFu;
    const u32 mask = found->second[operand.register_relative_component];
    const u32 shift = (operand.register_index - lower) & 3u;
    return static_cast<u8>(((mask << shift) | (mask >> (4u - shift))) & 0xFu);
}

u32 DxbcTranslator::array_element_index(const Sm4Operand& operand,
                                        const ResourceRange& range) {
    const u32 lower = range.resolved.declaration.lower;
    const bool heap_window = is_heap_window(range);
    const bool literal = operand.has_register_index && !operand.index0_relative &&
                         !operand.register_relative && operand.register_index >= lower;
    if (range.resolved.declaration.space == kDxbcResourceHeapSpace &&
        !m_unproven_direct_heap_access) {
        if (!heap_window || !literal) {
            m_unproven_direct_heap_access = true;
        } else {
            m_literal_direct_heap_ranges.insert(range.variable);
            m_result.direct_heap_indices.push_back(operand.register_index - lower);
        }
    }
    if (heap_window && range.resolved.declaration.space != kDxbcResourceHeapSpace &&
        !m_unproven_table_heap_access) {
        auto& uses = m_table_heap_uses[range.variable];
        if (literal) {
            const u32 offset = operand.register_index - lower;
            uses.largest_literal = std::max(uses.largest_literal, offset);
            uses.residues |= static_cast<u8>(1u << (offset & 3u));
            if (!uses.dynamic) uses.offsets.push_back(offset);
        } else {
            uses.dynamic = true;
            uses.residues |= descriptor_index_residues(operand, lower);
            if (!uses.unknown_bound) {
                const auto bound = descriptor_offset_bound(operand, lower);
                if (!bound) {
                    uses.unknown_bound = true;
                } else if (bound->scale == 0) {
                    uses.largest_literal = std::max(uses.largest_literal, bound->add);
                } else if (!uses.upper_bound) {
                    uses.upper_bound = bound;
                } else {
                    auto& previous = *uses.upper_bound;
                    if (previous.space != bound->space ||
                        previous.shader_register != bound->shader_register ||
                        previous.word != bound->word) {
                        uses.unknown_bound = true;
                    } else {
                        previous.scale = std::max(previous.scale, bound->scale);
                        previous.add = std::max(previous.add, bound->add);
                    }
                }
            }
        }
    }
    u32 index = 0;
    if (!operand.register_relative) {
        index = m_builder.emit_constant_int(m_type_uint,
                                            operand.register_index - lower);
    } else {
        if (operand.register_relative_type != Sm4OperandType::Temp) {
            (void)fail("descriptor array: unsupported relative index source");
            return 0;
        }
        // The operand holds the absolute register (fxc's T0[r0.y + 2] for
        // element r0.y of T0[2:9]); the element is that minus the lower
        // bound, in the wrapping arithmetic of a uint index.
        index = relative_index_value(operand.register_relative_type,
                                     operand.register_relative_register,
                                     operand.register_relative_component,
                                     operand.register_index - lower);
    }
    if (heap_window) {
        // The element of a heap window is a heap slot (heap_window).
        index = heap_window_slot(range, index);
        if (index == 0) return 0;
    }
    if (operand.nonuniform && operand.register_relative) {
        // NonUniformResourceIndex: the index may differ between the
        // invocations of one instruction (SPIR-V 1.5 NonUniform).
        m_builder.emit_capability(SpvCapability::ShaderNonUniform);
        switch (range.kind) {
        case DescriptorKind::UniformBuffer:
            m_builder.emit_capability(
                SpvCapability::UniformBufferArrayNonUniformIndexing);
            break;
        case DescriptorKind::StorageBuffer:
            m_builder.emit_capability(
                SpvCapability::StorageBufferArrayNonUniformIndexing);
            break;
        case DescriptorKind::SampledImage:
        case DescriptorKind::Sampler:
            m_builder.emit_capability(
                SpvCapability::SampledImageArrayNonUniformIndexing);
            break;
        case DescriptorKind::StorageImage:
            m_builder.emit_capability(
                SpvCapability::StorageImageArrayNonUniformIndexing);
            break;
        case DescriptorKind::UniformTexelBuffer:
            m_builder.emit_capability(
                SpvCapability::UniformTexelBufferArrayNonUniformIndexing);
            break;
        case DescriptorKind::StorageTexelBuffer:
            m_builder.emit_capability(
                SpvCapability::StorageTexelBufferArrayNonUniformIndexing);
            break;
        }
        m_builder.emit_decorate(index, SpvDecoration::NonUniform);
    }
    return index;
}

void DxbcTranslator::finalize_direct_heap_indices() {
    auto& indices = m_result.direct_heap_indices;
    if (indices.empty()) return;
    for (const auto& [_, range] : m_ranges) {
        if (range.resolved.declaration.space == kDxbcResourceHeapSpace &&
            (!range.resolved.declaration.unbounded() ||
             !m_literal_direct_heap_ranges.contains(range.variable))) {
            m_unproven_direct_heap_access = true;
            break;
        }
    }
    if (m_unproven_direct_heap_access) {
        indices.clear();
        return;
    }
    std::sort(indices.begin(), indices.end());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
    m_result.direct_heap_indices_known = true;
}

void DxbcTranslator::finalize_table_heap_offsets() {
    if (m_unproven_table_heap_access || m_table_heap_uses.empty()) return;
    // Match the configuration used by heap_window_slot_uncached. A single
    // emitted range must account for every use of the configured array.
    for (const auto& array : m_options.heap_window.arrays) {
        if (array.space == kDxbcResourceHeapSpace) continue;
        const ResourceRange* matched = nullptr;
        for (const auto& [key, range] : m_ranges) {
            const auto& d = range.resolved.declaration;
            if (key.first != array.register_class || d.space != array.space ||
                d.lower != array.first_register || !is_heap_window(range)) {
                continue;
            }
            if (matched != nullptr) {
                matched = nullptr;
                break;
            }
            matched = &range;
        }
        if (matched == nullptr || matched->variable == 0) continue;
        const auto it = m_table_heap_uses.find(matched->variable);
        if (it == m_table_heap_uses.end()) continue;
        auto& uses = it->second;
        if (uses.unknown_bound) uses.upper_bound.reset();
        if (uses.dynamic && uses.residues == 0xFu && !uses.upper_bound) continue;
        auto& offsets = uses.offsets;
        if (uses.dynamic) offsets.clear();
        std::sort(offsets.begin(), offsets.end());
        offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
        for (const auto& segment : array.segments) {
            // Root-table suffixes currently start at logical element zero.
            // Leave other layouts on their existing address/reach path.
            if (segment.first_element == 0 && segment.count == kDxbcUnboundedRange) {
                m_result.table_heap_offset_proofs.push_back(
                    {segment.base_word, offsets, uses.residues, uses.upper_bound,
                     uses.largest_literal});
            }
        }
    }
}

u32 DxbcTranslator::array_element_pointer(const Sm4Operand& operand,
                                          const ResourceRange& range) {
    u32 index = array_element_index(operand, range);
    if (index == 0) return 0;
    if (range.heap_window_array_view) {
        // The slot itself still selects the side records.
        index = heap_window_region_index(index, kDescriptorHeapWindowArrayRegion);
        if (index == 0) return 0;
        if (operand.nonuniform && operand.register_relative) {
            m_builder.emit_decorate(index, SpvDecoration::NonUniform);
        }
    }
    const u32 pointer = m_builder.emit_access_chain(
        range.element_pointer_type, range.variable, {index});
    if (operand.nonuniform && operand.register_relative) {
        m_builder.emit_decorate(pointer, SpvDecoration::NonUniform);
    }
    return pointer;
}

u32 DxbcTranslator::heap_window_uint_alias_pointer(const Sm4Operand& operand,
                                                   const ResourceRange& range) {
    // The unshifted slot still selects the metadata, raw buffer and counter.
    // Only the uint texture pointer needs the alias region's offset.
    const u32 slot = descriptor_slot_index(true, operand.index0);
    if (slot == 0) return 0;
    const u32 index = heap_window_region_index(slot, kDescriptorHeapWindowUintAliasRegion);
    if (index == 0) return 0;
    const u32 pointer = m_builder.emit_access_chain(
        range.uint_alias_pointer_type, range.uint_alias_variable, {index});
    if (operand.nonuniform && operand.register_relative) {
        m_builder.emit_decorate(index, SpvDecoration::NonUniform);
        m_builder.emit_decorate(pointer, SpvDecoration::NonUniform);
    }
    return pointer;
}

u32 DxbcTranslator::sampler_record_vector(u32 record, u32 vec) {
    auto& cached = m_sampler_record_vectors[{record, vec}];
    for (auto it = cached.rbegin(); it != cached.rend(); ++it) {
        if (m_builder.dominates_here(it->mark)) return it->value;
    }
    if (m_type_ptr_storage_buffer_uvec4 == 0) {
        m_type_ptr_storage_buffer_uvec4 = m_builder.emit_type_pointer(
            SpvStorageClass::StorageBuffer, m_type_uvec4);
    }
    std::vector<u32> indices = {m_const_u0, record};
    if (kSamplerStateRecordWords > 4u) {
        indices.push_back(m_builder.emit_constant_int(m_type_uint, vec));
    }
    const u32 vector = m_builder.emit_load(
        m_type_uvec4,
        m_builder.emit_access_chain(m_type_ptr_storage_buffer_uvec4,
                                    m_sampler_state_var, indices));
    // Materialization hint for the MSL emitter (spirv_to_msl
    // materialize_metadata_snapshots): keep the load one local.
    m_builder.emit_name(vector, "vitreo_sampler_record");
    cached.push_back({vector, m_builder.dominance_mark()});
    return vector;
}

void DxbcTranslator::emit_sampler_record_preloads() {
    if (m_sampler_state_var == 0) return;
    // A single sampler's record index is its binding, a constant: its loads
    // here, in main's entry block, dominate every sample in main. They read
    // uniform, immutable memory, and a vector no sample reads is dropped by
    // the compiler. Per sample, the record reads were a large share of the
    // MSL of texture-heavy shaders.
    for (const auto& [key, range] : m_ranges) {
        if (key.first != DxbcRegisterClass::Sampler || range.is_array) continue;
        const u32 record =
            m_builder.emit_constant_int(m_type_uint, range.resolved.binding);
        for (u32 vec = 0; vec * 4u < kSamplerStateRecordWords; ++vec) {
            (void)sampler_record_vector(record, vec);
        }
        // What every sample derives from the record's flags, once here:
        // the masked word and its switch-gated bits (sample_op reads them
        // through the same caches).
        const u32 flags = sampler_flags_word(record);
        (void)sampler_flag(flags, kSamplerStateCustomBorder, m_custom_border_gate);
        (void)sampler_flag(flags, kSamplerStateMinMax, minmax_reduction_gate());
        (void)sampler_flag(flags, kSamplerStateNonNormalized, m_non_normalized_gate);
    }
}

u32 DxbcTranslator::sampler_record_index(const Sm4Operand& sampler) {
    // A descriptor-array element's record index was computed where the
    // instruction bound it; a single sampler's is its binding.
    if (const auto bound = m_sampler_record_index.find(sampler.index0);
        bound != m_sampler_record_index.end()) {
        return bound->second;
    }
    const ResourceRange* range = find_range(DxbcRegisterClass::Sampler, sampler.index0);
    return m_builder.emit_constant_int(
        m_type_uint, range != nullptr ? range->resolved.binding : sampler.index0);
}

bool DxbcTranslator::immediate_uint(const Sm4Operand& operand, u32& value) {
    if (!operand.is_immediate || operand.modifier != 0u) return false;
    const u32 component = operand.num_components == 1u ? 0u : (operand.swizzle & 0x3u);
    std::memcpy(&value, &operand.immediate[component], sizeof(value));
    return true;
}

u32 DxbcTranslator::sampler_flag(u32 flags, u32 bit, u32 gate) {
    auto& cached = m_sampler_derived[{flags, bit, gate}];
    for (auto it = cached.rbegin(); it != cached.rend(); ++it) {
        if (m_builder.dominates_here(it->mark)) return it->value;
    }
    u32 value = m_builder.emit_inotequal(
        m_type_bool,
        m_builder.emit_bitwise_and(m_type_uint, flags,
                                   m_builder.emit_constant_int(m_type_uint, bit)),
        m_const_u0);
    if (gate != 0) {
        value = m_builder.emit_logical(SpvOp::OpLogicalAnd, m_type_bool, gate, value);
    }
    cached.push_back({value, m_builder.dominance_mark()});
    return value;
}

u32 DxbcTranslator::sampler_flags_word(u32 record) {
    auto& cached = m_sampler_derived[{record, kSamplerStateFlagsWord, ~0u}];
    for (auto it = cached.rbegin(); it != cached.rend(); ++it) {
        if (m_builder.dominates_here(it->mark)) return it->value;
    }
    u32 value = m_builder.emit_composite_extract(
        m_type_uint, sampler_record_vector(record, kSamplerStateFlagsWord / 4u),
        {kSamplerStateFlagsWord % 4u});
    {
        // Record producers enable these features before publishing their
        // bits. Until then a compile-time mask removes their emulation from
        // every reader, including coordinate normalization and border twins.
        const auto gate = [&](u32& id, unsigned spec_id, const char* name) {
            if (id == 0) {
                m_builder.set_section(SpirvBuilder::Section::TypesGlobals);
                id = m_builder.allocate_id();
                m_builder.emit(SpvOp::OpSpecConstantFalse, {m_type_bool, id});
                m_builder.emit_decorate(id, SpvDecoration::SpecId, spec_id);
                m_builder.emit_name(id, name);
            }
            return id;
        };
        const u32 border_gate = gate(m_custom_border_gate, kCustomBorderSpecId,
                                      kCustomBorderSpecName);
        const u32 non_norm_gate = gate(m_non_normalized_gate, kNonNormalizedSpecId,
                                        kNonNormalizedSpecName);
        const u32 border_bit = m_builder.emit_constant_int(m_type_uint, kSamplerStateCustomBorder);
        const u32 non_norm_bit = m_builder.emit_constant_int(m_type_uint, kSamplerStateNonNormalized);
        u32 allowed = m_builder.emit_constant_int(
            m_type_uint, ~(kSamplerStateCustomBorder | kSamplerStateNonNormalized));
        allowed = m_builder.emit_bitwise_or(m_type_uint, allowed,
            m_builder.emit_select(m_type_uint, border_gate, border_bit, m_const_u0));
        allowed = m_builder.emit_bitwise_or(m_type_uint, allowed,
            m_builder.emit_select(m_type_uint, non_norm_gate, non_norm_bit, m_const_u0));
        value = m_builder.emit_bitwise_and(m_type_uint, value, allowed);
    }
    cached.push_back({value, m_builder.dominance_mark()});
    return value;
}

u32 DxbcTranslator::sampler_state_word(const Sm4Operand& sampler, u32 word) {
    const u32 record = sampler_record_index(sampler);
    if (word == kSamplerStateFlagsWord) return sampler_flags_word(record);
    // One record is kSamplerStateRecordWords / 4 uvec4s: word w is
    // component w % 4 of vector w / 4, taken from the vector's one load
    // (sampler_record_vector).
    return m_builder.emit_composite_extract(
        m_type_uint, sampler_record_vector(record, word / 4u), {word % 4u});
}

u32 DxbcTranslator::descriptor_slot_index(bool uav, u32 range_id) {
    // A descriptor-array element's table slot was computed where the
    // instruction bound it; a single register's is its binding.
    if (const auto bound = m_view_size_index.find(range_id);
        bound != m_view_size_index.end()) {
        return bound->second;
    }
    const ResourceRange* range = find_range(
        uav ? DxbcRegisterClass::UnorderedAccess
            : DxbcRegisterClass::ShaderResource,
        range_id);
    // A heap metadata access needs the same tracked slot as its descriptor
    // access. Falling through here cannot establish that.
    if (range != nullptr && range->resolved.declaration.space == kDxbcResourceHeapSpace) {
        m_unproven_direct_heap_access = true;
    } else if (range != nullptr && is_heap_window(*range)) {
        m_unproven_table_heap_access = true;
    }
    return m_builder.emit_constant_int(
        m_type_uint, range != nullptr ? range->resolved.binding : range_id);
}

u32 DxbcTranslator::heap_window_limit() {
    // heap_window_slot declares the params buffer.
    if (m_heap_window_params_var == 0) {
        (void)fail("heap window: the limit before any window element");
        return 0;
    }
    return m_builder.emit_load(
        m_type_uint,
        m_builder.emit_access_chain(m_type_ptr_storage_buffer_uint,
                                    m_heap_window_params_var,
                                    {m_const_u0, m_const_u0}));
}

u32 DxbcTranslator::heap_window_slot(const ResourceRange& range,
                                       u32 element) {
    // The same element of the same window array resolves to the same heap
    // slot for the whole draw: reuse a dominating lookup instead of
    // re-emitting the segment selects at every access.
    auto& cached = m_heap_window_slots[{range.variable, element}];
    for (auto it = cached.rbegin(); it != cached.rend(); ++it) {
        if (m_builder.dominates_here(it->mark)) return it->value;
    }
    const u32 slot = heap_window_slot_uncached(range, element);
    if (slot != 0) cached.push_back({slot, m_builder.dominance_mark()});
    return slot;
}

u32 DxbcTranslator::heap_window_slot_uncached(const ResourceRange& range,
                                                u32 element) {
    const auto& window = m_options.heap_window;
    if (m_heap_window_params_var == 0) {
        const u32 words = m_builder.emit_type_runtime_array(m_type_uint);
        m_builder.emit_decorate(words, SpvDecoration::ArrayStride, 4u);
        const u32 block = m_builder.emit_type_struct({words});
        m_builder.emit_decorate(block, SpvDecoration::Block);
        m_builder.emit_member_decorate(block, 0, SpvDecoration::Offset, 0);
        m_builder.emit_member_decorate(block, 0, SpvDecoration::NonWritable);
        m_heap_window_params_var = m_builder.emit_variable(
            m_builder.emit_type_pointer(SpvStorageClass::StorageBuffer, block),
            SpvStorageClass::StorageBuffer);
        m_builder.emit_name(m_heap_window_params_var,
                            "vitreo_heap_window_params");
        m_builder.emit_decorate(m_heap_window_params_var,
                                SpvDecoration::DescriptorSet,
                                window.params_set);
        m_builder.emit_decorate(m_heap_window_params_var,
                                SpvDecoration::Binding, window.params_binding);
        // SPIR-V 1.4 lists every global the entry point uses.
        m_entry_interface.push_back(m_heap_window_params_var);
    }
    const auto word = [&](u32 k) {
        return m_builder.emit_load(
            m_type_uint,
            m_builder.emit_access_chain(
                m_type_ptr_storage_buffer_uint, m_heap_window_params_var,
                {m_const_u0, m_builder.emit_constant_int(m_type_uint, k)}));
    };
    const DxbcTranslationOptions::DescriptorHeapWindow::Array* array = nullptr;
    for (const auto& candidate : window.arrays) {
        if (candidate.register_class == range.resolved.declaration.register_class &&
            candidate.space == range.resolved.declaration.space &&
            candidate.first_register == range.resolved.declaration.lower) {
            array = &candidate;
            break;
        }
    }
    if (array == nullptr) {
        (void)fail("heap window: no segments for a window array");
        return 0;
    }
    if (range.resolved.declaration.space == kDxbcResourceHeapSpace &&
        (array->segments.size() != 1u || array->segments.front().first_element != 0u ||
         array->segments.front().count != kDxbcUnboundedRange ||
         array->segments.front().base_word == 0u)) {
        m_unproven_direct_heap_access = true;
    }
    const u32 limit = word(0u);
    // Later segments first, so the first segment covering the element is
    // the last select applied and wins.
    u32 slot = limit;
    for (usize k = array->segments.size(); k-- > 0;) {
        const auto& segment = array->segments[k];
        // offset = element - first_element wraps for an element below the
        // segment, so one unsigned compare against count rejects both
        // sides. base <= limit (the frontend clamps it), so limit - base
        // does not wrap, and a slot at or past the heap's end is rejected.
        const u32 offset = m_builder.emit_isub(
            m_type_uint, element,
            m_builder.emit_constant_int(m_type_uint, segment.first_element));
        const u32 base = word(segment.base_word);
        u32 inside = m_builder.emit_integer_compare(
            SpvOp::OpULessThan, m_type_bool, offset,
            m_builder.emit_isub(m_type_uint, limit, base));
        if (segment.count != kDxbcUnboundedRange) {
            inside = m_builder.emit_logical(
                SpvOp::OpLogicalAnd,
                m_type_bool, inside,
                m_builder.emit_integer_compare(
                    SpvOp::OpULessThan, m_type_bool, offset,
                    m_builder.emit_constant_int(m_type_uint, segment.count)));
        }
        slot = m_builder.emit_select(
            m_type_uint, inside, m_builder.emit_iadd(m_type_uint, base, offset),
            slot);
    }
    return slot;
}

u32 DxbcTranslator::heap_window_side_word(u32 slot, u32 word) {
    const auto& window = m_options.heap_window;
    if (m_heap_window_side_var == 0) {
        const u32 words = m_builder.emit_type_runtime_array(m_type_uint);
        m_builder.emit_decorate(words, SpvDecoration::ArrayStride, 4u);
        const u32 block = m_builder.emit_type_struct({words});
        m_builder.emit_decorate(block, SpvDecoration::Block);
        m_builder.emit_member_decorate(block, 0, SpvDecoration::Offset, 0);
        m_builder.emit_member_decorate(block, 0, SpvDecoration::NonWritable);
        m_heap_window_side_var = m_builder.emit_variable(
            m_builder.emit_type_pointer(SpvStorageClass::StorageBuffer, block),
            SpvStorageClass::StorageBuffer);
        m_builder.emit_name(m_heap_window_side_var, "vitreo_heap_window_side");
        m_builder.emit_decorate(m_heap_window_side_var,
                                SpvDecoration::DescriptorSet, window.side_set);
        m_builder.emit_decorate(m_heap_window_side_var, SpvDecoration::Binding,
                                window.side_binding);
        m_entry_interface.push_back(m_heap_window_side_var);
    }
    const u32 index = m_builder.emit_iadd(
        m_type_uint,
        m_builder.emit_imul(
            m_type_uint, slot,
            m_builder.emit_constant_int(m_type_uint,
                                        kDescriptorHeapWindowSideWords)),
        m_builder.emit_constant_int(m_type_uint, word));
    return m_builder.emit_load(
        m_type_uint,
        m_builder.emit_access_chain(m_type_ptr_storage_buffer_uint,
                                    m_heap_window_side_var,
                                    {m_const_u0, index}));
}

u32 DxbcTranslator::view_size_words(bool uav, u32 range_id) {
    if (heap_window_key(uav, range_id)) {
        const u32 slot = descriptor_slot_index(uav, range_id);
        if (slot == 0) return 0;
        // A raw or structured view's entry is its size in words. A typed
        // buffer view the mirror holds as raw memory (kTypedBufferRaw, which
        // it always does) names its size as NumElements (word 3) times the
        // element's bytes (word 4): a raw or structured declaration reads
        // a typed view's memory (as drivers do).
        auto& b = m_builder;
        // Runtime-owned and immutable for the draw, like the per-table sizes
        // below: a later read the first one dominates takes its value.
        auto& cached = m_view_size_values[{0u, slot}];
        for (auto it = cached.rbegin(); it != cached.rend(); ++it) {
            if (b.dominates_here(it->mark)) return it->value;
        }
        if (m_type_add_carry == 0) {
            m_type_add_carry = b.emit_type_struct({m_type_uint, m_type_uint});
        }
        const u32 entry = heap_window_side_word(slot, kDescriptorHeapWindowEntryWord);
        const u32 raw = b.emit_inotequal(
            m_type_bool,
            b.emit_bitwise_and(m_type_uint, entry,
                               b.emit_constant_int(m_type_uint, kTypedBufferRaw)),
            m_const_u0);
        const u32 bytes = b.emit_umul_extended(m_type_add_carry,
                                               heap_window_side_word(slot, 3u),
                                               heap_window_side_word(slot, 4u));
        const u32 lo = b.emit_composite_extract(m_type_uint, bytes, {0});
        const u32 hi = b.emit_composite_extract(m_type_uint, bytes, {1});
        // bytes / 4, past 32 bits of words clamped.
        const u32 words = b.emit_select(
            m_type_uint,
            b.emit_integer_compare(SpvOp::OpULessThan, m_type_bool, hi,
                                   b.emit_constant_int(m_type_uint, 4u)),
            b.emit_bitwise_or(
                m_type_uint,
                b.emit_shift_left_logical(m_type_uint, hi,
                                          b.emit_constant_int(m_type_uint, 30u)),
                b.emit_shift_right_logical(m_type_uint, lo,
                                           b.emit_constant_int(m_type_uint, 2u))),
            b.emit_constant_int(m_type_uint, 0xFFFFFFFFu));
        const u32 size = b.emit_select(m_type_uint, raw, words, entry);
        b.emit_name(size, "vitreo_view_limit_snapshot");
        cached.push_back({size, b.dominance_mark()});
        return size;
    }
    const u32 variable = uav ? m_uav_view_size_var : m_srv_view_size_var;
    if (variable == 0) {
        (void)fail("view size buffer: not declared for this register class");
        return 0;
    }
    const u32 index = descriptor_slot_index(uav, range_id);
    if (index == 0) return 0;
    auto& cached = m_view_size_values[{variable, index}];
    for (auto it = cached.rbegin(); it != cached.rend(); ++it) {
        if (m_builder.dominates_here(it->mark)) return it->value;
    }
    // Unlike guest UAV contents, these runtime-owned descriptor metadata
    // snapshots cannot change during the invocation. Explicitly reuse the
    // dominating SSA load: native alias analysis cannot establish that a
    // guest UAV store cannot reach this independent upload allocation.
    const u32 value = m_builder.emit_load(
        m_type_uint,
        m_builder.emit_access_chain(m_type_ptr_storage_buffer_uint, variable,
                                    {m_const_u0, index}));
    // Materialization hint for the MSL emitter: forwarding this immutable
    // load back into every expression would undo the explicit CSE.
    m_builder.emit_name(value, "vitreo_view_limit_snapshot");
    cached.push_back({value, m_builder.dominance_mark()});
    return value;
}

u32 DxbcTranslator::descriptor_is_null(bool uav, u32 range_id, bool uint_alias) {
    const u32 variable = uav ? m_uav_null_var : m_srv_null_var;
    if (variable == 0 && !uint_alias) return 0;
    const u32 index = descriptor_slot_index(uav, range_id);
    if (index == 0) return 0;
    u32 flag = 0;
    if (heap_window_key(uav, range_id)) {
        const u32 mask = kDescriptorHeapWindowNullBit |
                         (uint_alias ? kDescriptorHeapWindowUintAliasNullBit : 0u);
        flag = m_builder.emit_bitwise_and(
            m_type_uint, heap_window_side_word(index, kDescriptorHeapWindowNullWord),
            m_builder.emit_constant_int(m_type_uint, mask));
    } else {
        flag = m_builder.emit_load(
            m_type_uint,
            m_builder.emit_access_chain(m_type_ptr_storage_buffer_uint,
                                        variable, {m_const_u0, index}));
    }
    return m_builder.emit_integer_compare(SpvOp::OpINotEqual, m_type_bool,
                                          flag, m_const_u0);
}

u32 DxbcTranslator::cbv_limit_index(const Sm4Operand& src) {
    const ResourceRange* range =
        find_range(DxbcRegisterClass::ConstantBuffer, src.index0);
    const u32 binding = range != nullptr ? range->resolved.binding : src.index0;
    if (src.has_register_index && range != nullptr && range->is_array) {
        const u32 element = array_element_index(src, *range);
        if (element == 0) return 0;
        u32 slot = m_builder.emit_iadd(
            m_type_uint, m_builder.emit_constant_int(m_type_uint, binding),
            element);
        if (src.nonuniform && src.register_relative) {
            m_builder.emit_capability(
                SpvCapability::StorageBufferArrayNonUniformIndexing);
            m_builder.emit_decorate(slot, SpvDecoration::NonUniform);
        }
        return slot;
    }
    return m_builder.emit_constant_int(m_type_uint, binding);
}

} // namespace vitreo::graphics::dxbc_spirv_detail
