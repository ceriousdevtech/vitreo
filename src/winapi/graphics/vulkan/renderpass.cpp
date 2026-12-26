// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/graphics/vulkan/vulkan.hpp"

#include "graphics/contracts/backend_command_stream.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/backend_render_pass.hpp"
#include "graphics/contracts/backend_texture_2d.hpp"
#include "graphics/contracts/backend_texture_3d.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/formats.hpp"
#include "winapi/graphics/vulkan/handle_args.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <shared_mutex>

/// @file renderpass.cpp
/// @brief Render passes (1 and 2), framebuffers and render pass instances.
///
/// Contract: Vulkan spec "Render Pass" (VkRenderPassCreateInfo(2),
/// VkAttachmentDescription(2), VkSubpassDescription(2), VkSubpassDependency(2),
/// VkSubpassDescriptionDepthStencilResolve), "Framebuffers", and the render
/// pass instance commands. A subpass maps onto shared-backend render passes:
/// load-op clears run at an attachment's first subpass (inside the render
/// area), every draw opens a backend pass over the subpass's attachments
/// (subpass_render_pass) with contents preserved, and resolve attachments are
/// resolved when the subpass ends. Store ops always keep the contents, which
/// DONT_CARE and NONE permit.

namespace vitreo::winapi::inline vulkan {
namespace {
namespace l = vulkan_instance_layout;
namespace vf = vulkan_formats;
using vulkan_args::read_handle64;

bool valid_load(u32 op) {
    return op == l::attachment_load || op == l::attachment_clear || op == l::attachment_load_discard;
}
bool valid_store(u32 op) {
    return op == l::attachment_store || op == l::attachment_store_discard || op == l::attachment_store_none;
}
/// Layouts an attachment description may start and end in.
bool valid_layout(u32 layout) {
    return layout == l::layout_undefined || layout == l::layout_general || layout == l::layout_color_attachment ||
           layout == l::layout_depth_attachment || layout == l::layout_depth_read_only ||
           layout == l::layout_shader_read || layout == l::layout_transfer_src ||
           layout == l::layout_transfer_dst || layout == l::layout_preinitialized ||
           layout == l::layout_depth_ro_stencil_att || layout == l::layout_depth_att_stencil_ro ||
           layout == l::layout_present || layout == l::layout_depth_only_attachment ||
           layout == l::layout_depth_only_read || layout == l::layout_stencil_attachment ||
           layout == l::layout_stencil_read;
}

/// Which aspects of attachment `a` a subpass reference reaches.
u32 attachment_aspects(const VulkanManager::AttachmentDesc& a) {
    const auto* f = vf::find(a.format);
    return f ? vf::aspects(*f) : 0u;
}

struct Reader {
    Marshaler& m;
    bool wide;
    bool ok{true};
    u32 word(GuestAddr base, l::Offset at) {
        const auto value = m.memory().read_u32(base + at(wide));
        ok &= value.is_ok();
        return value.value_or(0);
    }
    GuestAddr pointer(GuestAddr base, l::Offset at) {
        const auto value = m.read_ptr(base + at(wide));
        ok &= value.is_ok();
        return value.value_or(0);
    }
};

/// Shared validation of a parsed render pass (VkRenderPassCreateInfo /
/// VkRenderPassCreateInfo2 valid usage); fills first/last subpass use.
bool finish_render_pass(VulkanManager::RenderPassState& pass, const ::vitreo::graphics::GraphicsBackendDevice& backend) {
    const u32 count = static_cast<u32>(pass.attachments.size());
    // VUID-VkRenderPassCreateInfo2-viewMask-03058: every subpass is multiview
    // or none is.
    const bool multiview = !pass.subpasses.empty() && pass.subpasses.front().view_mask != 0;
    for (const auto& sub : pass.subpasses) {
        if ((sub.view_mask != 0) != multiview) return false;
    }
    for (const auto& a : pass.attachments) {
        const auto* f = vf::find(a.format);
        if (!f || !(f->optimal & (l::ff_color | l::ff_depth)) || std::popcount(a.samples) != 1 ||
            (a.samples > 1 && !backend.supports_texture_sample_count(a.samples)) || !valid_load(a.load) ||
            !valid_store(a.store) || !valid_load(a.stencil_load) || !valid_store(a.stencil_store) ||
            !valid_layout(a.initial) || !valid_layout(a.final) || a.final == l::layout_undefined ||
            a.final == l::layout_preinitialized) {
            return false;
        }
    }
    const auto check_ref = [&](const VulkanManager::AttachmentRef& ref) {
        return ref.attachment == l::attachment_unused ||
               (ref.attachment < count && ref.layout != l::layout_undefined &&
                ref.layout != l::layout_preinitialized && ref.layout != l::layout_present);
    };
    for (u32 index = 0; index < pass.subpasses.size(); ++index) {
        const auto& sub = pass.subpasses[index];
        u32 samples = 0;
        const auto note = [&](const VulkanManager::AttachmentRef& ref) {
            if (ref.attachment == l::attachment_unused) return;
            auto& a = pass.attachments[ref.attachment];
            a.first_subpass = std::min(a.first_subpass, index);
            a.last_subpass = std::max(a.last_subpass, index);
        };
        for (const auto& ref : sub.colors) {
            if (!check_ref(ref)) return false;
            if (ref.attachment == l::attachment_unused) continue;
            const auto* f = vf::find(pass.attachments[ref.attachment].format);
            if (!f || !(f->optimal & l::ff_color)) return false;
            const u32 s = pass.attachments[ref.attachment].samples;
            if (samples && s != samples) return false;  // VUID-VkSubpassDescription-pColorAttachments-06868
            samples = s;
            note(ref);
        }
        if (!check_ref(sub.depth)) return false;
        if (sub.depth.attachment != l::attachment_unused) {
            const auto* f = vf::find(pass.attachments[sub.depth.attachment].format);
            if (!f || !vf::is_depth_stencil(*f)) return false;
            const u32 s = pass.attachments[sub.depth.attachment].samples;
            if (samples && s != samples) return false;
            note(sub.depth);
        }
        // VUID-VkSubpassDescription-pResolveAttachments-00847/00848/00849/00850.
        if (!sub.resolves.empty()) {
            if (sub.resolves.size() != sub.colors.size()) return false;
            for (usize i = 0; i < sub.resolves.size(); ++i) {
                const auto& ref = sub.resolves[i];
                if (!check_ref(ref)) return false;
                if (ref.attachment == l::attachment_unused) continue;
                const auto& source = sub.colors[i];
                if (source.attachment == l::attachment_unused ||
                    pass.attachments[source.attachment].samples == 1 ||
                    pass.attachments[ref.attachment].samples != 1 ||
                    pass.attachments[ref.attachment].format != pass.attachments[source.attachment].format) {
                    return false;
                }
                note(ref);
            }
        }
        if (sub.depth_resolve.attachment != l::attachment_unused) {
            if (!check_ref(sub.depth_resolve) || sub.depth.attachment == l::attachment_unused ||
                pass.attachments[sub.depth.attachment].samples == 1 ||
                pass.attachments[sub.depth_resolve.attachment].samples != 1) return false;
            // Only VK_RESOLVE_MODE_SAMPLE_ZERO_BIT is reported for depth and stencil.
            const auto mode_ok = [](u32 mode) { return mode == l::resolve_none || mode == l::resolve_sample_zero; };
            if (!mode_ok(sub.depth_resolve_mode) || !mode_ok(sub.stencil_resolve_mode) ||
                (sub.depth_resolve_mode == l::resolve_none && sub.stencil_resolve_mode == l::resolve_none)) {
                return false;
            }
            note(sub.depth_resolve);
        }
        for (const auto& ref : sub.inputs) {
            if (!check_ref(ref)) return false;
            if (ref.attachment == l::attachment_unused) continue;
            const u32 available = attachment_aspects(pass.attachments[ref.attachment]);
            if (ref.aspect & ~available) return false;  // VUID-VkInputAttachmentAspectReference-aspectMask-01964
            note(ref);
        }
        for (const u32 preserved : sub.preserve) {
            if (preserved == l::attachment_unused || preserved >= count) return false;
        }
    }
    return true;
}

/// Reads a VkSubpassDependency(2) list's shared rules.
bool valid_dependency(u32 src, u32 dst, u32 src_stage, u32 dst_stage, u32 flags, u32 subpasses) {
    const auto valid_index = [&](u32 s) { return s == l::subpass_external || s < subpasses; };
    if (!valid_index(src) || !valid_index(dst) || (src == l::subpass_external && dst == l::subpass_external)) {
        return false;
    }
    // VUID-VkSubpassDependency-srcSubpass-00864: no dependency backwards.
    if (src != l::subpass_external && dst != l::subpass_external && src > dst) return false;
    // Without synchronization2 the stage masks are non-zero.
    if (!src_stage || !dst_stage) return false;
    // BY_REGION, VIEW_LOCAL (multiview passes, checked by the caller) and
    // DEVICE_GROUP (one device).
    return !(flags & ~(l::dependency_by_region | l::dependency_view_local | l::dependency_device_group));
}

} // namespace

bool VulkanManager::RenderPassState::compatible(const RenderPassState& other) const {
    if (attachments.size() != other.attachments.size() || subpasses.size() != other.subpasses.size()) return false;
    for (usize i = 0; i < attachments.size(); ++i) {
        if (attachments[i].format != other.attachments[i].format ||
            attachments[i].samples != other.attachments[i].samples) return false;
    }
    const auto same_refs = [](const std::vector<AttachmentRef>& a, const std::vector<AttachmentRef>& b) {
        // References compare by attachment; trailing unused references match
        // an absent one ("Render Pass Compatibility").
        const usize n = std::max(a.size(), b.size());
        for (usize i = 0; i < n; ++i) {
            const u32 x = i < a.size() ? a[i].attachment : ~0u;
            const u32 y = i < b.size() ? b[i].attachment : ~0u;
            if (x != y) return false;
        }
        return true;
    };
    for (usize i = 0; i < subpasses.size(); ++i) {
        const auto& a = subpasses[i];
        const auto& b = other.subpasses[i];
        if (!same_refs(a.colors, b.colors) || !same_refs(a.inputs, b.inputs) || !same_refs(a.resolves, b.resolves) ||
            a.depth.attachment != b.depth.attachment || a.depth_resolve.attachment != b.depth_resolve.attachment ||
            a.view_mask != b.view_mask) {
            return false;
        }
    }
    return true;
}

void VulkanManager::impl_vkCreateRenderPass(Marshaler& m) {
    // VkResult vkCreateRenderPass(VkDevice, const VkRenderPassCreateInfo*,
    //     const VkAllocationCallbacks*, VkRenderPass*)
    std::lock_guard lock(m_queue_mutex);
    const auto device = m.arg_ptr(0), info = m.arg_ptr(1), output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    if (!info || !output || !m_devices.contains(device) || !m_backend) return;
    (void)m.write_u64(output, 0);
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    Reader r{m, wide};
    if (r.word(info, l::RenderPassCreateInfo_sType) != l::RenderPassCreateInfo_type ||
        r.word(info, l::RenderPassCreateInfo_flags)) return;
    const u32 attachment_count = r.word(info, l::RenderPassCreateInfo_attachmentCount);
    const u32 subpass_count = r.word(info, l::RenderPassCreateInfo_subpassCount);
    const u32 dependency_count = r.word(info, l::RenderPassCreateInfo_dependencyCount);
    const auto attachments = r.pointer(info, l::RenderPassCreateInfo_pAttachments);
    const auto subpasses = r.pointer(info, l::RenderPassCreateInfo_pSubpasses);
    const auto dependencies = r.pointer(info, l::RenderPassCreateInfo_pDependencies);
    if (!r.ok || !subpass_count || (attachment_count && !attachments) || (dependency_count && !dependencies)) return;
    RenderPassState pass;
    pass.device = device;
    for (u32 i = 0; i < attachment_count; ++i) {
        const GuestAddr a = attachments + u64{i} * l::AttachmentDescription_size(wide);
        if (r.word(a, l::AttachmentDescription_flags) & ~1u) return;  // MAY_ALIAS only
        pass.attachments.push_back({r.word(a, l::AttachmentDescription_format), r.word(a, l::AttachmentDescription_samples),
                                    r.word(a, l::AttachmentDescription_loadOp), r.word(a, l::AttachmentDescription_storeOp),
                                    r.word(a, l::AttachmentDescription_stencilLoadOp),
                                    r.word(a, l::AttachmentDescription_stencilStoreOp),
                                    r.word(a, l::AttachmentDescription_initialLayout),
                                    r.word(a, l::AttachmentDescription_finalLayout)});
    }
    const auto read_refs = [&](GuestAddr list, u32 n, std::vector<AttachmentRef>& out) {
        if (n && !list) return false;
        for (u32 i = 0; i < n; ++i) {
            const GuestAddr at = list + u64{i} * l::AttachmentReference_size(wide);
            out.push_back({r.word(at, l::AttachmentReference_attachment), r.word(at, l::AttachmentReference_layout), 0});
        }
        return r.ok;
    };
    for (u32 i = 0; i < subpass_count; ++i) {
        const GuestAddr s = subpasses + u64{i} * l::SubpassDescription_size(wide);
        SubpassDesc sub;
        if (r.word(s, l::SubpassDescription_flags) ||
            r.word(s, l::SubpassDescription_pipelineBindPoint) != l::bind_graphics) return;
        const u32 colors = r.word(s, l::SubpassDescription_colorAttachmentCount);
        if (colors > ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS) return;  // maxColorAttachments
        if (!read_refs(r.pointer(s, l::SubpassDescription_pInputAttachments),
                       r.word(s, l::SubpassDescription_inputAttachmentCount), sub.inputs) ||
            !read_refs(r.pointer(s, l::SubpassDescription_pColorAttachments), colors, sub.colors)) return;
        if (const auto resolves = r.pointer(s, l::SubpassDescription_pResolveAttachments)) {
            if (!read_refs(resolves, colors, sub.resolves)) return;
        }
        if (const auto depth = r.pointer(s, l::SubpassDescription_pDepthStencilAttachment)) {
            sub.depth = {r.word(depth, l::AttachmentReference_attachment), r.word(depth, l::AttachmentReference_layout), 0};
        }
        const u32 preserve = r.word(s, l::SubpassDescription_preserveAttachmentCount);
        const auto preserved = r.pointer(s, l::SubpassDescription_pPreserveAttachments);
        if (preserve && !preserved) return;
        for (u32 j = 0; j < preserve; ++j) sub.preserve.push_back(m.memory().read_u32(preserved + j * 4u).value_or(~0u));
        // Input attachments read every aspect unless the maintenance2
        // structure narrows them; colour attachments read colour.
        for (auto& ref : sub.inputs) {
            if (ref.attachment < pass.attachments.size()) ref.aspect = attachment_aspects(pass.attachments[ref.attachment]);
        }
        pass.subpasses.push_back(std::move(sub));
    }
    bool multiview_dependencies = false;
    for (auto node = r.pointer(info, l::RenderPassCreateInfo_pNext), n = GuestAddr{0}; node && n < 16; ++n) {
        const u32 kind = r.word(node, l::BaseOutStructure_sType);
        const auto tail = r.pointer(node, l::BaseOutStructure_pNext);
        if (!r.ok) return;
        if (kind == l::RenderPassMultiviewCreateInfo_type) {
            // VkRenderPassMultiviewCreateInfo: a view mask per subpass (or
            // none), view offsets per dependency, correlation masks.
            const u32 masks = r.word(node, l::RenderPassMultiviewCreateInfo_subpassCount);
            const auto mask_list = r.pointer(node, l::RenderPassMultiviewCreateInfo_pViewMasks);
            const u32 offsets = r.word(node, l::RenderPassMultiviewCreateInfo_dependencyCount);
            // VUID-VkRenderPassMultiviewCreateInfo-subpassCount / -dependencyCount
            // (0 or one per element), multiview needs the feature.
            if ((masks && masks != pass.subpasses.size()) || (masks && !mask_list) ||
                (offsets && offsets != dependency_count)) return;
            bool any_view = false;
            for (u32 j = 0; j < masks; ++j) {
                pass.subpasses[j].view_mask = m.memory().read_u32(mask_list + u64{j} * 4).value_or(0);
                any_view = any_view || pass.subpasses[j].view_mask;
            }
            // VUID-VkRenderPassMultiviewCreateInfo-multiview-06555: non-zero view
            // masks need the multiview feature; all-zero masks mean no multiview.
            if (any_view && !m_devices.at(device).multiview) return;
            multiview_dependencies = any_view;
            node = tail;
            continue;
        }
        if (kind != l::RenderPassInputAttachmentAspectCreateInfo_type) {
            // Fragment density map, QCOM tile structures: extensions this device
            // does not expose, skipped ("Valid Usage for Structure Pointer Chains").
            node = tail;
            continue;
        }
        // VkRenderPassInputAttachmentAspectCreateInfo (maintenance2).
        const u32 refs = r.word(node, l::RenderPassInputAttachmentAspectCreateInfo_aspectReferenceCount);
        const auto list = r.pointer(node, l::RenderPassInputAttachmentAspectCreateInfo_pAspectReferences);
        if (refs && !list) return;
        for (u32 j = 0; j < refs; ++j) {
            const GuestAddr at = list + u64{j} * l::InputAttachmentAspectReference_size(wide);
            const u32 subpass = r.word(at, l::InputAttachmentAspectReference_subpass);
            const u32 input = r.word(at, l::InputAttachmentAspectReference_inputAttachmentIndex);
            const u32 aspect = r.word(at, l::InputAttachmentAspectReference_aspectMask);
            if (subpass >= pass.subpasses.size() || input >= pass.subpasses[subpass].inputs.size() || !aspect) return;
            pass.subpasses[subpass].inputs[input].aspect = aspect;
        }
        node = tail;
    }
    for (u32 i = 0; i < dependency_count; ++i) {
        const GuestAddr d = dependencies + u64{i} * l::SubpassDependency_size(wide);
        const u32 flags = r.word(d, l::SubpassDependency_dependencyFlags);
        // VUID-VkSubpassDependency-dependencyFlags-02520: VIEW_LOCAL only in a
        // multiview render pass.
        if (((flags & l::dependency_view_local) && !multiview_dependencies) ||
            !valid_dependency(r.word(d, l::SubpassDependency_srcSubpass), r.word(d, l::SubpassDependency_dstSubpass),
                              r.word(d, l::SubpassDependency_srcStageMask), r.word(d, l::SubpassDependency_dstStageMask),
                              flags, subpass_count)) return;
        pass.note_external_dependency(r.word(d, l::SubpassDependency_srcSubpass),
                                      r.word(d, l::SubpassDependency_dstSubpass),
                                      r.word(d, l::SubpassDependency_srcStageMask),
                                      r.word(d, l::SubpassDependency_dstStageMask),
                                      r.word(d, l::SubpassDependency_srcAccessMask));
    }
    if (!r.ok || !finish_render_pass(pass, *m_backend)) return;
    const u64 handle = allocate_handle();
    if (m.write_u64(output, handle).is_err()) return;
    m_render_passes.emplace(handle, std::move(pass));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkCreateRenderPass2(Marshaler& m) {
    // VkResult vkCreateRenderPass2(VkDevice, const VkRenderPassCreateInfo2*,
    //     const VkAllocationCallbacks*, VkRenderPass*)
    std::lock_guard lock(m_queue_mutex);
    const auto device = m.arg_ptr(0), info = m.arg_ptr(1), output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    if (!info || !output || !m_devices.contains(device) || !m_backend) return;
    (void)m.write_u64(output, 0);
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    Reader r{m, wide};
    if (r.word(info, l::RenderPassCreateInfo2_sType) != l::RenderPassCreateInfo2_type ||
        r.word(info, l::RenderPassCreateInfo2_flags)) return;
    // VkRenderPassCreateInfo2::pNext: creation control/feedback, fragment
    // density map, QCOM tile memory: extensions not exposed, skipped.
    const u32 attachment_count = r.word(info, l::RenderPassCreateInfo2_attachmentCount);
    const u32 subpass_count = r.word(info, l::RenderPassCreateInfo2_subpassCount);
    const u32 dependency_count = r.word(info, l::RenderPassCreateInfo2_dependencyCount);
    const auto attachments = r.pointer(info, l::RenderPassCreateInfo2_pAttachments);
    const auto subpasses = r.pointer(info, l::RenderPassCreateInfo2_pSubpasses);
    const auto dependencies = r.pointer(info, l::RenderPassCreateInfo2_pDependencies);
    if (!r.ok || !subpass_count || (attachment_count && !attachments) || (dependency_count && !dependencies)) return;
    RenderPassState pass;
    pass.device = device;
    for (u32 i = 0; i < attachment_count; ++i) {
        const GuestAddr a = attachments + u64{i} * l::AttachmentDescription2_size(wide);
        // VkAttachmentDescriptionStencilLayout (separateDepthStencilLayouts):
        // the stencil aspect's layouts, which are tracked with the depth's.
        if (r.word(a, l::AttachmentDescription2_sType) != l::AttachmentDescription2_type ||
            (r.word(a, l::AttachmentDescription2_flags) & ~1u)) return;
        // Core 1.2 structure: accepted whatever the feature (the feature gates
        // the separate layouts, not the structure). Other sTypes (external
        // format resolve) belong to extensions not exposed: skipped.
        pass.attachments.push_back({r.word(a, l::AttachmentDescription2_format), r.word(a, l::AttachmentDescription2_samples),
                                    r.word(a, l::AttachmentDescription2_loadOp), r.word(a, l::AttachmentDescription2_storeOp),
                                    r.word(a, l::AttachmentDescription2_stencilLoadOp),
                                    r.word(a, l::AttachmentDescription2_stencilStoreOp),
                                    r.word(a, l::AttachmentDescription2_initialLayout),
                                    r.word(a, l::AttachmentDescription2_finalLayout)});
    }
    const auto read_ref = [&](GuestAddr at, AttachmentRef& out) {
        if (r.word(at, l::AttachmentReference2_sType) != l::AttachmentReference2_type) return false;
        // VkAttachmentReferenceStencilLayout (core 1.2) is accepted; other
        // sTypes are skipped.
        out = {r.word(at, l::AttachmentReference2_attachment), r.word(at, l::AttachmentReference2_layout),
               r.word(at, l::AttachmentReference2_aspectMask)};
        return r.ok;
    };
    const auto read_refs = [&](GuestAddr list, u32 n, std::vector<AttachmentRef>& out) {
        if (n && !list) return false;
        for (u32 i = 0; i < n; ++i) {
            AttachmentRef ref;
            if (!read_ref(list + u64{i} * l::AttachmentReference2_size(wide), ref)) return false;
            out.push_back(ref);
        }
        return true;
    };
    for (u32 i = 0; i < subpass_count; ++i) {
        const GuestAddr s = subpasses + u64{i} * l::SubpassDescription2_size(wide);
        SubpassDesc sub;
        if (r.word(s, l::SubpassDescription2_sType) != l::SubpassDescription2_type ||
            r.word(s, l::SubpassDescription2_flags) ||
            r.word(s, l::SubpassDescription2_pipelineBindPoint) != l::bind_graphics) return;
        sub.view_mask = r.word(s, l::SubpassDescription2_viewMask);
        // VUID-VkSubpassDescription2-multiview-06558: multiview needs the feature.
        if (sub.view_mask && !m_devices.at(device).multiview) return;
        const u32 colors = r.word(s, l::SubpassDescription2_colorAttachmentCount);
        if (colors > ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS) return;
        if (!read_refs(r.pointer(s, l::SubpassDescription2_pInputAttachments),
                       r.word(s, l::SubpassDescription2_inputAttachmentCount), sub.inputs) ||
            !read_refs(r.pointer(s, l::SubpassDescription2_pColorAttachments), colors, sub.colors)) return;
        if (const auto resolves = r.pointer(s, l::SubpassDescription2_pResolveAttachments)) {
            if (!read_refs(resolves, colors, sub.resolves)) return;
        }
        if (const auto depth = r.pointer(s, l::SubpassDescription2_pDepthStencilAttachment)) {
            if (!read_ref(depth, sub.depth)) return;
        }
        const u32 preserve = r.word(s, l::SubpassDescription2_preserveAttachmentCount);
        const auto preserved = r.pointer(s, l::SubpassDescription2_pPreserveAttachments);
        if (preserve && !preserved) return;
        for (u32 j = 0; j < preserve; ++j) sub.preserve.push_back(m.memory().read_u32(preserved + j * 4u).value_or(~0u));
        for (auto node = r.pointer(s, l::SubpassDescription2_pNext), n = GuestAddr{0}; node && n < 16; ++n) {
            const u32 kind = r.word(node, l::BaseOutStructure_sType);
            const auto tail = r.pointer(node, l::BaseOutStructure_pNext);
            if (!r.ok) return;
            if (kind != l::DepthStencilResolve_type) {
                // Fragment shading rate attachments, multisampled render to
                // single sampled, ...: extensions not exposed, skipped.
                node = tail;
                continue;
            }
            sub.depth_resolve_mode = r.word(node, l::SubpassDescriptionDepthStencilResolve_depthResolveMode);
            sub.stencil_resolve_mode = r.word(node, l::SubpassDescriptionDepthStencilResolve_stencilResolveMode);
            if (const auto target = r.pointer(node, l::SubpassDescriptionDepthStencilResolve_pDepthStencilResolveAttachment)) {
                if (!read_ref(target, sub.depth_resolve)) return;
            }
            node = tail;
        }
        // An input reference with aspectMask 0 reads every aspect.
        for (auto& ref : sub.inputs) {
            if (!ref.aspect && ref.attachment < pass.attachments.size()) {
                ref.aspect = attachment_aspects(pass.attachments[ref.attachment]);
            }
        }
        pass.subpasses.push_back(std::move(sub));
    }
    for (u32 i = 0; i < dependency_count; ++i) {
        const GuestAddr d = dependencies + u64{i} * l::SubpassDependency2_size(wide);
        // VkMemoryBarrier2 in pNext belongs to synchronization2 (not exposed): skipped.
        if (r.word(d, l::SubpassDependency2_sType) != l::SubpassDependency2_type ||
            (r.word(d, l::SubpassDependency2_viewOffset) &&
             !(r.word(d, l::SubpassDependency2_dependencyFlags) & l::dependency_view_local)) ||
            !valid_dependency(r.word(d, l::SubpassDependency2_srcSubpass), r.word(d, l::SubpassDependency2_dstSubpass),
                              r.word(d, l::SubpassDependency2_srcStageMask), r.word(d, l::SubpassDependency2_dstStageMask),
                              r.word(d, l::SubpassDependency2_dependencyFlags), subpass_count)) return;
        pass.note_external_dependency(r.word(d, l::SubpassDependency2_srcSubpass),
                                      r.word(d, l::SubpassDependency2_dstSubpass),
                                      r.word(d, l::SubpassDependency2_srcStageMask),
                                      r.word(d, l::SubpassDependency2_dstStageMask),
                                      r.word(d, l::SubpassDependency2_srcAccessMask));
    }
    if (!r.ok || !finish_render_pass(pass, *m_backend)) return;
    const u64 handle = allocate_handle();
    if (m.write_u64(output, handle).is_err()) return;
    m_render_passes.emplace(handle, std::move(pass));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyRenderPass(Marshaler& m) {
    std::lock_guard lock(m_queue_mutex);
    usize index = 1;
    const auto handle = read_handle64(m, index);
    const auto pass = m_render_passes.find(handle);
    if (pass != m_render_passes.end() && pass->second.device == m.arg_ptr(0)) {
        m_render_passes.erase(pass);
        ++m_object_epoch;
    }
}

void VulkanManager::impl_vkGetRenderAreaGranularity(Marshaler& m) {
    // void vkGetRenderAreaGranularity(VkDevice, VkRenderPass, VkExtent2D*):
    // any render area is as efficient as any other on an Apple GPU.
    usize index = 1;
    (void)read_handle64(m, index);
    const auto output = m.arg_ptr(index);
    if (!output) return;
    (void)m.write_u32(output, 1);
    (void)m.write_u32(output + 4, 1);
}

// =============================================================================
// Framebuffers
// =============================================================================

void VulkanManager::impl_vkCreateFramebuffer(Marshaler& m) {
    std::lock_guard lock(m_queue_mutex);
    const auto device = m.arg_ptr(0), info = m.arg_ptr(1), output = m.arg_ptr(3);
    const bool wide = m.cpu_is_64bit();
    m.set_return(l::validation_failed);
    if (!info || !output || !m_devices.contains(device)) return;
    (void)m.write_u64(output, 0);
    // pAllocator: host memory is the implementation's own; the callbacks are
    // accepted and not called (spec "Memory Allocation").
    Reader r{m, wide};
    const auto pass_handle = m.memory().read_u64(info + l::FramebufferCreateInfo_renderPass(wide));
    const u32 flags = r.word(info, l::FramebufferCreateInfo_flags);
    const bool imageless = flags == l::framebuffer_imageless;
    // VUID-VkFramebufferCreateInfo-flags-03189: IMAGELESS needs imagelessFramebuffer.
    if (r.word(info, l::FramebufferCreateInfo_sType) != l::FramebufferCreateInfo_type || !pass_handle ||
        (flags && !imageless) || (imageless && !m_devices.at(device).imageless_framebuffer)) {
        return;
    }
    // VkFramebufferAttachmentsCreateInfo: the imageless attachments' descriptions.
    std::vector<FramebufferState::AttachmentInfo> infos;
    bool have_infos = false;
    for (GuestAddr chain = r.pointer(info, l::FramebufferCreateInfo_pNext); chain;) {
        const u32 type = r.word(chain, l::BaseOutStructure_sType);
        const GuestAddr next = r.pointer(chain, l::BaseOutStructure_pNext);
        if (type != l::FramebufferAttachmentsCreateInfo_type) {
            // No other core or exposed structure extends VkFramebufferCreateInfo: skipped.
            chain = next;
            continue;
        }
        have_infos = true;
        const u32 info_count = r.word(chain, l::FramebufferAttachmentsCreateInfo_attachmentImageInfoCount);
        const GuestAddr list = r.pointer(chain, l::FramebufferAttachmentsCreateInfo_pAttachmentImageInfos);
        if (info_count && !list) return;
        for (u32 i = 0; i < info_count; ++i) {
            const GuestAddr at = list + u64{i} * l::FramebufferAttachmentImageInfo_size(wide);
            if (r.word(at, l::FramebufferAttachmentImageInfo_sType) != l::FramebufferAttachmentImageInfo_type ||
                r.pointer(at, l::FramebufferAttachmentImageInfo_pNext)) return;
            FramebufferState::AttachmentInfo entry;
            entry.flags = r.word(at, l::FramebufferAttachmentImageInfo_flags);
            entry.usage = r.word(at, l::FramebufferAttachmentImageInfo_usage);
            entry.width = r.word(at, l::FramebufferAttachmentImageInfo_width);
            entry.height = r.word(at, l::FramebufferAttachmentImageInfo_height);
            entry.layers = r.word(at, l::FramebufferAttachmentImageInfo_layerCount);
            const u32 format_count = r.word(at, l::FramebufferAttachmentImageInfo_viewFormatCount);
            const GuestAddr formats = r.pointer(at, l::FramebufferAttachmentImageInfo_pViewFormats);
            if (format_count && !formats) return;
            for (u32 k = 0; k < format_count; ++k) {
                const auto value = m.memory().read_u32(formats + u64{k} * 4);
                if (!value) return;
                entry.formats.push_back(value.value());
            }
            infos.push_back(std::move(entry));
        }
        chain = next;
    }
    // VUID-VkFramebufferCreateInfo-flags-03190: an imageless framebuffer
    // describes its attachments.
    if (imageless != have_infos) return;
    const u32 count = r.word(info, l::FramebufferCreateInfo_attachmentCount);
    const auto views = r.pointer(info, l::FramebufferCreateInfo_pAttachments);
    FramebufferState fb;
    fb.device = device;
    fb.render_pass = pass_handle.value();
    fb.width = r.word(info, l::FramebufferCreateInfo_width);
    fb.height = r.word(info, l::FramebufferCreateInfo_height);
    fb.layers = r.word(info, l::FramebufferCreateInfo_layers);
    fb.imageless = imageless;
    const auto pass = m_render_passes.find(fb.render_pass);
    const u32 max_extent = m_backend ? m_backend->max_texture_size() : 0;
    // VUID-VkFramebufferCreateInfo-width-00885..-layers-00890.
    if (!r.ok || pass == m_render_passes.end() || pass->second.device != device ||
        count != pass->second.attachments.size() || (count && !views && !imageless) || !fb.width || !fb.height ||
        !fb.layers || fb.width > max_extent || fb.height > max_extent || fb.layers > 2048) return;
    // Multiview (VUID-VkFramebufferCreateInfo-renderPass-02531/-04536): one
    // framebuffer layer; each attachment holds every view of the masks.
    u32 view_layers = 0;
    for (const auto& sub : pass->second.subpasses) view_layers = std::max<u32>(view_layers, std::bit_width(sub.view_mask));
    if (view_layers && fb.layers != 1) return;
    if (imageless) {
        // VUID-VkFramebufferCreateInfo-flags-03191..03205: one description per
        // attachment, covering the framebuffer, listing its format.
        if (infos.size() != count) return;
        for (u32 i = 0; i < count; ++i) {
            const auto& d = infos[i];
            if (d.width < fb.width || d.height < fb.height || d.layers < fb.layers ||
                std::ranges::find(d.formats, pass->second.attachments[i].format) == d.formats.end()) return;
        }
        fb.infos = std::move(infos);
    }
    for (u32 i = 0; !imageless && i < count; ++i) {
        const auto handle = m.memory().read_u64(views + u64{i} * sizeof(u64));
        if (!handle) return;
        const auto view = m_image_views.find(handle.value());
        if (view == m_image_views.end() || view->second.device != device) return;
        const auto image = m_images.find(view->second.image);
        if (image == m_images.end()) return;
        const auto& a = pass->second.attachments[i];
        const u32 mip = view->second.base_mip;
        // VUID-VkFramebufferCreateInfo-pAttachments-00880/00881/04533/04534/00883.
        if (view->second.format != a.format || image->second.samples != a.samples || view->second.mip_count < 1 ||
            std::max(1u, image->second.width >> mip) < fb.width || std::max(1u, image->second.height >> mip) < fb.height ||
            view->second.layer_count < std::max(fb.layers, view_layers)) return;
        fb.views.push_back(handle.value());
    }
    const u64 handle = allocate_handle();
    if (m.write_u64(output, handle).is_err()) return;
    m_framebuffers.emplace(handle, std::move(fb));
    m.set_return(VK_SUCCESS);
}

void VulkanManager::impl_vkDestroyFramebuffer(Marshaler& m) {
    std::lock_guard lock(m_queue_mutex);
    usize index = 1;
    const auto handle = read_handle64(m, index);
    const auto fb = m_framebuffers.find(handle);
    if (fb != m_framebuffers.end() && fb->second.device == m.arg_ptr(0)) {
        m_framebuffers.erase(fb);
        ++m_object_epoch;
    }
}

// =============================================================================
// Clears inside a render area
// =============================================================================

VulkanManager::AttachmentCopies::AttachmentCopies(::vitreo::graphics::GraphicsBackendDevice& backend)
    : m_backend(backend) {
    using Backend = ::vitreo::graphics::GraphicsBackendDevice;
    m_backend.stage_barrier(Backend::kStageFragment, Backend::kStageFragment | Backend::kStageCompute);
}

VulkanManager::AttachmentCopies::~AttachmentCopies() {
    using Backend = ::vitreo::graphics::GraphicsBackendDevice;
    // A later dependency on the attachment output covers the copies too (it
    // chains through this one).
    m_backend.stage_barrier(Backend::kStageCompute, Backend::kStageFragment);
}

bool VulkanManager::clear_view_region(u64 view_handle, u32 aspects, const std::array<u32, 4>& value, u32 x, u32 y,
                                      u32 width, u32 height, u32 base_layer, u32 layer_count) {
    const auto view_it = m_image_views.find(view_handle);
    if (view_it == m_image_views.end()) return false;
    const auto& view = view_it->second;
    const auto image_it = m_images.find(view.image);
    if (image_it == m_images.end() || !width || !height || !layer_count) return true;
    auto& image = image_it->second;
    const auto* f = vf::find(view.format);
    if (!f) return false;
    const u32 mip = view.base_mip;
    const u32 level_w = std::max(1u, image.width >> mip), level_h = std::max(1u, image.height >> mip);
    const bool whole = x == 0 && y == 0 && width == level_w && height == level_h;
    const u32 first = view.base_layer + base_layer;
    if (vf::is_depth_stencil(*f)) {
        if (!image.texture) return false;
        float depth;
        std::memcpy(&depth, &value[0], sizeof(depth));
        const u8 stencil = static_cast<u8>(value[1]);
        const bool clear_depth = (aspects & l::aspect_depth) && vf::has_depth(*f);
        const bool clear_stencil = (aspects & l::aspect_stencil) && vf::has_stencil(*f);
        if (!clear_depth && !clear_stencil) return true;
        if (whole) {
            return image.texture->clear_depth_stencil_aspects(depth, stencil, clear_depth, clear_stencil, mip, first,
                                                              layer_count);
        }
        // A rectangle: clear a scratch depth/stencil texture of the area and
        // copy it into each layer (the backend's region copy moves both planes).
        ::vitreo::graphics::BackendTexture2DDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.pixel_format = image.pixel_format;
        desc.sample_count = image.samples;
        desc.depth_stencil = true;
        auto scratch = m_backend->create_texture_2d(desc, nullptr, 0);
        if (!scratch) return false;
        const AttachmentCopies ordered(*m_backend);
        if (!clear_depth || !clear_stencil) {
            // Keep the uncleared aspect: copy the area out first.
            for (u32 layer = 0; layer < layer_count; ++layer) {
                if (!m_backend->copy_texture_2d_region(scratch.get(), 0, 0, image.texture.get(), x, y, width, height,
                                                       0, 0, mip, first + layer) ||
                    !scratch->clear_depth_stencil_aspects(depth, stencil, clear_depth, clear_stencil, 0, 0, 1) ||
                    !m_backend->copy_texture_2d_region(image.texture.get(), x, y, scratch.get(), 0, 0, width, height,
                                                       mip, first + layer, 0, 0)) return false;
            }
            return true;
        }
        if (!scratch->clear_depth_stencil(depth, stencil)) return false;
        for (u32 layer = 0; layer < layer_count; ++layer) {
            if (!m_backend->copy_texture_2d_region(image.texture.get(), x, y, scratch.get(), 0, 0, width, height, mip,
                                                   first + layer, 0, 0)) return false;
        }
        return true;
    }
    if (!(aspects & l::aspect_color)) return true;
    // Colour: VkClearColorValue is float for float/normalized formats and
    // int32/uint32 for integer ones (exact through Metal's double clear
    // colour up to 2^24, the precision of the backend's float clear).
    std::array<float, 4> color{};
    for (usize i = 0; i < 4; ++i) {
        if (f->numeric == vf::Numeric::Uint) color[i] = static_cast<float>(value[i]);
        else if (f->numeric == vf::Numeric::Sint) color[i] = static_cast<float>(static_cast<i32>(value[i]));
        else std::memcpy(&color[i], &value[i], sizeof(float));
    }
    if (image.image_type == l::image_type_3d) {
        // A 2D (array) view of a 3D image: its layers are depth slices.
        if (!image.texture3d) return false;
        if (whole) return image.texture3d->clear_render_target_slices(color, mip, first, layer_count);
        ::vitreo::graphics::BackendTexture2DDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.pixel_format = image.pixel_format;
        desc.render_target = true;
        auto scratch = m_backend->create_texture_2d(desc, nullptr, 0);
        if (!scratch || !scratch->clear_render_target_view(color, view.pixel_format, 0, 0, 1)) return false;
        const AttachmentCopies ordered(*m_backend);
        for (u32 layer = 0; layer < layer_count; ++layer) {
            ::vitreo::graphics::BackendTextureLocation dst{nullptr, image.texture3d.get(), mip, 0, x, y, first + layer};
            ::vitreo::graphics::BackendTextureLocation src{scratch.get(), nullptr, 0, 0, 0, 0, 0};
            if (!m_backend->copy_texture_elements(dst, src, width, height, 1)) return false;
        }
        return true;
    }
    if (!image.texture) return false;
    if (whole) return image.texture->clear_render_target_view(color, view.pixel_format, mip, first, layer_count);
    // A rectangle: clear a scratch texture of the area in the view's format
    // and copy the area into each layer, preserving every texel around it.
    ::vitreo::graphics::BackendTexture2DDesc desc{};
    desc.width = width;
    desc.height = height;
    desc.pixel_format = image.pixel_format;
    desc.pixel_format_view = view.pixel_format != image.pixel_format;
    desc.sample_count = image.samples;
    desc.render_target = true;
    auto scratch = m_backend->create_texture_2d(desc, nullptr, 0);
    if (!scratch || !scratch->clear_render_target_view(color, view.pixel_format, 0, 0, 1)) return false;
    const AttachmentCopies ordered(*m_backend);
    for (u32 layer = 0; layer < layer_count; ++layer) {
        if (!m_backend->copy_texture_2d_region(image.texture.get(), x, y, scratch.get(), 0, 0, width, height, mip,
                                               first + layer, 0, 0)) return false;
    }
    return true;
}

// =============================================================================
// Render pass instances
// =============================================================================

void VulkanManager::note_undefined_contents(CommandBufferState_& state) const {
    // Refpage VkAttachmentLoadOp: VK_ATTACHMENT_LOAD_OP_DONT_CARE leaves the
    // attachment's contents undefined inside the render area. Texels outside
    // it keep theirs, so only a render area of the whole level qualifies.
    auto& p = state.pass;
    p.undefined = {};
    const auto pass = m_render_passes.find(p.pass);
    if (pass == m_render_passes.end()) return;
    const auto& sub = pass->second.subpasses[p.subpass];
    // A view of a multiview subpass is a Metal pass of its own (submit_draw).
    if (sub.view_mask) return;
    const auto whole = [&](u32 attachment) {
        const auto view = m_image_views.find(p.views[attachment]);
        if (view == m_image_views.end()) return false;
        const auto image = m_images.find(view->second.image);
        if (image == m_images.end()) return false;
        const u32 mip = view->second.base_mip;
        return p.x == 0 && p.y == 0 && p.width == std::max(1u, image->second.width >> mip) &&
               p.height == std::max(1u, image->second.height >> mip);
    };
    for (usize i = 0; i < sub.colors.size() && i < 8; ++i) {
        const u32 attachment = sub.colors[i].attachment;
        if (attachment == l::attachment_unused) continue;
        const auto& a = pass->second.attachments[attachment];
        if (a.first_subpass == p.subpass && a.load == l::attachment_load_discard && whole(attachment)) {
            p.undefined.colors |= static_cast<u8>(1u << i);
        }
    }
    if (sub.depth.attachment != l::attachment_unused) {
        const auto& a = pass->second.attachments[sub.depth.attachment];
        if (a.first_subpass == p.subpass && whole(sub.depth.attachment)) {
            p.undefined.depth = a.load == l::attachment_load_discard;
            p.undefined.stencil = a.stencil_load == l::attachment_load_discard;
        }
    }
}

bool VulkanManager::start_subpass(CommandBufferState_& state) {
    const auto& p = state.pass;
    leave_subpass(state);
    note_undefined_contents(state);
    const auto pass = m_render_passes.find(p.pass);
    const auto fb = m_framebuffers.find(p.framebuffer);
    if (pass == m_render_passes.end() || fb == m_framebuffers.end()) return false;
    state.subpass_start = state.list->operation_count();
    state.subpass_waits = false;
    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return false;
    // Load operations of attachments first used by this subpass.
    for (u32 i = 0; i < pass->second.attachments.size(); ++i) {
        const auto& a = pass->second.attachments[i];
        if (a.first_subpass != p.subpass) continue;
        const auto* f = vf::find(a.format);
        if (!f) return false;
        u32 aspects = 0;
        if (vf::is_depth_stencil(*f)) {
            if (vf::has_depth(*f) && a.load == l::attachment_clear) aspects |= l::aspect_depth;
            if (vf::has_stencil(*f) && a.stencil_load == l::attachment_clear) aspects |= l::aspect_stencil;
        } else if (a.load == l::attachment_clear) {
            aspects = l::aspect_color;
        }
        if (!aspects) continue;
        if (i >= p.clear_values.size()) return false;
        const u32 mask = pass->second.subpasses[p.subpass].view_mask;
        if (mask) {
            // Multiview: the clear reaches the layers of the subpass's views.
            for (u32 view = 0; view < 32; ++view) {
                if (!(mask & (1u << view))) continue;
                if (!clear_view_region(p.views[i], aspects, p.clear_values[i], static_cast<u32>(p.x),
                                       static_cast<u32>(p.y), p.width, p.height, view, 1)) return false;
            }
            continue;
        }
        if (!clear_view_region(p.views[i], aspects, p.clear_values[i], static_cast<u32>(p.x),
                               static_cast<u32>(p.y), p.width, p.height, 0, fb->second.layers)) return false;
    }
    return true;
}

void VulkanManager::RenderPassState::note_external_dependency(u32 src, u32 dst, u32 src_stages, u32 dst_stages,
                                                                u32 src_access) {
    if (src == l::subpass_external) {
        enter_before |= backend_stages(src_stages, true);
        enter_after |= backend_stages(dst_stages, false);
    }
    if (dst == l::subpass_external) {
        leave_before |= backend_stages(src_stages, true);
        leave_after |= backend_stages(dst_stages, false);
    }
    if (!(src_access & (l::access_shader_write | l::access_memory_write))) return;
    shader_writes_enter |= src == l::subpass_external;
    shader_writes_leave |= dst == l::subpass_external;
}

bool VulkanManager::subpass_boundary_barrier(CommandBufferState_& state) {
    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return false;
    m_backend->attachment_barrier(nullptr);
    // A subpass reads what the one before wrote, in any of its stages.
    m_backend->stage_barrier(::vitreo::graphics::GraphicsBackendDevice::kStagesAll,
                             ::vitreo::graphics::GraphicsBackendDevice::kStagesAll);
    return true;
}

bool VulkanManager::finish_subpass(CommandBufferState_& state) {
    const auto& p = state.pass;
    const auto pass = m_render_passes.find(p.pass);
    const auto fb = m_framebuffers.find(p.framebuffer);
    if (pass == m_render_passes.end() || fb == m_framebuffers.end()) return false;
    if (!flush_hoisted(state)) return false;
    const auto& sub = pass->second.subpasses[p.subpass];
    ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
    if (!capture.active()) return false;
    const auto resolve = [&](u32 source_index, u32 target_index, bool depth, bool stencil) {
        const auto source_view = m_image_views.find(p.views[source_index]);
        const auto target_view = m_image_views.find(p.views[target_index]);
        if (source_view == m_image_views.end() || target_view == m_image_views.end()) return false;
        const auto source = m_images.find(source_view->second.image);
        const auto target = m_images.find(target_view->second.image);
        if (source == m_images.end() || target == m_images.end() || !source->second.texture ||
            !target->second.texture) return false;
        const u32 level_w = std::max(1u, target->second.width >> target_view->second.base_mip);
        const u32 level_h = std::max(1u, target->second.height >> target_view->second.base_mip);
        const bool whole = !p.x && !p.y && p.width == level_w && p.height == level_h;
        const u32 layer_end = sub.view_mask ? static_cast<u32>(std::bit_width(sub.view_mask)) : fb->second.layers;
        // Part of the subpass's color output, whatever encoder it takes.
        const AttachmentCopies ordered(*m_backend);
        for (u32 layer = 0; layer < layer_end; ++layer) {
            if (sub.view_mask && !(sub.view_mask & (1u << layer))) continue;  // multiview: the views only
            const u32 src_slice = source_view->second.base_layer + layer;
            const u32 dst_slice = target_view->second.base_layer + layer;
            auto* dst = target->second.texture.get();
            std::unique_ptr<::vitreo::graphics::BackendTexture2D> scratch;
            u32 into_slice = dst_slice, into_mip = target_view->second.base_mip;
            if (!whole) {
                // Resolve the whole level into scratch, then copy only the
                // render area: texels outside it must not change.
                ::vitreo::graphics::BackendTexture2DDesc desc = target->second.texture->desc();
                desc.width = level_w;
                desc.height = level_h;
                desc.mip_levels = 1;
                desc.array_size = 1;
                desc.heap = nullptr;
                desc.heap_offset = 0;
                scratch = m_backend->create_texture_2d(desc, nullptr, 0);
                if (!scratch) return false;
                dst = scratch.get();
                into_slice = 0;
                into_mip = 0;
            }
            bool ok;
            if (depth || stencil) {
                ok = (!depth || m_backend->resolve_depth_stencil_2d(dst, into_mip, into_slice, source->second.texture.get(),
                                                                    source_view->second.base_mip, src_slice, false)) &&
                     (!stencil || m_backend->resolve_depth_stencil_2d(dst, into_mip, into_slice, source->second.texture.get(),
                                                                      source_view->second.base_mip, src_slice, true));
            } else {
                ok = m_backend->resolve_texture_2d(dst, into_mip, into_slice, source->second.texture.get(),
                                                   source_view->second.base_mip, src_slice, target_view->second.pixel_format);
            }
            if (!ok) return false;
            if (scratch && !m_backend->copy_texture_2d_region(target->second.texture.get(), static_cast<u32>(p.x),
                                                              static_cast<u32>(p.y), scratch.get(), static_cast<u32>(p.x),
                                                              static_cast<u32>(p.y), p.width, p.height,
                                                              target_view->second.base_mip, dst_slice, 0, 0)) return false;
        }
        return true;
    };
    for (usize i = 0; i < sub.resolves.size(); ++i) {
        if (sub.resolves[i].attachment == l::attachment_unused) continue;
        if (!resolve(sub.colors[i].attachment, sub.resolves[i].attachment, false, false)) return false;
    }
    if (sub.depth_resolve.attachment != l::attachment_unused) {
        const auto* f = vf::find(pass->second.attachments[sub.depth.attachment].format);
        const bool depth = f && vf::has_depth(*f) && sub.depth_resolve_mode != l::resolve_none;
        const bool stencil = f && vf::has_stencil(*f) && sub.stencil_resolve_mode != l::resolve_none;
        if (!resolve(sub.depth.attachment, sub.depth_resolve.attachment, depth, stencil)) return false;
    }
    return true;
}

void VulkanManager::begin_render_pass(Marshaler& m, GuestAddr info, u32 contents) {
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    if (state.active_pass || !info || (contents != l::subpass_inline && contents != l::subpass_secondary)) return;
    const bool wide = m.cpu_is_64bit();
    Reader r{m, wide};
    const auto pass_handle = m.memory().read_u64(info + l::RenderPassBeginInfo_renderPass(wide));
    const auto fb_handle = m.memory().read_u64(info + l::RenderPassBeginInfo_framebuffer(wide));
    if (r.word(info, l::RenderPassBeginInfo_sType) != l::RenderPassBeginInfo_type || !pass_handle || !fb_handle) return;
    const auto pass = m_render_passes.find(pass_handle.value());
    const auto fb = m_framebuffers.find(fb_handle.value());
    if (pass == m_render_passes.end() || fb == m_framebuffers.end() || pass->second.device != state.device ||
        fb->second.device != state.device) return;
    // The chain: the imageless attachments (VkRenderPassAttachmentBeginInfo)
    // and a device group's render areas (one device: mask 1).
    std::vector<u64> views = fb->second.views;
    bool named_views = false;
    GuestAddr device_area = 0;  // VkDeviceGroupRenderPassBeginInfo::pDeviceRenderAreas[0]
    for (GuestAddr chain = r.pointer(info, l::RenderPassBeginInfo_pNext); chain;) {
        const u32 type = r.word(chain, l::BaseOutStructure_sType);
        const GuestAddr next = r.pointer(chain, l::BaseOutStructure_pNext);
        if (type == l::RenderPassAttachmentBeginInfo_type) {
            const u32 count = r.word(chain, l::RenderPassAttachmentBeginInfo_attachmentCount);
            const GuestAddr list = r.pointer(chain, l::RenderPassAttachmentBeginInfo_pAttachments);
            // VUID-VkRenderPassBeginInfo-framebuffer-03207/-03208: only for an
            // imageless framebuffer, one view per attachment.
            if (!fb->second.imageless || count != fb->second.infos.size() || (count && !list)) return;
            views.clear();
            for (u32 i = 0; i < count; ++i) {
                const auto handle = m.memory().read_u64(list + u64{i} * 8);
                if (!handle) return;
                const auto view = m_image_views.find(handle.value());
                if (view == m_image_views.end() || view->second.device != state.device) return;
                const auto image = m_images.find(view->second.image);
                if (image == m_images.end()) return;
                const auto& d = fb->second.infos[i];
                const u32 mip = view->second.base_mip;
                // VUID-VkRenderPassBeginInfo-framebuffer-03209..03219: the view
                // matches its description.
                if (image->second.flags != d.flags || image->second.usage != d.usage ||
                    std::max(1u, image->second.width >> mip) != d.width ||
                    std::max(1u, image->second.height >> mip) != d.height || view->second.layer_count != d.layers ||
                    std::ranges::find(d.formats, view->second.format) == d.formats.end() ||
                    view->second.format != pass->second.attachments[i].format ||
                    image->second.samples != pass->second.attachments[i].samples) return;
                views.push_back(handle.value());
            }
            named_views = true;
        } else if (type == l::DeviceGroupRenderPassBeginInfo_type) {
            // Core 1.1. One device: the mask is 1, and 0 or 1 device render
            // areas (VUID-VkDeviceGroupRenderPassBeginInfo-deviceMask-00905/-00906,
            // -deviceRenderAreaCount-00908). A device render area overrides
            // renderArea (refpage VkDeviceGroupRenderPassBeginInfo).
            if (r.word(chain, l::DeviceGroupRenderPassBeginInfo_deviceMask) != 1) return;
            const u32 areas = r.word(chain, l::DeviceGroupRenderPassBeginInfo_deviceRenderAreaCount);
            const auto area_list = r.pointer(chain, l::DeviceGroupRenderPassBeginInfo_pDeviceRenderAreas);
            if (!r.ok || areas > 1 || (areas && !area_list)) return;
            if (areas) device_area = area_list;
        }
        // Sample locations, render pass transform, per-view areas, stripes:
        // extensions this device does not expose, skipped.
        chain = next;
    }
    // VUID-VkRenderPassBeginInfo-framebuffer-03207: an imageless framebuffer's
    // views are named here.
    if (fb->second.imageless != named_views) return;
    // VUID-VkRenderPassBeginInfo-renderPass-00904: a compatible render pass.
    const auto fb_pass = m_render_passes.find(fb->second.render_pass);
    if (fb_pass != m_render_passes.end() && !pass->second.compatible(fb_pass->second)) return;
    const GuestAddr area = device_area ? device_area : info + l::RenderPassBeginInfo_renderArea(wide);
    const auto offset = area + l::Rect2D_offset(wide), extent = area + l::Rect2D_extent(wide);
    const i32 x = static_cast<i32>(m.memory().read_u32(offset + l::Offset2D_x(wide)).value_or(0));
    const i32 y = static_cast<i32>(m.memory().read_u32(offset + l::Offset2D_y(wide)).value_or(0));
    const u32 width = m.memory().read_u32(extent + l::Extent2D_width(wide)).value_or(0);
    const u32 height = m.memory().read_u32(extent + l::Extent2D_height(wide)).value_or(0);
    // VUID-VkRenderPassBeginInfo-pNext-02850..02853: inside the framebuffer.
    if (x < 0 || y < 0 || !width || !height || static_cast<u32>(x) >= fb->second.width ||
        static_cast<u32>(y) >= fb->second.height || width > fb->second.width - static_cast<u32>(x) ||
        height > fb->second.height - static_cast<u32>(y)) return;
    ActivePass active;
    active.pass = pass_handle.value();
    active.framebuffer = fb_handle.value();
    active.x = x;
    active.y = y;
    active.width = width;
    active.height = height;
    active.secondary_contents = contents == l::subpass_secondary;
    active.views = views;
    const u32 clear_count = r.word(info, l::RenderPassBeginInfo_clearValueCount);
    const auto clears = r.pointer(info, l::RenderPassBeginInfo_pClearValues);
    if (!r.ok || (clear_count && !clears)) return;
    // VUID-VkRenderPassBeginInfo-clearValueCount-00902: a value for every
    // attachment up to the last that clears.
    for (u32 i = 0; i < pass->second.attachments.size(); ++i) {
        const auto& a = pass->second.attachments[i];
        if ((a.load == l::attachment_clear || a.stencil_load == l::attachment_clear) && i >= clear_count) return;
    }
    for (u32 i = 0; i < clear_count; ++i) {
        std::array<u32, 4> value{};
        if (m.memory().read_bytes(clears + u64{i} * l::ClearValue_size(wide), reinterpret_cast<Byte*>(value.data()),
                                  sizeof(value)).is_err()) return;
        active.clear_values.push_back(value);
    }
    // Layout tracking: each attachment subresource enters in its initial
    // layout and leaves in its final one.
    for (u32 i = 0; i < pass->second.attachments.size(); ++i) {
        const auto view = m_image_views.find(views[i]);
        if (view == m_image_views.end()) return;
        const auto& a = pass->second.attachments[i];
        u32 layers = fb->second.layers;
        for (const auto& sub : pass->second.subpasses) layers = std::max<u32>(layers, std::bit_width(sub.view_mask));
        for (u32 layer = 0; layer < layers; ++layer) {
            state.recording->images.push_back({view->second.image, a.initial, a.final, a.initial == l::layout_undefined,
                                    view->second.base_mip, view->second.base_layer + layer});
        }
    }
    state.pass = std::move(active);
    state.active_pass = true;
    if (pass->second.enter_before && pass->second.enter_after) {
        ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
        if (capture.active()) m_backend->stage_barrier(pass->second.enter_before, pass->second.enter_after);
    }
    if ((pass->second.shader_writes_enter && !subpass_boundary_barrier(state)) || !start_subpass(state)) {
        state.active_pass = false;
        return;
    }
    state.recording_failed = false;
}

void VulkanManager::impl_vkCmdBeginRenderPass(Marshaler& m) {
    // void vkCmdBeginRenderPass(VkCommandBuffer, const VkRenderPassBeginInfo*, VkSubpassContents)
    std::shared_lock lock(m_queue_mutex.objects);
    begin_render_pass(m, m.arg_ptr(1), m.arg32(2));
}

void VulkanManager::impl_vkCmdBeginRenderPass2(Marshaler& m) {
    // void vkCmdBeginRenderPass2(VkCommandBuffer, const VkRenderPassBeginInfo*,
    //     const VkSubpassBeginInfo*)
    std::shared_lock lock(m_queue_mutex.objects);
    const bool wide = m.cpu_is_64bit();
    const auto begin = m.arg_ptr(2);
    if (!begin) return;
    const auto type = m.memory().read_u32(begin + l::SubpassBeginInfo_sType(wide));
    const auto contents = m.memory().read_u32(begin + l::SubpassBeginInfo_contents(wide));
    if (!type || type.value() != l::SubpassBeginInfo_type || !contents) return;
    begin_render_pass(m, m.arg_ptr(1), contents.value());
}

void VulkanManager::impl_vkCmdNextSubpass(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    const u32 contents = m.arg32(1);
    const auto pass = m_render_passes.find(state.pass.pass);
    if (!state.active_pass || pass == m_render_passes.end() || state.pass.subpass + 1 >= pass->second.subpasses.size() ||
        (contents != l::subpass_inline && contents != l::subpass_secondary)) return;
    if (!finish_subpass(state) || !subpass_boundary_barrier(state)) return;
    ++state.pass.subpass;
    state.pass.secondary_contents = contents == l::subpass_secondary;
    if (!start_subpass(state)) return;
    state.recording_failed = false;
}

void VulkanManager::impl_vkCmdNextSubpass2(Marshaler& m) {
    // void vkCmdNextSubpass2(VkCommandBuffer, const VkSubpassBeginInfo*, const VkSubpassEndInfo*)
    const bool wide = m.cpu_is_64bit();
    const auto begin = m.arg_ptr(1);
    const auto end = m.arg_ptr(2);
    if (!begin || !end) return;
    const auto contents = m.memory().read_u32(begin + l::SubpassBeginInfo_contents(wide));
    if (!contents) return;
    // Re-enter through the 1.0 command with the contents in argument 1.
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    const auto pass = m_render_passes.find(state.pass.pass);
    if (!state.active_pass || pass == m_render_passes.end() || state.pass.subpass + 1 >= pass->second.subpasses.size() ||
        (contents.value() != l::subpass_inline && contents.value() != l::subpass_secondary)) return;
    if (!finish_subpass(state) || !subpass_boundary_barrier(state)) return;
    ++state.pass.subpass;
    state.pass.secondary_contents = contents.value() == l::subpass_secondary;
    if (!start_subpass(state)) return;
    state.recording_failed = false;
}

void VulkanManager::impl_vkCmdEndRenderPass(Marshaler& m) {
    std::shared_lock lock(m_queue_mutex.objects);
    const auto command = m_command_buffers.find(m.arg_ptr(0));
    if (command == m_command_buffers.end() || command->second.state != CommandBufferState::Recording ||
        command->second.recording_failed) return;
    auto& state = command->second;
    state.recording_failed = true;
    const auto pass = m_render_passes.find(state.pass.pass);
    // VUID-vkCmdEndRenderPass-None-00910: in the last subpass.
    if (!state.active_pass || pass == m_render_passes.end() ||
        state.pass.subpass + 1 != pass->second.subpasses.size()) return;
    if (!finish_subpass(state)) return;
    // The next render pass may continue this one's encoder when it loads the
    // same attachments: only what the pass's external dependency makes
    // visible needs a boundary, and later barriers bring their own.
    if (pass->second.shader_writes_leave && !subpass_boundary_barrier(state)) return;
    if (pass->second.leave_before && pass->second.leave_after) {
        ::vitreo::graphics::BackendCommandListCapture capture(state.list.get());
        if (capture.active()) m_backend->stage_barrier(pass->second.leave_before, pass->second.leave_after);
    }
    state.active_pass = false;
    state.pass = {};
    leave_subpass(state);
    state.recording_failed = false;
}

void VulkanManager::impl_vkCmdEndRenderPass2(Marshaler& m) {
    // void vkCmdEndRenderPass2(VkCommandBuffer, const VkSubpassEndInfo*)
    const bool wide = m.cpu_is_64bit();
    const auto end = m.arg_ptr(1);
    if (!end) return;
    const auto type = m.memory().read_u32(end + l::SubpassEndInfo_sType(wide));
    if (!type || type.value() != l::SubpassEndInfo_type) return;
    impl_vkCmdEndRenderPass(m);
}

bool VulkanManager::subpass_render_pass(const CommandBufferState_& state, ::vitreo::graphics::BackendRenderPassDesc& out) const {
    const auto pass = m_render_passes.find(state.pass.pass);
    const auto fb = m_framebuffers.find(state.pass.framebuffer);
    if (!state.active_pass || pass == m_render_passes.end() || fb == m_framebuffers.end()) return false;
    const auto& sub = pass->second.subpasses[state.pass.subpass];
    out = {};
    out.preserve_color_contents = true;
    bool any = false;
    for (usize i = 0; i < sub.colors.size(); ++i) {
        const auto& ref = sub.colors[i];
        if (ref.attachment == l::attachment_unused) continue;
        const auto view = m_image_views.find(state.pass.views[ref.attachment]);
        if (view == m_image_views.end()) return false;
        const auto image = m_images.find(view->second.image);
        if (image == m_images.end()) return false;
        if (image->second.image_type == l::image_type_3d) {
            out.color_targets_3d[i] = image->second.texture3d.get();
            out.color_depth_planes[i] = view->second.base_layer;
        } else {
            out.color_targets[i] = image->second.texture.get();
            out.color_slices[i] = view->second.base_layer;
        }
        out.color_formats[i] = view->second.pixel_format;
        out.color_levels[i] = view->second.base_mip;
        out.color_array_sizes[i] = fb->second.layers;
        any = true;
    }
    if (sub.depth.attachment != l::attachment_unused) {
        const auto view = m_image_views.find(state.pass.views[sub.depth.attachment]);
        if (view == m_image_views.end()) return false;
        const auto image = m_images.find(view->second.image);
        if (image == m_images.end()) return false;
        out.depth_stencil_target = image->second.texture.get();
        out.depth_level = view->second.base_mip;
        out.depth_slice = view->second.base_layer;
        out.depth_array_size = fb->second.layers;
        any = true;
    }
    if (!any) {
        // A subpass without attachments rasterizes over the framebuffer.
        out.attachmentless_width = fb->second.width;
        out.attachmentless_height = fb->second.height;
        out.attachmentless_layers = fb->second.layers;
    }
    return true;
}

} // namespace vitreo::winapi::vulkan
