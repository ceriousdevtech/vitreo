// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d12_replay_bindings.cpp
/// @brief Root-signature and descriptor resolution for a draw or
///        dispatch, and the root-constant upload ring.
///        Split out of d3d12_replay.cpp as verbatim code motion.

#include "winapi/graphics/d3d12/d3d12_replay_internal.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"
#include "winapi/graphics/common/d3d_sampler.hpp"
#include "winapi/graphics/d3d11/d3d11_format_caps.hpp"
#include "graphics/contracts/format_converter.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "graphics/shaders/compile_profile.hpp"
#include <vitreo/ab_cycle.hpp>

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <atomic>
#include <cstring>
#include <tuple>

namespace vitreo::winapi::inline d3d12 {

namespace {

[[nodiscard]] u32 set_of_range(u32 range_type) {
    switch (range_type) {
    case D3D12_DESCRIPTOR_RANGE_TYPE_SRV: return SET_SRV;
    case D3D12_DESCRIPTOR_RANGE_TYPE_UAV: return SET_UAV;
    case D3D12_DESCRIPTOR_RANGE_TYPE_CBV: return SET_CBV;
    default: return SET_SAMPLER;
    }
}

[[nodiscard]] bool visible_to(u32 visibility, u32 stage) {
    if (stage == STAGE_COMPUTE) return true;  // compute sees every parameter
    if (visibility == D3D12_SHADER_VISIBILITY_ALL) return true;
    switch (stage) {
    case STAGE_VERTEX: return visibility == D3D12_SHADER_VISIBILITY_VERTEX;
    case STAGE_AMPLIFICATION: return visibility == D3D12_SHADER_VISIBILITY_AMPLIFICATION;
    case STAGE_MESH: return visibility == D3D12_SHADER_VISIBILITY_MESH;
    default: return visibility == D3D12_SHADER_VISIBILITY_PIXEL;
    }
}

[[nodiscard]] D3DSamplerFields sampler_fields(const SamplerState& s) {
    D3DSamplerFields fields{};
    fields.filter = s.filter;
    fields.address_u = s.address_u;
    fields.address_v = s.address_v;
    fields.address_w = s.address_w;
    fields.mip_lod_bias = s.mip_lod_bias;
    fields.max_anisotropy = s.max_anisotropy;
    fields.comparison_func = s.comparison_func;
    for (usize c = 0; c < 4; ++c) {
        std::memcpy(&fields.border[c], &s.border[c], 4);
    }
    fields.min_lod = s.min_lod;
    fields.max_lod = s.max_lod;
    fields.flags = s.flags;
    return fields;
}

}  // namespace

::vitreo::graphics::BackendDescriptorTable* Replayer::table(
    u32 stage, u32 set, u32 slots, ::vitreo::graphics::BackendDescriptorClass klass) {
    auto& entry = rr.tables[stage][set];
    if (!entry || entry->slot_count() < slots) {
        ::vitreo::graphics::BackendDescriptorTableDesc desc{};
        desc.slot_count = std::max(slots, entry ? entry->slot_count() : 0u);
        desc.slot_class = klass;
        entry = f.m_backend.create_descriptor_table(desc);
    }
    return entry.get();
}

[[nodiscard]] static u64 aligned_upload_size(usize bytes, u64 alignment) {
    return (bytes + alignment - 1) & ~(alignment - 1);
}

bool Replayer::upload(const void* data, usize bytes,
                      ::vitreo::graphics::BackendBuffer*& buffer, u64& offset,
                      const u8** uploaded, ::vitreo::graphics::frame_profile::Counter category,
                      u64 alignment) {
    namespace fp = ::vitreo::graphics::frame_profile;
    const u64 start = m_time_dispatch_uploads ? fp::now_ns() : 0;
    u8* host = nullptr;
    const bool reserved = reserve(bytes, buffer, offset, host, alignment);
    if (reserved) {
        std::memcpy(host, data, bytes);
        if (uploaded != nullptr) *uploaded = host;
    }
    if (start != 0) [[unlikely]] {
        fp::add(fp::Time::DispatchUpload, fp::now_ns() - start);
        if (reserved && category != fp::Counter::Count) {
            fp::add(category, aligned_upload_size(bytes, alignment));
        }
    }
    return reserved;
}

bool Replayer::upload_heap_window_params(std::span<const u32> params,
                                        ::vitreo::graphics::BackendBuffer*& buffer,
                                        u64& offset) {
    namespace fp = ::vitreo::graphics::frame_profile;
    const usize bytes = params.size_bytes();
    constexpr auto category = fp::Counter::DispatchUploadWindowParamsBytes;
    if (!switches::d3d12::d3d12_reuse_heap_window_params.enabled()) {
        return upload(params.data(), bytes, buffer, offset, nullptr, category);
    }
    for (const unsigned index : {m_window_param_recent, m_window_param_recent ^ 1u}) {
        const auto& memo = m_window_param_uploads[index];
        if (memo.bytes.size() != bytes ||
            std::memcmp(memo.bytes.data(), params.data(), bytes) != 0) {
            continue;
        }
        m_window_param_recent = index;
        buffer = memo.buffer;
        offset = memo.offset;
        if (fp::enabled()) [[unlikely]] fp::add(fp::Counter::WindowParamUploadHits);
        return true;
    }
    const u8* uploaded = nullptr;
    // The shader reads these words alone, through an address that needs no
    // more than a uint's alignment.
    constexpr u64 kParamsAlignment = 16;
    if (!upload(params.data(), bytes, buffer, offset, &uploaded, category, kParamsAlignment)) {
        return false;
    }
    m_window_param_recent ^= 1u;
    m_window_param_uploads[m_window_param_recent] = {{uploaded, bytes}, buffer, offset};
    return true;
}

bool Replayer::upload_cbv_payload(u32 stage, std::span<const u32> words, CbvPayload payload,
                                  ::vitreo::graphics::BackendBuffer*& buffer, u64& offset,
                                  ::vitreo::graphics::frame_profile::Counter category) {
    namespace fp = ::vitreo::graphics::frame_profile;
    UploadMemo& memo = m_cbv_payload_uploads[stage][static_cast<usize>(payload)];
    const usize bytes = words.size_bytes();
    if (memo.bytes.size() == bytes &&
        std::memcmp(memo.bytes.data(), words.data(), bytes) == 0) {
        buffer = memo.buffer;
        offset = memo.offset;
        if (stage == STAGE_COMPUTE ? m_time_dispatch_uploads : fp::enabled()) [[unlikely]] {
            fp::add(fp::Counter::CbvPayloadUploadHits);
        }
        return true;
    }
    const u8* uploaded = nullptr;
    if (!upload(words.data(), bytes, buffer, offset, &uploaded, category)) return false;
    // upload() may rotate the chunk and clear this memo. The array itself
    // stays in place, and the new slice belongs to the new active chunk.
    memo = {{uploaded, bytes}, buffer, offset};
    return true;
}

bool Replayer::reserve(usize bytes, ::vitreo::graphics::BackendBuffer*& buffer,
                       u64& offset, u8*& out, u64 alignment) {
    const u64 size = aligned_upload_size(bytes, alignment);
    if (size > CONSTANT_CHUNK_BYTES) return false;
    if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
        ::vitreo::graphics::frame_profile::add(::vitreo::graphics::frame_profile::Counter::UploadBytes, size);
    }
    auto& current = rr.current;
    u64 at = aligned_upload_size(current.used, alignment);
    if (!current.heap || at + size > CONSTANT_CHUNK_BYTES) {
        at = 0;
        m_window_param_uploads = {};
        m_cbv_payload_uploads = {};
        if (current.heap) {
            current.retire_generation = generation();
            rr.retired.push_back(std::move(current));
            current = {};
        }
        for (auto it = rr.retired.begin(); it != rr.retired.end(); ++it) {
            if (f.m_backend.generation_complete(it->retire_generation)) {
                current = std::move(*it);
                current.used = 0;
                rr.retired.erase(it);
                break;
            }
        }
        if (!current.heap && translation_ != nullptr) {
            auto& pool = *translation_->pool;
            current = pool.take_chunk(f.m_backend, pool.uploads, CONSTANT_CHUNK_BYTES);
        }
        if (!current.heap) {
            ::vitreo::graphics::BackendHeapDesc desc{};
            desc.size = CONSTANT_CHUNK_BYTES;
            desc.cpu_visible = true;
            desc.buffers_only = true;
            current.heap = f.m_backend.create_heap(desc);
            current.used = 0;
            if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
                ::vitreo::graphics::frame_profile::add(
                    ::vitreo::graphics::frame_profile::Counter::UploadChunks);
            }
            if (!current.heap) return false;
        }
    }
    auto* host = static_cast<u8*>(current.heap->host_pointer());
    if (host == nullptr) return false;
    if (alignment == D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT && size > bytes) {
        std::memset(host + at + bytes, 0, size - bytes);
    }
    out = host + at;
    buffer = current.heap->buffer();
    offset = at;
    current.used = at + size;
    return true;
}

namespace {
/// An SRV's Shader4ComponentMapping for the backend: 0 for the identity
/// (D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING), else the D3D12 encoding.
[[nodiscard]] u16 component_mapping(const Descriptor& d) {
    const u32 mapping = d.component_mapping & 0x1FFFu;
    return mapping == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING || mapping == 0
               ? u16{0}
               : static_cast<u16>(mapping | 0x1000u);
}

void trace_srv_lod_view(unsigned slot, const Descriptor& d) {
    static std::atomic<bool> announced{false};
    static std::atomic<u32> nonzero{0};
    if (!announced.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr, "[d3d12-srv-lod] texture view trace active; "
                             "reporting nonzero ResourceMinLODClamp requests\n");
    }
    if (d.min_lod != 0.0f &&
        nonzero.fetch_add(1, std::memory_order_relaxed) < 16u) {
        std::fprintf(stderr, "[d3d12-srv-lod] slot=%u dimension=%u "
                             "min_lod=%.9g first_mip=%u mip_levels=%u\n",
                     slot, d.dimension, static_cast<double>(d.min_lod),
                     d.most_detailed_mip, d.mip_levels);
    }
}
}  // namespace

/// Every replay thread (parallel-replay workers, and window resolves on any of
/// them) makes and finds a resource's typed views: one at a time.
static std::mutex typed_views_mutex;

u32 Replayer::bind_view_typed_buffer(::vitreo::graphics::BackendDescriptorTable& t,
                                     unsigned slot, const Descriptor& d,
                                     bool uav, bool& bound, Resource* r,
                                     ::vitreo::graphics::BackendBuffer* buffer,
                                     u32 view_dxgi) {
    // A typed buffer view: a texture buffer over the element window,
    // decoded by the view's format.
    // Learn (D3D12_BUFFER_SRV / D3D12_BUFFER_UAV): FirstElement is a
    // UINT64 element index. The byte offset is the resource's
    // placement plus FirstElement times the element size. A product
    // that does not fit in 64 bits must not wrap onto a low offset.
    // A format with no texture storage here (A4B4G4R4) is read as
    // raw memory only.
    const u32 texel = dxgi_element_bytes(d.format);
    const u32 element =
        texel != 0 ? texel : typed_raw_element_bytes(d.format);
    if (element == 0 || r->offset % element != 0) {
        unimplemented("ExecuteCommandLists",
                      "a typed buffer view of this format");
        t.clear_slot(slot);
        return 0;
    }
    if (d.first_element > (~u64{0}) / element ||
        d.first_element * static_cast<u64>(element) >
            ~u64{0} - r->offset) {
        unimplemented("ExecuteCommandLists",
                      "a typed buffer view whose first element does "
                      "not fit the backend's element index");
        t.clear_slot(slot);
        return 0;
    }
    const u64 first = r->offset / element + d.first_element;
    const u16 mapping = uav ? u16{0} : component_mapping(d);
    // The view read as raw memory (graphics::kTypedBufferRaw): the
    // shader reads the element bytes through the buffer's device
    // address and converts the format itself. Used when the
    // backend cannot alias the storage as a texture: a reserved
    // buffer (Metal makes no texture of a placement sparse buffer),
    // or a view whose texture the backend refused.
    // The shader applies an SRV's Shader4ComponentMapping and runs
    // typed UAV atomics on the element words itself
    // (dxbc_to_spirv_typed_raw.cpp).
    const auto bind_raw = [&]() -> u32 {
        namespace fp = ::vitreo::graphics::frame_profile;
        const u64 byte = first * static_cast<u64>(element);
        // The view's bytes (NumElements of its format): all a UAV write
        // through it can reach (hazard ranges, set_buffer_extent).
        const u64 view_bytes = static_cast<u64>(d.num_elements) * element;
        const bool profile = fp::WindowResolveScope::active();
        const auto pack = [&](u64 address, u32 known_width) {
            if (profile) [[unlikely]] fp::add(fp::Counter::WindowTypedRawDecodeCalls);
            const fp::Scope decode(fp::Time::WindowTypedRawDecode, profile);
            return typed_raw_layout(
                d.format, address, d.num_elements,
                mapping != 0 ? u32{mapping} : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                m_typed_raw_words, known_width);
        };
        const auto invalid_layout = [&]() -> u32 {
            unimplemented("ExecuteCommandLists",
                          "a typed buffer view of this format read "
                          "as raw memory");
            t.clear_slot(slot);
            return 0;
        };
        const auto raw_entry = [&] {
            return ::vitreo::graphics::kTypedBufferRaw |
                   (d3d11::dxgi_format_has_alpha(d.format)
                        ? 0u
                        : ::vitreo::graphics::kTypedBufferAlphaMissing);
        };
        if (raw_typed_buffers_ && !f.m_stage_capturing &&
            switches::d3d12::d3d12_optimize_typed_raw_binding.enabled()) {
            // Validate and pack the format before publishing any slot word.
            // The native bind supplies the exact address it kept resident.
            if (!pack(0, element)) return invalid_layout();
            u64 address = 0;
            if (t.set_buffer(slot, buffer, byte, &address)) {
                t.set_buffer_extent(slot, view_bytes);
                m_typed_raw_words[0] = static_cast<u32>(address);
                m_typed_raw_words[1] = static_cast<u32>(address >> 32);
                bound = true;
                return raw_entry();
            }
            // A backend or capture can decline immediate address output.
            // Retain the original binding and diagnostics on that path.
        }
        u64 base = 0;
        {
            const fp::Scope address(fp::Time::WindowTypedRawAddress, profile);
            base = buffer->device_address();
        }
        if (profile) [[unlikely]] fp::add(fp::Counter::WindowTypedRawAddressCalls);
        if (base == 0 || byte > ~u64{0} - base || !pack(base + byte, 0)) return invalid_layout();
        // The slot holds the buffer: that is what makes it resident
        // and orders it against copies. The shader does not read
        // the slot itself for a raw view.
        bound = t.set_buffer(slot, buffer, byte);
        if (!bound) {
            t.clear_slot(slot);
            return 0;
        }
        t.set_buffer_extent(slot, view_bytes);
        return raw_entry();
    };
    // A shader reads every typed view of a heap window as memory
    // (DxbcTranslator::typed_view_is_memory).
    if (raw_typed_buffers_ || r->reserved || texel == 0) return bind_raw();
    const Resource::TypedViewKey key{view_dxgi, first, d.num_elements, uav,
                                     mapping};
    // The views are node-held and live as long as the resource.
    std::unique_lock<std::mutex> typed_views_hold(typed_views_mutex);
    auto found = r->typed_views.find(key);
    if (found == r->typed_views.end()) {
        auto view =
            mapping != 0
                ? f.m_backend.create_mapped_texture_buffer(
                      *buffer, ::vitreo::graphics::pixel_format_from_dxgi(d.format),
                      first, d.num_elements, mapping)
                : f.m_backend.create_texture_buffer(
                      *buffer, ::vitreo::graphics::pixel_format_from_dxgi(view_dxgi),
                      first, d.num_elements, uav);
        if (!view) {
            // The backend made no texture of this view (a format
            // it has no texture buffer for, an offset its texture
            // cannot name, or a mapping it cannot apply): read it
            // as raw memory, which applies the mapping itself.
            typed_views_hold.unlock();
            return bind_raw();
        }
        found = r->typed_views.emplace(key, std::move(view)).first;
    }
    ::vitreo::graphics::BackendTextureBuffer* const typed_view = found->second.get();
    typed_views_hold.unlock();
    // The texture starts element_bias() elements below FirstElement
    // when that element is not on the backend's alignment. The
    // shader adds the bias (push block for a non-table shader model
    // 5.0 translation, typed_buffer_bias_buffer for a descriptor
    // table). A bias that does not fit the packed entry cannot be
    // reported, so the slot stays empty.
    const u32 bias = typed_view->element_bias();
    if (bias > ::vitreo::graphics::kTypedBufferBiasMask) {
        unimplemented("ExecuteCommandLists",
                      "a typed buffer view whose element bias does "
                      "not fit the size-table entry");
        t.clear_slot(slot);
        return 0;
    }
    bound = t.set_texture_buffer(slot, typed_view);
    if (!bound) {
        t.clear_slot(slot);
        return 0;
    }
    // The size-table entry: the bias, and kTypedBufferAlphaMissing
    // when the format has no alpha so a load past the view returns
    // alpha 1 (D3D11.3 19.1.3.3). The caller stores it in the push
    // block (shader model 5.0) and in the per-slot bias buffer.
    return (bias & ::vitreo::graphics::kTypedBufferBiasMask) |
           (d3d11::dxgi_format_has_alpha(d.format)
                ? 0u
                : ::vitreo::graphics::kTypedBufferAlphaMissing);
}

static bool install_window_buffer(::vitreo::graphics::BackendDescriptorTable& table,
                                  unsigned slot,
                                  const ::vitreo::graphics::BackendBuffer* buffer, u64 offset) {
    namespace fp = ::vitreo::graphics::frame_profile;
    const fp::WindowNativeSlotScope scope(fp::Time::WindowOrdinaryBufferInstall,
                                         fp::Counter::WindowOrdinaryBufferInstallCalls);
    return table.set_buffer(slot, buffer, offset);
}

u32 Replayer::bind_view_buffer(::vitreo::graphics::BackendDescriptorTable& t,
                               unsigned slot, const Descriptor& d, bool uav,
                               bool& bound, Resource* r, u32 view_dxgi,
                               bool buffer_view) {
    ::vitreo::graphics::BackendBuffer* buffer = r->buffer();
    const bool is_buffer_view =
        uav ? d.dimension == D3D12_UAV_DIMENSION_BUFFER
            : d.dimension == D3D12_SRV_DIMENSION_BUFFER;
    if (buffer == nullptr || !is_buffer_view) {
        t.clear_slot(slot);
        return 0;
    }
    const bool raw = (d.flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
    static_assert(D3D12_BUFFER_SRV_FLAG_RAW == D3D12_BUFFER_UAV_FLAG_RAW);
    const bool typed = !raw && d.structure_stride == 0;
    if (typed && !buffer_view) {
        return bind_view_typed_buffer(t, slot, d, uav, bound, r, buffer,
                                      view_dxgi);
    }
    // A typed descriptor in a slot the shader declared raw or structured
    // (ByteAddressBuffer / StructuredBuffer over a Buffer<uint> view, which
    // D3D12 drivers read as the view's memory): the shader reads the
    // view's bytes, FirstElement and NumElements counted in elements of
    // the view's format.
    u64 typed_element = 0;
    if (typed) {
        const u32 texel = dxgi_element_bytes(d.format);
        typed_element = texel != 0 ? texel : typed_raw_element_bytes(d.format);
        if (typed_element == 0) {
            unimplemented("ExecuteCommandLists",
                          "a typed buffer view of this format in a raw or "
                          "structured slot");
            t.clear_slot(slot);
            return 0;
        }
    }
    const u64 stride = raw ? 4u : typed ? typed_element : d.structure_stride;
    // FirstElement is a UINT64 element index (Learn, D3D12_BUFFER_SRV /
    // D3D12_BUFFER_UAV). The byte offset is the resource's placement
    // plus FirstElement times the element stride: 4 for a raw view,
    // StructureByteStride for a structured view. A product that does
    // not fit in 64 bits must not wrap onto a low offset.
    u64 offset = 0;
    bool valid_offset = false;
    {
        namespace fp = ::vitreo::graphics::frame_profile;
        const bool profile = !typed && fp::WindowResolveScope::active();
        if (profile) [[unlikely]] fp::add(fp::Counter::WindowRawAddressResolveCalls);
        const fp::Scope resolve(fp::Time::WindowRawAddressResolve, profile);
        valid_offset = stride != 0 && d.first_element <= (~u64{0} - r->offset) / stride;
        if (valid_offset) offset = r->offset + d.first_element * stride;
    }
    if (!valid_offset) {
        unimplemented("ExecuteCommandLists",
                      "a buffer view whose byte offset does not fit in "
                      "64 bits");
        t.clear_slot(slot);
        return 0;
    }
    bound = install_window_buffer(t, slot, buffer, offset);
    // NumElements times the stride: all a UAV write through the view can
    // reach (hazard ranges, set_buffer_extent).
    if (bound) t.set_buffer_extent(slot, static_cast<u64>(d.num_elements) * stride);
    if (!bound) {
        // Pointer-width Metal offsets hold this on arm64. A backend
        // whose offset is narrower cannot name the byte; the slot
        // stays empty.
        if (offset > 0xFFFFFFFFull) {
            unimplemented("ExecuteCommandLists",
                          "a buffer view more than 4 GiB into its heap");
        }
        t.clear_slot(slot);
        return 0;
    }
    const u64 bytes = static_cast<u64>(d.num_elements) * stride;
    return static_cast<u32>(std::min<u64>(bytes / 4u, 0xFFFFFFFFull));
}

u32 Replayer::bind_view_texture3d(::vitreo::graphics::BackendDescriptorTable& t,
                                  unsigned slot, const Descriptor& d, bool uav,
                                  bool& bound, Resource* r, u32 view_dxgi,
                                  u16 mapping,
                                  ::vitreo::graphics::PixelFormat view_format) {
    const ::vitreo::graphics::PixelFormat stored =
        view_dxgi == r->desc.format ? ::vitreo::graphics::PixelFormat::Unknown
                                    : view_format;
    const unsigned mips = uav ? 1u : d.mip_levels;
    u16 mapping3d = mapping;
    if (!uav &&
        d3d11::view_swizzle_for(d.format, false) ==
            d3d11::ViewSwizzle::OpaqueAlpha) {
        // B8G8R8X8 is stored as B8G8R8A8: its alpha reads 1 (DXGI_FORMAT
        // "X8 ... unused"). Composed into the view's own mapping, every
        // component that selects alpha takes FORCE_VALUE_1 instead.
        u32 m = mapping3d == 0 ? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
                               : mapping3d;
        for (u32 c = 0; c < 4; ++c) {
            if (((m >> (c * 3u)) & 7u) == 3u) {
                m = (m & ~(7u << (c * 3u))) | (5u << (c * 3u));
            }
        }
        mapping3d = static_cast<u16>((m & 0xFFFu) | 0x1000u);
    } else if (!uav && d3d11::view_swizzle_for(d.format, false) ==
                           d3d11::ViewSwizzle::Bgra4) {
        // B4G4R4A4 is stored as Metal ABGR4: DXGI R, G, B, A are the
        // storage's G, B, A, R (graphics::BackendViewSwizzle::GBAR).
        // Composed into the view's mapping, each component that selects
        // a DXGI component selects its storage component instead.
        constexpr u32 kStorageOf[4] = {1u, 2u, 3u, 0u};
        u32 m = mapping3d == 0 ? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
                               : mapping3d;
        for (u32 c = 0; c < 4; ++c) {
            const u32 sel = (m >> (c * 3u)) & 7u;
            if (sel < 4u) {
                m = (m & ~(7u << (c * 3u))) | (kStorageOf[sel] << (c * 3u));
            }
        }
        mapping3d = static_cast<u16>((m & 0xFFFu) | 0x1000u);
    }
    // UAV descriptions have no Shader4ComponentMapping; `mapping` is 0.
    // An identity SRV uses view() unchanged. A non-identity SRV asks the
    // backend to swizzle, and stays unbound when it cannot.
    auto* volume =
        mapping3d == 0
            ? r->texture3d->view(stored, d.most_detailed_mip, mips)
            : r->texture3d->view(stored, d.most_detailed_mip, mips,
                                 mapping3d);
    if (volume == nullptr) {
        if (mapping3d != 0) {
            unimplemented("ExecuteCommandLists",
                          "a Shader4ComponentMapping the backend cannot "
                          "apply to a 3D texture view");
        }
        t.clear_slot(slot);
        return 0;
    }
    bound = t.set_texture_3d(slot, volume);
    if (!bound) t.clear_slot(slot);
    return 0;
}

namespace {
/// The type of @p d's texture view as an array declaration (@p array_view) or
/// another one reads it (graphics::kDescriptorHeapWindowArrayRegion): a height-1
/// 2D texture stands for a 1D one. @p slices becomes how many of the
/// descriptor's slices, from its first, the view has.
[[nodiscard]] ::vitreo::graphics::BackendTextureViewDimension declared_dimension(
    const Descriptor& d, bool array_view, u32& slices) {
    using Dim = ::vitreo::graphics::BackendTextureViewDimension;
    slices = d.array_size;
    switch (d.dimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
    case D3D12_SRV_DIMENSION_TEXTURE2D:
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        if (!array_view) slices = 1;
        return array_view ? Dim::Texture2DArray : Dim::Texture2D;
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
        if (!array_view) slices = 1;
        return array_view ? Dim::Texture2DMSArray : Dim::Texture2DMS;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        if (!array_view) slices = 6;
        return array_view ? Dim::TextureCubeArray : Dim::TextureCube;
    default:
        return Dim::Automatic;
    }
}

[[nodiscard]] ::vitreo::graphics::BackendTextureViewDesc texture_view_desc(
    const Descriptor& d, const ::vitreo::graphics::BackendTexture2D& texture,
    bool uav, bool array_view, ::vitreo::graphics::PixelFormat view_format, u16 mapping) {
    ::vitreo::graphics::BackendTextureViewDesc view{};
    view.dimension = declared_dimension(d, array_view, view.array_size);
    const bool depth = texture.desc().depth_stencil;
    const bool stencil_plane = dxgi_stencil_only_view(d.format);
    if (d.format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) {
        view.pixel_format = ::vitreo::graphics::PixelFormat::X32_Stencil8;
    } else if (d.format == DXGI_FORMAT_X24_TYPELESS_G8_UINT) {
        view.pixel_format = ::vitreo::graphics::PixelFormat::X24_Stencil8;
    } else if (!depth && view_format != ::vitreo::graphics::PixelFormat::Unknown &&
               view_format != texture.desc().pixel_format) {
        // The view reads the resource AS its format (an sRGB view of a
        // TYPELESS texture decodes sRGB), as the D3D11 frontend measured.
        view.pixel_format = view_format;
    }
    switch (d3d11::view_swizzle_for(d.format, !stencil_plane && depth)) {
    case d3d11::ViewSwizzle::OpaqueAlpha:
        view.swizzle = ::vitreo::graphics::BackendViewSwizzle::RGB1;
        break;
    case d3d11::ViewSwizzle::Bgra4:
        view.swizzle = ::vitreo::graphics::BackendViewSwizzle::GBAR;
        break;
    case d3d11::ViewSwizzle::DepthRed:
        view.swizzle = ::vitreo::graphics::BackendViewSwizzle::R001;
        break;
    case d3d11::ViewSwizzle::Identity:
        break;
    }
    view.component_mapping = mapping;
    view.most_detailed_mip = d.most_detailed_mip;
    view.mip_levels = uav ? 1u : d.mip_levels;
    view.first_array_slice = d.first_slice;
    return view;
}
}  // namespace

/// The SRV dimensions of a single-sample 2D texture that are resolved when the
/// view is made. An array view is not: the shape its readers declare decides
/// how it is bound (declared_dimension), and one prepared view would name only
/// its first slice or cube.
[[nodiscard]] static bool prepared_srv_dimension(u32 dimension) {
    return dimension == D3D12_SRV_DIMENSION_TEXTURE2D ||
           dimension == D3D12_SRV_DIMENSION_TEXTURECUBE;
}

void prepare_texture_srv(Descriptor& view, const Resource& resource) {
    // A placed texture keeps its native texture for its life as a committed
    // one does: what else its bytes hold is not the view's concern.
    if (!switches::d3d12::d3d12_prepared_texture_srvs.enabled() ||
        !(resource.committed || resource.placed) || resource.swap_chain != 0 ||
        resource.reserved ||
        resource.heap_properties.type != D3D12_HEAP_TYPE_DEFAULT ||
        (resource.heap_flags & (D3D12_HEAP_FLAG_SHARED |
                                D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)) != 0 ||
        resource.desc.dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        resource.desc.sample_count != 1 ||
        !prepared_srv_dimension(view.dimension) || view.plane_slice != 0 ||
        view.first_slice >= resource.array_size() || view.array_size == 0 ||
        view.array_size > resource.array_size() - view.first_slice ||
        view.most_detailed_mip >= resource.desc.mip_levels || view.mip_levels == 0 ||
        view.mip_levels > resource.desc.mip_levels - view.most_detailed_mip ||
        view.min_lod != 0.0f || !resource.texture) {
        return;
    }
    const auto format = ::vitreo::graphics::pixel_format_from_dxgi(view.format);
    const auto native_view =
        texture_view_desc(view, *resource.texture, false, false, format, component_mapping(view));
    view.prepared_texture = resource.texture->prepare_shader_view(
        native_view, native_view.mip_levels != 1,
        switches::d3d12::d3d12_cache_prepared_texture_ids.enabled());
}

u32 Replayer::bind_view(::vitreo::graphics::BackendDescriptorTable& t, unsigned slot,
                        const Descriptor& d, bool uav, bool& bound,
                        bool uint_view, bool buffer_view, bool array_view,
                        Resource** resolved_resource) {
    namespace fp = ::vitreo::graphics::frame_profile;
    const bool profile = fp::WindowResolveScope::active();
    if (profile) [[unlikely]] fp::add(fp::Counter::WindowBindViewCalls);
    bool acceleration = false;
    u32 view_dxgi = d.format;
    {
        const fp::Scope route(fp::Time::WindowBindViewRouting, profile);
        bound = false;
        if (f.m_stage_capturing) [[unlikely]] {
            char line[256];
            std::snprintf(line, sizeof(line),
                          "after-draw-line %zu slot %u %s res %llx fmt %u dim %u mip %u+%u "
                          "slice %u+%u elem %llu+%u stride %u",
                          f.m_stage_draws.size(), slot, uav ? "UAV" : "SRV",
                          static_cast<unsigned long long>(d.resource), d.format, d.dimension,
                          d.most_detailed_mip, d.mip_levels, d.first_slice, d.array_size,
                          static_cast<unsigned long long>(d.first_element), d.num_elements,
                          d.structure_stride);
            f.m_stage_binds.emplace_back(line);
            if (d.dimension != D3D12_SRV_DIMENSION_BUFFER && d.resource != 0) {
                f.m_stage_textures.insert(d.resource);
            }
        }
        acceleration =
            !uav && d.dimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
        if (!acceleration) {
            // Diagnose the SRV clamp independently of the sampler's MinLOD.
            const bool trace_srv_lod = trace_srv_lod_enabled();
            if (trace_srv_lod && !uav && d.dimension != D3D12_SRV_DIMENSION_BUFFER) {
                trace_srv_lod_view(slot, d);
            }
            // An R32_FLOAT UAV the shader runs bitwise atomics on uses an
            // R32_UINT view (DxbcTranslationOptions::typed_uav_uint_views).
            if (uav && uint_view && d.format == DXGI_FORMAT_R32_FLOAT) {
                view_dxgi = DXGI_FORMAT_R32_UINT;
            }
        }
    }
    if (acceleration) {
        bound = bind_acceleration_structure(t, slot, d.first_element);
        return 0;
    }
    const u64 lookup_start = profile ? fp::now_ns() : 0;
    Resource* r = resource(d.resource, d.resource_serial);
    if (profile) [[unlikely]] {
        const u64 elapsed = fp::now_ns() - lookup_start;
        fp::add(fp::Time::WindowBindViewResourceLookup, elapsed);
        fp::add(fp::Counter::WindowBindViewResourceLookupCalls);
        if (d.dimension == (uav ? D3D12_UAV_DIMENSION_BUFFER : D3D12_SRV_DIMENSION_BUFFER) &&
            ((d.flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0 || d.structure_stride != 0)) {
            // This legacy bucket is a subset of the total, using the same
            // timing sample rather than a second overlapping probe.
            fp::add(fp::Time::WindowOrdinaryResourceLookup, elapsed);
            fp::add(fp::Counter::WindowOrdinaryResourceLookupCalls);
        }
    }
    bool buffer = false;
    bool prepared = false;
    {
        const fp::Scope route(fp::Time::WindowBindViewRouting, profile);
        if (resolved_resource != nullptr) *resolved_resource = r;
        // A sampler feedback map's UAV is a raw view of its opaque storage.
        buffer = r != nullptr && (r->is_buffer() || r->feedback_map);
        prepared = r != nullptr && !buffer && !uav && !array_view && d.prepared_texture &&
                   r->texture;
    }
    if (r == nullptr) {
        // A null descriptor, or one whose resource is gone: reads 0.
        t.clear_slot(slot);
        return 0;
    }
    if (buffer) {
        return bind_view_buffer(t, slot, d, uav, bound, r, view_dxgi, buffer_view);
    }
    // The resource lookup validates the serial before borrowing its prepared view.
    if (prepared && t.set_prepared_texture(slot, r->texture.get(), d.prepared_texture)) {
        bound = true;
        return 0;
    }
    const u16 mapping = uav ? u16{0} : component_mapping(d);
    const ::vitreo::graphics::PixelFormat view_format =
        ::vitreo::graphics::pixel_format_from_dxgi(view_dxgi);
    bool texture3d = false;
    bool texture2d = false;
    {
        const fp::Scope route(fp::Time::WindowBindViewRouting, profile);
        texture3d = r->texture3d != nullptr;
        texture2d = !texture3d && r->texture != nullptr;
    }
    if (texture3d) {
        return bind_view_texture3d(t, slot, d, uav, bound, r, view_dxgi,
                                   mapping, view_format);
    }
    if (!texture2d) {
        t.clear_slot(slot);
        return 0;
    }
    const auto view = texture_view_desc(d, *r->texture, uav, array_view, view_format, mapping);
    bound = t.set_texture(slot, r->texture.get(), view);
    if (!bound) {
        if (mapping != 0) {
            const fp::Scope route(fp::Time::WindowBindViewRouting, profile);
            unimplemented("ExecuteCommandLists",
                          "a Shader4ComponentMapping the backend cannot "
                          "apply to a texture view");
        }
        t.clear_slot(slot);
    }
    return 0;
}

/// Heap slot @p slot's place in the auxiliary region
/// (graphics::kDescriptorHeapWindowAuxBinding).
static u32 window_aux_slot(const HeapWindowMirror& window, u32 slot) {
    return window.count + ::vitreo::graphics::kDescriptorHeapWindowExtraSlots + slot;
}

u64 HeapWindowMirror::typed_views_offset(u64 slots) {
    return (slots + 1u) * ::vitreo::graphics::kDescriptorHeapWindowSideWords * sizeof(u32);
}

/// What the slot's typed view is for a vertex shader that fetches through
/// its draw's record: the elements in its texture buffer, and the entry's
/// bias and alpha bits (graphics::VERTEX_RECORD_VIEWS_BINDING).
static void set_window_typed_view(HeapWindowMirror& window, u32 slot, u32 elements, u32 entry) {
    u32* const words = window.typed_views +
                       static_cast<usize>(slot) * ::vitreo::graphics::kTypedViewWords;
    words[0] = elements;
    words[1] = entry;
}

/// The slot no longer holds the typed SRV whose texture buffer it had.
static void drop_window_typed_texture(HeapWindowMirror& window, u32 slot) {
    if (slot >= window.count || window.typed_textures[slot] == 0) return;
    window.table->clear_slot(window_aux_slot(window, slot));
    window.typed_textures[slot] = 0;
}

u32 Replayer::install_window_typed_texture(HeapWindowMirror& window, u32 slot,
                                           const Descriptor& d, Resource* r) {
    namespace gfx = ::vitreo::graphics;
    // The shader converts what no texture stands for (typed_raw_load).
    if (slot >= window.count || r == nullptr || !r->memory || r->buffer() == nullptr ||
        f.m_stage_capturing || !switches::d3d12::d3d12_window_typed_textures.enabled()) {
        return 0;
    }
    const u32 texture_class = typed_texture_class(d, *r);
    if (texture_class == 0) return 0;
    const u32 texel = dxgi_element_bytes(d.format);
    u64 first = r->offset / texel + d.first_element;
    u64 count = d.num_elements;
    u32 skipped = 0;
    if (r->memory->cpu_visible) {
        // An engine puts a new range there every frame, and a texture of each
        // would be used once. One from every kBlock-th element on, to the end
        // of the buffer, holds them all: the entry's bias skips the elements
        // in front of the view, and the shader has its NumElements.
        constexpr u64 kBlock = 32768;
        constexpr u64 kMaxTexels = u64{1} << 28;
        skipped = static_cast<u32>(first % kBlock);
        first -= skipped;
        count = std::min((r->offset + r->desc.width) / texel - first, kMaxTexels);
    }
    const Resource::TypedViewKey key{d.format, first, static_cast<u32>(count), false, 0};
    std::shared_ptr<gfx::BackendTextureBuffer> view;
    {
        std::lock_guard hold(typed_views_mutex);
        auto& views = r->window_typed_views;
        auto found = views.find(key);
        if (found == views.end()) {
            if (views.size() >= Resource::kMaxWindowTypedViews) views.clear();
            found = views.emplace(key, f.m_backend.create_texture_buffer(
                                           *r->buffer(), gfx::pixel_format_from_dxgi(d.format),
                                           first, static_cast<u32>(count), false)).first;
        }
        view = found->second;
    }
    if (!view || view->element_bias() > gfx::kTypedBufferBiasMask - skipped ||
        !window.table->set_texture_buffer(window_aux_slot(window, slot), view.get())) {
        unimplemented("ExecuteCommandLists", "a typed buffer view's texture the backend cannot make");
        return 0;
    }
    window.typed_textures[slot] = 1;
    return (view->element_bias() + skipped) | texture_class;
}

/// A prepared ordinary SRV contributes no size, raw, null or residency
/// side data. A previous occupant can still own a tiled residency ID.
static void finish_prepared_heap_window_slots(HeapWindowMirror& window, u32 first,
                                               u32 count) {
    namespace fp = ::vitreo::graphics::frame_profile;
    const bool profile = fp::WindowResolveScope::active();
    if (profile) [[unlikely]] fp::add(fp::Counter::WindowOrdinarySideWrites, count);
    const fp::Scope finish(fp::Time::WindowOrdinarySide, profile);
    constexpr usize stride = ::vitreo::graphics::kDescriptorHeapWindowSideWords;
    std::memset(window.side_words + static_cast<usize>(first) * stride, 0,
                static_cast<usize>(count) * stride * sizeof(u32));
    constexpr usize view_words = ::vitreo::graphics::kTypedViewWords;
    std::memset(window.typed_views + static_cast<usize>(first) * view_words, 0,
                static_cast<usize>(count) * view_words * sizeof(u32));
    for (u32 slot = first; slot < first + count; ++slot) {
        u32& id = window.residency_id[slot];
        if (id != 0) {
            window.residency_slot[id - 1u] = ~0u;
            id = 0;
        }
        drop_window_typed_texture(window, slot);
    }
}

/// A null CBV, or one whose memory is gone: a slot that reads 0 wherever a
/// shader reads it. The bounds check loads element 0 of an empty view and
/// drops it (DxbcTranslator::load_constant_buffer_operand), so the slot names
/// memory to load.
static void install_null_constants(Frontend& f, ::vitreo::graphics::BackendDescriptorTable& table,
                                   u32 slot) {
    const ::vitreo::graphics::BackendBuffer* const zeros = f.null_constants();
    if (zeros == nullptr || !table.set_buffer(slot, zeros, 0)) table.clear_slot(slot);
}

void Replayer::resolve_heap_window_slot(HeapWindowMirror& window, u32 slot,
                                        const Descriptor* d, bool array_read, bool compact,
                                        Frontend::VaLookupMemo* cbv_memo) {
    u32 entry = 0;
    bool bound = false;
    // Every CBV, SRV and UAV of the heap, each as its own view type: an
    // SRV and a UAV as bind_view binds it in a table, a CBV as its buffer
    // at the view's address with its vector count (SizeInBytes is a
    // multiple of 256, Learn D3D12_CONSTANT_BUFFER_VIEW_DESC; one vector
    // is 16 bytes). An empty record -- a slot never written, which tier 3
    // allows wherever the shader does not read it (Learn, "Hardware
    // Tiers") -- and a null view read as null.
    const bool acceleration = d != nullptr && d->type == DescriptorType::Srv &&
                              d->dimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    if (acceleration &&
        std::find(window.rt_slots.begin(), window.rt_slots.end(), slot) == window.rt_slots.end()) {
        window.rt_slots.push_back(slot);
    }
    Resource* resolved = nullptr;
    // Acceleration structures resolve by VA in bind_view, independently
    // from the ordinary resource address carried by other views.
    Resource** resolved_resource = compact && !acceleration ? &resolved : nullptr;
    if (d != nullptr &&
        (d->type == DescriptorType::Srv || d->type == DescriptorType::Uav)) {
        // The slot is every shader's; a typed view read as raw memory runs
        // typed UAV atomics on its element words (dxbc_to_spirv_typed_raw).
        raw_typed_buffers_ = true;
        entry = bind_view(*window.table, slot, *d, d->type == DescriptorType::Uav,
                          bound, false, false, false, resolved_resource);
        raw_typed_buffers_ = false;
    } else if (d != nullptr && d->type == DescriptorType::Cbv) {
        namespace fp = ::vitreo::graphics::frame_profile;
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        u64 offset = 0;
        bool resolved_va = false;
        bool memo_hit = false;
        const bool profile = fp::WindowResolveScope::active();
        if (profile) [[unlikely]] fp::add(fp::Counter::WindowCbvVaResolveCalls);
        {
            const fp::Scope resolve(fp::Time::WindowCbvVaResolve, profile);
            if (cbv_memo != nullptr && cbv_memo->buffer != nullptr &&
                d->first_element >= cbv_memo->base) {
                const u64 start = d->first_element - cbv_memo->base;
                if (start <= cbv_memo->max_start_offset &&
                    d->num_elements <= cbv_memo->size - start) {
                    memo_hit = true;
                    buffer = cbv_memo->buffer;
                    offset = start;
                }
            }
            resolved_va = memo_hit ||
                f.resolve_va(d->first_element, d->num_elements, buffer, offset, cbv_memo);
        }
        if (profile && memo_hit) [[unlikely]] {
            fp::add(fp::Counter::WindowCbvVaMemoHits);
        }
        if (resolved_va && install_window_buffer(*window.table, slot, buffer, offset)) {
            bound = true;
            entry = d->num_elements / 16u;
        } else {
            if (offset > 0xFFFFFFFFull) {
                unimplemented("ExecuteCommandLists",
                              "a buffer view more than 4 GiB into its heap");
            }
            install_null_constants(f, *window.table, slot);
        }
    } else {
        window.table->clear_slot(slot);
    }
    finish_heap_window_slot(window, slot, d, array_read, entry, bound, resolved_resource);
}

void Replayer::resolve_window_array_view(HeapWindowMirror& window, u32 slot, const Descriptor& d,
                                         bool array_read) {
    if (!window.regions.array_views || slot >= window.count) return;
    const u32 at = ::vitreo::graphics::kDescriptorHeapWindowArrayRegion *
                       (window.count + ::vitreo::graphics::kDescriptorHeapWindowExtraSlots) +
                   slot;
    bool bound = false;
    if (d.has_array_texture_view() || (array_read && d.has_flat_texture_view())) {
        (void)bind_view(*window.table, at, d, d.type == DescriptorType::Uav, bound, false, false,
                        true);
    } else if (window.array_bound[slot] != 0) {
        window.table->clear_slot(at);
    }
    window.array_bound[slot] = bound ? 1u : 0u;
}

void Replayer::finish_heap_window_slot(HeapWindowMirror& window, u32 slot,
                                      const Descriptor* d, bool array_read, u32 entry, bool bound,
                                      Resource* const* resolved_resource) {
    if (resolved_resource != nullptr && bound && d != nullptr && d->prepared_texture &&
        !window.regions.aux && !window.regions.uint_alias && slot < window.count) {
        finish_prepared_heap_window_slots(window, slot, 1u);
        return;
    }
    u32* side = window.side_words +
                static_cast<usize>(slot) * ::vitreo::graphics::kDescriptorHeapWindowSideWords;
    // A typed view bind_view bound as raw memory: its address, size and
    // format, at the words a table slot's record holds them
    // (graphics::kTypedBufferEntryWords; typed_raw_word reads both alike).
    const bool raw = bound && d != nullptr && d->type != DescriptorType::Cbv &&
                     (entry & ::vitreo::graphics::kTypedBufferRaw) != 0;
    namespace fp = ::vitreo::graphics::frame_profile;
    const bool profile = fp::WindowResolveScope::active();
    {
        if (profile) [[unlikely]] {
            fp::add(raw ? fp::Counter::WindowTypedRawSideWrites
                        : fp::Counter::WindowOrdinarySideWrites);
        }
        const fp::Scope side_write(raw ? fp::Time::WindowTypedRawSide
                                       : fp::Time::WindowOrdinarySide, profile);
        side[::vitreo::graphics::kDescriptorHeapWindowEntryWord] = bound ? entry : 0u;
        for (u32 w = 1; w < ::vitreo::graphics::kDescriptorHeapWindowNullWord; ++w) {
            side[w] = raw ? m_typed_raw_words[w - 1] : 0u;
        }
        side[::vitreo::graphics::kDescriptorHeapWindowNullWord] =
            bound ? 0u : ::vitreo::graphics::kDescriptorHeapWindowNullBit;
    }
    // The alias and the companion of a slot are of one shape: an array
    // declaration's for an array view and for a view such a one reads.
    const bool array_view = array_read || (d != nullptr && d->has_array_texture_view());
    if (window.regions.uint_alias && slot < window.count) {
        const u32 alias = ::vitreo::graphics::kDescriptorHeapWindowUintAliasRegion *
                          (window.count + ::vitreo::graphics::kDescriptorHeapWindowExtraSlots) +
                          slot;
        bool alias_bound = false;
        if (bound && d->type == DescriptorType::Uav && d->format == DXGI_FORMAT_R32_FLOAT &&
            !raw) {
            const u32 alias_entry = bind_view(*window.table, alias, *d, true, alias_bound, true,
                                              false, array_view);
            alias_bound = alias_bound &&
                          (alias_entry & ::vitreo::graphics::kTypedBufferRaw) == 0;
            if (!alias_bound) {
                unimplemented("ExecuteCommandLists",
                              "an R32_FLOAT UAV uint alias the backend cannot bind");
            }
        }
        if (!alias_bound) {
            window.table->clear_slot(alias);
            // Raw typed buffers run the atomic against the primary buffer's
            // address. They never load a texture from the alias region.
            if (!raw) {
                side[::vitreo::graphics::kDescriptorHeapWindowNullWord] |=
                    ::vitreo::graphics::kDescriptorHeapWindowUintAliasNullBit;
            }
        }
    }

    // Tiled status of a buffer view: a residency record id, kept while the
    // slot holds a view of a tiled buffer.
    const bool view = d != nullptr && (d->type == DescriptorType::Srv ||
                                       d->type == DescriptorType::Uav);
    // Prepared SRVs cannot need tiled residency or multisample companions.
    // bind_view has already validated the live resource before installing one.
    Resource* r = nullptr;
    if (view && !d->prepared_texture) {
        r = resolved_resource != nullptr ? *resolved_resource
                                         : resource(d->resource, d->resource_serial);
    }
    const bool tiled_buffer = r != nullptr && r->is_buffer() && r->reserved &&
                              r->tiles != nullptr;
    if (slot < window.residency_id.size()) {
        const fp::Scope side_write(fp::Time::WindowOrdinarySide, profile && !raw);
        u32& id = window.residency_id[slot];
        // Both representations start at zero. Scalar writes to the other
        // side words leave this ID intact, and a prepared clear resets both.
        u32& published_id = side[::vitreo::graphics::kDescriptorHeapWindowResidencyWord];
        if (tiled_buffer && id == 0) {
            const auto free = std::find(window.residency_slot.begin(),
                                        window.residency_slot.end(), ~0u);
            if (free != window.residency_slot.end()) {
                *free = slot;
                id = static_cast<u32>(free - window.residency_slot.begin()) + 1u;
            } else {
                window.residency_slot.push_back(slot);
                id = static_cast<u32>(window.residency_slot.size());
            }
            published_id = id;
        } else if (!tiled_buffer && id != 0) {
            window.residency_slot[id - 1u] = ~0u;
            id = 0;
            published_id = 0u;
        }
    }
    const u32 typed_texture = raw ? install_window_typed_texture(window, slot, *d, r) : 0u;
    set_window_typed_view(window, slot, typed_texture != 0 ? d->num_elements : 0u,
                          (raw ? entry & ::vitreo::graphics::kTypedBufferAlphaMissing : 0u) |
                              (typed_texture & ::vitreo::graphics::kTypedBufferBiasMask));
    if (typed_texture != 0) {
        side[::vitreo::graphics::kDescriptorHeapWindowEntryWord] = entry | typed_texture;
        return;
    }
    drop_window_typed_texture(window, slot);
    if (!window.regions.aux || slot >= window.count) return;
    const u32 aux = window_aux_slot(window, slot);
    ::vitreo::graphics::BackendDescriptorTable& t = *window.table;
    if (!view) {
        t.clear_slot(aux);
        return;
    }
    const bool uav = d->type == DescriptorType::Uav;
    if (d->dimension == D3D12_SRV_DIMENSION_BUFFER) {
        if (!uav) {
            t.clear_slot(aux);
            return;
        }
        // The UAV's counter (Learn, CreateUnorderedAccessView:
        // pCounterResource at CounterOffsetInBytes, which a structured
        // UAV's IncrementCounter / DecrementCounter moves). A view without
        // one gets the device's scratch word, so a shader that moves it
        // anyway reads and writes memory that exists.
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        u64 byte = 0;
        if (d->counter != 0) {
            Resource* counter = f.find_serial<Resource>(
                d->counter, d->counter_serial, Kind::Resource);
            buffer = counter != nullptr ? counter->buffer() : nullptr;
            if (buffer != nullptr &&
                counter->offset > ~u64{0} - d->counter_offset) {
                buffer = nullptr;
            }
            if (buffer != nullptr) byte = counter->offset + d->counter_offset;
        }
        if (buffer == nullptr) {
            // Parallel-replay workers reach this at once.
            static std::mutex counter_scratch_mutex;
            std::lock_guard<std::mutex> counter_hold(counter_scratch_mutex);
            if (!f.m_window_counter_scratch) {
                ::vitreo::graphics::BackendBufferDesc desc{};
                desc.byte_width = 16;
                desc.shader_resource = true;
                desc.unordered_access = true;
                const std::array<u32, 4> zero{};
                f.m_window_counter_scratch =
                    f.m_backend.create_buffer(desc, zero.data());
            }
            buffer = f.m_window_counter_scratch.get();
            byte = 0;
        }
        if (buffer == nullptr || !t.set_buffer(aux, buffer, byte)) {
            unimplemented("ExecuteCommandLists",
                          "a heap window UAV counter the backend cannot bind");
            t.clear_slot(aux);
        }
        return;
    }
    // A texture view's residency companion, 1.0 everywhere for a resource that
    // is not tiled or a null view.
    using Dim = ::vitreo::graphics::BackendTextureViewDimension;
    bool companion = false;
    if (d->dimension == D3D12_SRV_DIMENSION_TEXTURE3D) {
        companion = t.set_residency_texture_3d(aux);  // volumes are never tiled
    } else {
        ::vitreo::graphics::BackendTextureViewDesc v{};
        u32 slices = 0;
        v.dimension = declared_dimension(*d, array_view, slices);
        if (v.dimension == Dim::Automatic) v.dimension = Dim::Texture2D;
        const bool ms = v.dimension == Dim::Texture2DMS ||
                        v.dimension == Dim::Texture2DMSArray;
        const ::vitreo::graphics::BackendTexture2D* texture =
            r != nullptr && r->reserved && r->texture ? r->texture.get() : nullptr;
        unsigned samples = ms ? 4u : 1u;
        if (texture != nullptr) {
            v.most_detailed_mip = d->most_detailed_mip;
            v.mip_levels = uav ? 1u : d->mip_levels;
            v.first_array_slice = d->first_slice;
            v.array_size = slices;
            samples = std::max(1u, texture->desc().sample_count);
        }
        companion = t.set_residency_texture(aux, texture, v, samples);
    }
    if (!companion) {
        unimplemented("ExecuteCommandLists",
                      "a heap window residency companion the backend cannot "
                      "bind");
        t.clear_slot(aux);
    }
}

u32 Replayer::append_buffer_residency(const Descriptor& d,
                                      std::vector<u32>& words) {
    Resource* r = resource(d.resource, d.resource_serial);
    if (r == nullptr || !r->is_buffer() || !r->reserved || r->tiles == nullptr) {
        return 0;
    }
    const bool raw = (d.flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
    const bool typed = !raw && d.structure_stride == 0;
    const u64 stride = raw ? 4u : typed ? dxgi_element_bytes(d.format)
                                        : d.structure_stride;
    if (stride == 0) return 0;
    const u64 tiles = r->tiles->total_tiles;
    const std::vector<u32>* bits = r->tiles->resident.get();
    const u64 start = d.first_element * stride;
    const u64 units = typed ? d.num_elements : d.num_elements * stride;
    if (units > 0xFFFFFFFFull || tiles > 0xFFFFFFFFull) {
        unimplemented("ExecuteCommandLists",
                      "tiled status of a buffer view past 4 GiB");
        return 0;
    }
    const u32 offset = static_cast<u32>(words.size());
    words.push_back(static_cast<u32>(tiles));
    words.push_back(static_cast<u32>(start / ::vitreo::graphics::BACKEND_TILE_BYTES));
    words.push_back(static_cast<u32>(start % ::vitreo::graphics::BACKEND_TILE_BYTES));
    words.push_back(static_cast<u32>(units));
    words.push_back(typed ? static_cast<u32>(stride) : 1u);
    const usize count = (static_cast<usize>(tiles) + 31u) / 32u;
    for (usize w = 0; w < count; ++w) {
        words.push_back(bits != nullptr && w < bits->size() ? (*bits)[w] : 0u);
    }
    return offset;
}

void Replayer::window_residency_words(DescriptorHeap* heap,
                                      HeapWindowMirror& window,
                                      std::vector<u32>& words) {
    // Header word r: record r's offset (word 0, id 0, is never a record).
    words.assign(std::max<usize>(window.residency_slot.size() + 1u,
                                 ::vitreo::graphics::kTiledResidencyMinWords),
                 0u);
    if (heap == nullptr) return;
    for (usize k = 0; k < window.residency_slot.size(); ++k) {
        const u32 slot = window.residency_slot[k];
        if (slot >= heap->records.size()) continue;
        DescriptorSlotGroup& group = heap->slot_group(slot);
        const u64 bit = DescriptorSlotGroup::mask(slot, 1u);
        group.hold(bit);
        const Descriptor record = heap->records[slot];
        group.release(bit);
        words[k + 1u] = append_buffer_residency(record, words);
    }
}

HeapWindowMirror* Replayer::clean_heap_window(DescriptorHeap& heap,
                                             const HeapWindowRegions& regions) {
    auto* window = heap.window.get();
    if (window == nullptr || !window->clean_generation || f.m_stage_capturing ||
        window->rt_generation != f.m_rt_generation ||
        !window->regions.hold(regions) ||
        !heap.unchanged_since(*window->clean_generation)) {
        return nullptr;
    }
    return window;
}

HeapWindowMirror* Replayer::sync_heap_window(DescriptorHeap* heap,
                                             const HeapWindowRegions& regions, bool full,
                                             u32 suffix_begin,
                                             std::span<const HeapWindowRange> ranges,
                                             const std::array<u32, 4>* residue_suffixes,
                                             ::vitreo::graphics::frame_profile::Counter profile_reason) {
    namespace fp = ::vitreo::graphics::frame_profile;
    const auto table_regions = [](const HeapWindowRegions& has) {
        return ::vitreo::graphics::descriptor_heap_window_regions(has.array_views, has.uint_alias);
    };
    const auto make_table = [&](u32 count, const HeapWindowRegions& has) {
        ::vitreo::graphics::BackendDescriptorTableDesc desc{};
        desc.slot_count =
            (count + ::vitreo::graphics::kDescriptorHeapWindowExtraSlots) * table_regions(has);
        desc.slot_class = ::vitreo::graphics::BackendDescriptorClass::Texture;
        desc.persistent = true;
        // Resident through the backend's residency set, ordered by the
        // ordering_barrier()s of every D3D12 barrier and execute.
        desc.explicit_ordering = true;
        auto table = f.m_backend.create_descriptor_table(desc);
        // The buffer of zeros after the sentinel.
        const ::vitreo::graphics::BackendBuffer* const zeros = f.null_constants();
        if (table && (zeros == nullptr || !table->set_buffer(count + 1u, zeros, 0))) table.reset();
        return table;
    };
    const auto make = [&](HeapWindowMirror& window, u32 count) -> bool {
        window.count = count;
        window.regions = regions;
        window.table = make_table(count, regions);
        window.typed_textures.assign(count, 0u);
        window.array_bound.assign(count, 0u);
        ::vitreo::graphics::BackendHeapDesc side{};
        side.size = HeapWindowMirror::typed_views_offset(count) +
                    static_cast<u64>(count + 1u) * ::vitreo::graphics::kTypedViewWords * sizeof(u32);
        side.cpu_visible = true;
        side.buffers_only = true;
        window.side = f.m_backend.create_heap(side);
        window.side_words =
            window.side ? static_cast<u32*>(window.side->host_pointer())
                        : nullptr;
        if (!window.table || !window.side || window.side_words == nullptr ||
            window.side->buffer() == nullptr) {
            window.table.reset();
            window.side.reset();
            window.side_words = nullptr;
            window.typed_views = nullptr;
            return false;
        }
        window.typed_views =
            window.side_words + HeapWindowMirror::typed_views_offset(count) / sizeof(u32);
        // Every slot starts null (the heap is zero-filled).
        for (u32 slot = 0; slot <= count; ++slot) {
            window.side_words[slot * ::vitreo::graphics::kDescriptorHeapWindowSideWords +
                              ::vitreo::graphics::kDescriptorHeapWindowNullWord] =
                ::vitreo::graphics::kDescriptorHeapWindowNullBit;
        }
        window.dirty_position.assign(count, 0u);
        window.dirty_list.clear();
        window.repeat_prepared_srvs = switches::d3d12::d3d12_prepared_texture_srvs.enabled() &&
            switches::d3d12::d3d12_skip_repeated_prepared_srvs.enabled();
        window.repeat_buffer_srvs = switches::d3d12::d3d12_skip_repeated_buffer_srvs.enabled();
        if (window.repeat_prepared_srvs || window.repeat_buffer_srvs) {
            window.repeated_writes.assign(count, false);
        }
        window.dirty_end = 0u;
        window.dirty_residue_ends.reset();
        window.dirty_residue_prefix.reset();
        window.residency_id.assign(count, 0u);
        window.residency_slot.clear();
        return true;
    };
    // The regions of @p window once it has the wanted ones too, and whether
    // its table is too short for them.
    const auto wanted = [&](const HeapWindowMirror& window) {
        HeapWindowRegions all = window.regions;
        all.add(regions);
        return all;
    };
    const auto outgrown = [&](const HeapWindowMirror& window) {
        return table_regions(wanted(window)) > table_regions(window.regions);
    };
    std::unique_ptr<::vitreo::graphics::BackendDescriptorTable> prepared_table;
    const auto add_regions = [&](HeapWindowMirror& window) {
        // Every table has room for the auxiliary region.
        if (outgrown(window)) {
            auto table = std::move(prepared_table);
            if (!table) table = make_table(window.count, wanted(window));
            if (!table) {
                unimplemented("ExecuteCommandLists",
                              "a descriptor-heap window region the backend cannot make");
                return false;
            }
            window.retired.push_back(std::move(window.table));
            window.table = std::move(table);
            window.typed_textures.assign(window.count, 0u);
            window.array_bound.assign(window.count, 0u);
        }
        window.regions.add(regions);
        return true;
    };
    if (heap == nullptr) {
        HeapWindowMirror& window = rr.null_window;
        if (!window.table && !make(window, 0u)) {
            unimplemented("ExecuteCommandLists",
                          "a descriptor-heap window the backend cannot make");
            return nullptr;
        }
        if (!window.regions.hold(regions) && !add_regions(window)) return nullptr;
        return &window;
    }
    const bool profile = profile_reason != fp::Counter::Count;
    // Replay ownership protects the mirror pointer and its published
    // regions. A concurrent writer only touches records and dirty state.
    // An unchanged generation linearizes this sync before any such write
    // not yet published, without inspecting those mutable fields.
    if (auto* window = clean_heap_window(*heap, regions)) {
        if (profile) [[unlikely]] fp::add(fp::Counter::WindowSyncs);
        return window;
    }
    // Only the replay owner replaces a mirror or its table: descriptor
    // writers change records and the heap's written slots, and wait for none
    // of this.
    if (heap->window == nullptr) {
        auto made = std::make_unique<HeapWindowMirror>();
        if (!make(*made, static_cast<u32>(heap->records.size()))) {
            unimplemented("ExecuteCommandLists",
                          "a descriptor-heap window the backend cannot make");
            return nullptr;
        }
        heap->window = std::move(made);
    } else if (outgrown(*heap->window)) {
        prepared_table = make_table(heap->window->count, wanted(*heap->window));
        if (!prepared_table) {
            unimplemented("ExecuteCommandLists",
                          "a descriptor-heap window region the backend cannot make");
            return nullptr;
        }
    }
    HeapWindowMirror& window = *heap->window;
    // The certificate comes first: a write it does not end is one whose slot
    // take_writes finds. A new mirror finds every slot written since the heap
    // was made.
    const u64 watched = heap->watch();
    heap->take_writes(window);
    if (window.rt_generation != f.m_rt_generation) {
        // A structure was rebuilt into a new backend object, or freed.
        for (const u32 slot : window.rt_slots) {
            if (slot < window.count) heap->take_again(window, slot);
        }
        window.rt_generation = f.m_rt_generation;
    }
    if (!window.regions.hold(regions)) {
        if (!add_regions(window)) return nullptr;
        // Populate the new regions for every written slot. If the table
        // grew, older commands still reference the retired table.
        for (u32 first = 0; first < window.count;) {
            const u32 run = std::min<u32>(DescriptorSlotGroup::kSlots, window.count - first);
            DescriptorSlotGroup& group = heap->slot_group(first);
            const u64 slots = DescriptorSlotGroup::mask(first, run);
            group.hold(slots);
            // Reading records that were never written would give them memory.
            if (group.writes.load(std::memory_order_relaxed) != 0u) {
                for (u32 slot = first; slot < first + run; ++slot) {
                    if (heap->records[slot].type != DescriptorType::None) heap->take_again(window, slot);
                }
            }
            group.release(slots);
            first += run;
        }
    }
    heap->set_repeat_checks(
        static_cast<u8>(window.regions.aux || window.regions.uint_alias
                            ? 0
                            : (window.repeat_prepared_srvs ? DescriptorHeap::kRepeatPrepared : 0) |
                                  (window.repeat_buffer_srvs ? DescriptorHeap::kRepeatBuffer : 0)));
    // Select the dirty slots, copy their records out, then resolve the
    // copies: a writer (Create*View / CopyDescriptors on any thread) waits
    // only while its own slot is copied, not for bind_view. A slot written
    // again after the copy is in the heap's written slots again and resolved
    // by the next sync, as a write after this one is.
    const u64 snapshot_start = profile ? fp::now_ns() : 0;
    auto& snapshot = m_window_snapshot;
    snapshot.clear();
    const bool check_repeated = !window.dirty_list.empty() && !window.repeated_writes.empty() &&
        !window.regions.aux && !window.regions.uint_alias && !f.m_stage_capturing &&
        !trace_srv_lod_enabled();
    bool selected_repeats = false;
    auto& selected = m_window_selected;
    selected.clear();
    const auto snapshot_slot = [&](u32 slot) {
        const bool repeated = check_repeated && window.repeated_writes[slot];
        selected_repeats |= repeated;
        selected.push_back({slot, repeated});
    };
    const u32 suffix = std::min(suffix_begin, window.count);
    const auto earliest_dirty = [&] {
        return window.dirty_list.empty() ? window.count
            : *std::min_element(window.dirty_list.begin(), window.dirty_list.end());
    };
    if (full || suffix == 0u) {
        for (const u32 slot : window.dirty_list) {
            window.dirty_position[slot] = 0u;
            snapshot_slot(slot);
        }
        window.dirty_list.clear();
        window.dirty_end = 0u;
        if (window.dirty_begin) *window.dirty_begin = window.count;
        window.dirty_residue_ends.reset();
        window.dirty_residue_prefix.reset();
    } else {
        for (const HeapWindowRange& range : ranges) {
            const u32 end = std::min(range.end, suffix);
            if (range.begin >= end || window.dirty_list.empty()) continue;
            u32 start = range.begin;
            if (range.runtime_bound) {
                if (!window.dirty_begin) window.dirty_begin = earliest_dirty();
                if (end <= *window.dirty_begin) continue;
                start = std::max(range.begin, *window.dirty_begin);
                const usize span = end - start;
                if (span > window.dirty_list.size() *
                           (range.residue_mask == 0xfu ? 1u : 2u)) {
                    // Iterate fewer candidates than walking the interval.
                    // Removal swaps the last pending slot into this position.
                    for (usize i = 0; i < window.dirty_list.size();) {
                        const u32 slot = window.dirty_list[i];
                        if (slot >= range.begin && slot < end &&
                            (range.residue_mask & (1u << ((slot - range.begin) & 3u)))) {
                            (void)window.take_dirty(slot);
                            snapshot_slot(slot);
                        } else {
                            ++i;
                        }
                    }
                    continue;
                }
            }
            const auto take_range = [&](u32 first, u32 stride) {
                if (first < start) first += ((start - first + stride - 1u) / stride) * stride;
                for (u32 slot = first; slot < end && !window.dirty_list.empty(); slot += stride) {
                    if (window.take_dirty(slot)) snapshot_slot(slot);
                }
            };
            if (range.residue_mask == 0xfu) {
                take_range(range.begin, 1u);
            } else {
                for (u32 offset = 0; offset < std::min(4u, end > range.begin ? end - range.begin : 0u);
                     ++offset) {
                    if (range.residue_mask & (1u << (offset & 3u))) {
                        take_range(range.begin + offset, 4u);
                    }
                }
            }
        }
        const auto take_suffix = [&](usize first, u32 prefix_end, const auto& reaches) {
            // Compact pending slots in place while preserving the dirty
            // positions of slots this draw cannot read.
            usize kept = first;
            window.dirty_end = prefix_end;
            for (usize i = first; i < window.dirty_list.size(); ++i) {
                const u32 slot = window.dirty_list[i];
                if (reaches(slot)) {
                    window.dirty_position[slot] = 0u;
                    snapshot_slot(slot);
                } else {
                    window.dirty_list[kept++] = slot;
                    window.dirty_position[slot] = static_cast<u32>(kept);
                    window.dirty_end = std::max(window.dirty_end, slot + 1u);
                }
            }
            window.dirty_list.resize(kept);
        };
        if (residue_suffixes != nullptr) {
            bool may_reach = false;
            for (usize r = 0; r < residue_suffixes->size(); ++r) {
                const u32 end = window.dirty_residue_ends
                    ? (*window.dirty_residue_ends)[r] : window.dirty_end;
                may_reach |= (*residue_suffixes)[r] < end;
            }
            if (may_reach) {
                auto& prefix = window.dirty_residue_prefix;
                const usize first = prefix && prefix->suffixes == *residue_suffixes
                    ? prefix->size : 0u;
                // New dirty slots append after any previously excluded prefix.
                // Old bounds cover it even if a bounded range removed a slot.
                auto& pending_ends = window.dirty_residue_ends.emplace(
                    first != 0u ? prefix->ends : std::array<u32, 4>{});
                const u32 prefix_end = *std::max_element(pending_ends.begin(), pending_ends.end());
                take_suffix(first, prefix_end, [&](u32 slot) {
                    const u32 residue = slot & 3u;
                    if (slot >= (*residue_suffixes)[residue]) return true;
                    u32& end = pending_ends[residue];
                    end = std::max(end, slot + 1u);
                    return false;
                });
                prefix = HeapWindowMirror::DirtyResiduePrefix{
                    *residue_suffixes, pending_ends, window.dirty_list.size()};
            }
        } else if (suffix < window.dirty_end) {
            take_suffix(0u, 0u, [&](u32 slot) { return slot >= suffix; });
            window.dirty_residue_prefix.reset();
            if (window.dirty_residue_ends) {
                // Every remaining dirty slot fits below the new global end.
                // Keep this conservative without tracking the ordinary loop.
                for (u32& end : *window.dirty_residue_ends) {
                    end = std::min(end, window.dirty_end);
                }
            }
        }
    }
    if (window.dirty_begin &&
        (*window.dirty_begin == window.count || window.dirty_position[*window.dirty_begin] == 0u)) {
        *window.dirty_begin = earliest_dirty();
    }
    if (window.dirty_list.empty()) {
        window.clean_generation = watched;
    } else {
        window.clean_generation.reset();
    }
    // Copy the records, holding a group's selected slots together.
    snapshot.reserve(selected.size());
    for (usize i = 0; i < selected.size();) {
        const usize index = selected[i].slot / DescriptorSlotGroup::kSlots;
        u64 slots = 0;
        usize end = i;
        for (; end < selected.size() &&
               selected[end].slot / DescriptorSlotGroup::kSlots == index; ++end) {
            slots |= DescriptorSlotGroup::mask(selected[end].slot, 1u);
        }
        DescriptorSlotGroup& group = heap->slot_groups[index];
        group.hold(slots);
        const u64 array_read = group.array_read.load(std::memory_order_relaxed);
        for (; i < end; ++i) {
            const u32 slot = selected[i].slot;
            snapshot.emplace_back(slot, selected[i].repeated,
                                  (array_read & DescriptorSlotGroup::mask(slot, 1u)) != 0,
                                  heap->records[slot]);
        }
        group.release(slots);
    }
    const u64 snapshot_end = profile ? fp::now_ns() : 0;
    if (selected_repeats) {
        // Writers may now queue a newer descriptor, but the replay lock
        // still protects the published side record for this snapshot.
        std::erase_if(snapshot, [&](const WindowSnapshotEntry& entry) {
            if (!entry.repeated) return false;
            const Descriptor& record = entry.record;
            const Resource* live = resource(record.resource, record.resource_serial);
            // A resource released after the write goes through null binding.
            if (live == nullptr) return false;
            if (record.prepared_texture && live->texture) return true;
            if (!live->committed || live->reserved || live->placed ||
                (live->heap_flags & D3D12_HEAP_FLAG_SHARED) || !live->is_buffer() ||
                !live->memory || live->memory->source) {
                return false;
            }
            namespace gfx = ::vitreo::graphics;
            const u32* side = window.side_words +
                static_cast<usize>(entry.slot) * gfx::kDescriptorHeapWindowSideWords;
            // A typed view can be published as a native texture buffer.
            // Reuse only the case whose address and format are backed by
            // the same stable raw buffer as the ordinary buffer paths.
            const bool typed = (record.flags & D3D12_BUFFER_SRV_FLAG_RAW) == 0 &&
                               record.structure_stride == 0;
            if (typed && (side[gfx::kDescriptorHeapWindowEntryWord] & gfx::kTypedBufferRaw) == 0) {
                return false;
            }
            const auto* buffer = (side[gfx::kDescriptorHeapWindowNullWord] &
                                  gfx::kDescriptorHeapWindowNullBit) == 0
                ? live->buffer() : nullptr;
            return buffer != nullptr && buffer->stable_descriptor_binding();
        });
    }
    u64 resolve_start = 0;
    if (profile) [[unlikely]] {
        fp::add(fp::Time::WindowSnapshot, snapshot_end - snapshot_start);
        fp::add(fp::Counter::WindowSyncs);
        if (!snapshot.empty()) {
            fp::add(fp::Counter::WindowResolves, snapshot.size());
            fp::add(profile_reason, snapshot.size());
        }
        if (selected_repeats) resolve_start = snapshot_end;
        else if (!snapshot.empty()) resolve_start = fp::now_ns();
    }
    const bool detailed_profile =
        resolve_start != 0 && switches::d3d12::d3d12_profile_dirty_bind_breakdown.enabled();
    const fp::WindowResolveScope backend_profile(detailed_profile);
    // Serial replay owns the table for this whole run. Parallel workers
    // keep the backend's per-slot locking because they can bind the window
    // on another thread while these slots are being resolved.
    const bool batch = !parallel_ && !snapshot.empty();
    if (batch) window.table->begin_update();
    const bool batch_prepared = snapshot.size() > 1 && !f.m_stage_capturing &&
        switches::d3d12::d3d12_batch_prepared_texture_srvs.enabled() &&
        !trace_srv_lod_enabled();
    const bool compact = !snapshot.empty() &&
        switches::d3d12::d3d12_compact_dirty_bindings.enabled();
    Frontend::VaLookupMemo cbv_va_memo;
    auto* const cbv_memo = memo_dirty_cbv_va_ ? &cbv_va_memo : nullptr;
    u64 prepared_batches = 0;
    for (usize i = 0; i < snapshot.size();) {
        const auto& current = snapshot[i];
        const u32 slot = current.slot;
        const Descriptor& record = current.record;
        if (!batch_prepared || !record.prepared_texture ||
            i + 1 == snapshot.size() || snapshot[i + 1].slot != slot + 1u ||
            !snapshot[i + 1].record.prepared_texture) {
            resolve_heap_window_slot(window, slot, &record, current.array_read, compact, cbv_memo);
            resolve_window_array_view(window, slot, record, current.array_read);
            ++i;
            continue;
        }
        // Resolve each borrowed token against the same live resource before
        // sending it to the backend. Writers can already queue a new dirty
        // record while this immutable snapshot is being published.
        auto& writes = m_window_prepared;
        usize end = i;
        {
            const fp::Scope run_build(fp::Time::WindowPreparedRunBuild, detailed_profile);
            writes.clear();
            while (end < snapshot.size()) {
                const auto& next = snapshot[end].record;
                if (!next.prepared_texture ||
                    (end != i && snapshot[end].slot != snapshot[end - 1].slot + 1u) ||
                    resource(next.resource, next.resource_serial) == nullptr) {
                    break;
                }
                writes.push_back(next.prepared_texture);
                ++end;
            }
        }
        if (detailed_profile) [[unlikely]] {
            fp::add(fp::Counter::WindowPreparedRunBuildCalls);
            fp::add(fp::Counter::WindowPreparedRunSlots, writes.size());
        }
        bool published = false;
        if (writes.size() > 1) {
            const fp::WindowNativeSlotScope publish(fp::Time::WindowPreparedPublish,
                                                     fp::Counter::WindowPreparedPublishCalls);
            published = window.table->set_prepared_textures(slot, writes);
        }
        for (usize k = i; k < end; ++k) {
            resolve_window_array_view(window, snapshot[k].slot, snapshot[k].record,
                                      snapshot[k].array_read);
        }
        if (published) {
            ++prepared_batches;
            if (compact && !window.regions.aux && !window.regions.uint_alias) {
                finish_prepared_heap_window_slots(window, slot, static_cast<u32>(end - i));
                i = end;
                continue;
            }
            for (; i < end; ++i) {
                const auto& bound = snapshot[i];
                finish_heap_window_slot(window, bound.slot, &bound.record, bound.array_read, 0,
                                        true);
            }
        } else {
            // A backend may decline a batch before making any changes.
            do {
                const auto& fallback = snapshot[i];
                resolve_heap_window_slot(window, fallback.slot, &fallback.record,
                                         fallback.array_read, compact, cbv_memo);
                ++i;
            } while (i < end);
        }
    }
    if (batch) window.table->end_update();
    // The window holds them now (DescriptorHeap::settled).
    for (usize i = 0; i < selected.size();) {
        const usize index = selected[i].slot / DescriptorSlotGroup::kSlots;
        u64 slots = 0;
        for (; i < selected.size() && selected[i].slot / DescriptorSlotGroup::kSlots == index; ++i) {
            slots |= DescriptorSlotGroup::mask(selected[i].slot, 1u);
        }
        heap->slot_groups[index].taken.fetch_and(~slots, std::memory_order_seq_cst);
    }
    if (profile && prepared_batches != 0) {
        fp::add(fp::Counter::WindowPreparedBatches, prepared_batches);
    }
    if (resolve_start != 0) [[unlikely]] fp::add(fp::Time::WindowResolve, fp::now_ns() - resolve_start);
    return &window;
}

/// bind_stage's locals that its per-set and per-slot phases read and write.
/// Every member refers to (or copies a scalar of) a local of bind_stage.
struct Replayer::BindStageState {
    ReplayState& st;
    const u32 stage;
    const CompiledShader& shader;
    const RootLayout* const root;
    const std::vector<ReplayState::RootArg>& args;
    const std::array<u32, 4>& slots;
    std::array<const ::vitreo::graphics::BackendDescriptorTable*,
               ::vitreo::graphics::BACKEND_MAX_DESCRIPTOR_SETS>& out;
    std::vector<u32>& push;
    const bool sampler_fast_hit;
    const bool dynamic_samplers;
    const u32 real_samplers;
    std::vector<u32>& sampler_records;
    std::vector<u32>& srv_view_sizes;
    std::vector<u32>& uav_view_sizes;
    std::vector<u32>& cbv_limits;
    std::vector<u32>& srv_null;
    std::vector<u32>& uav_null;
    std::vector<u32>& srv_typed_bias;
    std::vector<u32>& uav_typed_bias;
    const std::array<u32, 7>& typed_raw_words;
    u32& point_mip_mask;
    u32& nudge_mask;
    ReplayResources::SamplerMemo*& memo_records;
    ReplayResources::SamplerMemo*& memo_filled;
    bool reuse_cbv_payloads;
    bool reuse_cbv_limits;
    /// stage_reads_misplaced_alpha, and whether a (0,0,0,1) border was bound.
    const bool misplaced_alpha;
    bool opaque_black{false};
    /// What the sampler records written ask of the shader that reads them.
    unsigned sampler_features{0};

    [[nodiscard]] bool overwrites_cbv(u32 slot) const {
        const auto writes = [slot](u32 at, const std::vector<u32>& words) {
            return at == slot && !words.empty() && words.size() <= CONSTANT_CHUNK_BYTES / sizeof(u32);
        };
        return (sampler_fast_hit && slot == shader.sampler_state_slot) ||
               writes(shader.srv_view_size_slot, srv_view_sizes) ||
               writes(shader.uav_view_size_slot, uav_view_sizes) ||
               writes(shader.srv_null_slot, srv_null) ||
               writes(shader.uav_null_slot, uav_null) ||
               writes(shader.srv_typed_bias_slot, srv_typed_bias) ||
               writes(shader.uav_typed_bias_slot, uav_typed_bias) ||
               (reuse_cbv_limits && writes(shader.cbv_limit_slot, cbv_limits)) ||
               (shader.heap_window.present &&
                (slot == shader.heap_window.params_slot || slot == shader.heap_window.side_slot));
    }

    void note_null(u32 set, u32 slot, bool is_null) {
        std::vector<u32>& flags = set == SET_UAV ? uav_null : srv_null;
        if (slot < flags.size()) flags[slot] = is_null ? 1u : 0u;
    }
    void note_cbv_limit(u32 slot, u32 vectors) {
        if (shader.table_mode) {
            if (slot < cbv_limits.size()) cbv_limits[slot] = vectors;
        } else if (slot < ::vitreo::graphics::kConstantBufferLimitSlots) {
            push[::vitreo::graphics::kConstantBufferLimitOffset / 4 + slot] =
                vectors | ::vitreo::graphics::kConstantBufferLimitKnown;
        }
    }
    void note_view_size(u32 set, u32 slot, u32 words) {
        std::vector<u32>& sizes =
            set == SET_UAV ? uav_view_sizes : srv_view_sizes;
        if (slot < sizes.size()) sizes[slot] = words;
    }
    void note_typed_bias(u32 set, u32 slot, u32 entry) {
        std::vector<u32>& biases =
            set == SET_UAV ? uav_typed_bias : srv_typed_bias;
        // graphics::kTypedBufferEntryWords per slot: the entry, then a raw
        // view's address, size and format (kTypedBufferRaw).
        const usize at = static_cast<usize>(slot) * ::vitreo::graphics::kTypedBufferEntryWords;
        if (at + ::vitreo::graphics::kTypedBufferEntryWords > biases.size()) return;
        biases[at] = entry;
        const bool raw = (entry & ::vitreo::graphics::kTypedBufferRaw) != 0;
        for (u32 w = 0; w < 7; ++w) {
            biases[at + 1 + w] = raw ? typed_raw_words[w] : 0u;
        }
    }
};

void Replayer::bind_stage_sampler_fast_key(
    ReplayState& st, u32 stage, const CompiledShader& shader,
    const RootLayout* root, const std::vector<ReplayState::RootArg>& args,
    const std::array<u32, 4>& slots, u64& sampler_fast_key,
    bool& sampler_fast_hit) {
    if (slots[SET_SAMPLER] != 0 && !shader.tiled_status && stage < rr.sampler_memo.size()) {
        u64 h = 1469598103934665603ull;
        const auto mix = [&](u64 v) { h = (h ^ v) * 1099511628211ull; };
        mix(reinterpret_cast<uintptr_t>(&shader));
        mix(reinterpret_cast<uintptr_t>(root));
        mix(reinterpret_cast<uintptr_t>(st.heaps[1]));
        mix(st.heaps[1] != nullptr ? st.heaps[1]->watch() : 0u);
        for (u32 index = 0; index < root->parameters.size(); ++index) {
            const BindingParameter& p = root->parameters[index];
            if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || !visible_to(p.visibility, stage)) continue;
            bool samplers = false;
            for (const BindingRange& range : p.ranges) samplers |= set_of_range(range.type) == SET_SAMPLER;
            if (!samplers) continue;
            const auto* arg = index < args.size() ? &args[index] : nullptr;
            mix(index);
            mix(arg != nullptr && arg->set ? arg->table + 1u : 0u);
        }
        sampler_fast_key = h;
        const auto& memo = rr.sampler_memo[stage];
        const auto& kept = rr.tables[stage][SET_SAMPLER];
        sampler_fast_hit = memo.valid && memo.fast_key == h && memo.record_buffer != nullptr &&
                           memo.shader == &shader && kept && memo.table == kept.get() &&
                           kept->slot_count() >= slots[SET_SAMPLER];
    }
}

[[nodiscard]] static bool heap_window_parameter_visible(const RootLayout& root,
                                                        u32 parameter, u32 stage) {
    if (parameter >= root.parameters.size()) return false;
    const BindingParameter& p = root.parameters[parameter];
    return p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && visible_to(p.visibility, stage);
}

std::optional<ClosedComputeBindingPlan> make_closed_compute_binding_plan(
    const PipelineState& pso, const RootSignature& root) {
    ClosedComputeBindingPlan plan{pso.serial, root.layout, {}, {}};
    const CompiledShader& shader = pso.cs;
    const std::array<u32, 4> slots{shader.registers.cbv_slots, shader.registers.srv_slots,
                                   shader.registers.sampler_slots, shader.registers.uav_slots};
    for (u32 index = 0; index < plan.root->parameters.size(); ++index) {
        const BindingParameter& parameter = plan.root->parameters[index];
        if (!visible_to(parameter.visibility, STAGE_COMPUTE)) continue;
        if (parameter.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            ClosedComputeBindingPlan::Parameter route{index, 0, 0, {}};
            for (const BindingRange& range : parameter.ranges) {
                const u32 set = set_of_range(range.type);
                const u64 range_end = range.count == ~0u
                                          ? (u64{1} << 32)
                                          : static_cast<u64>(range.base_register) + range.count;
                const auto append = [&](u64 first, u64 end, u32 first_slot) {
                    const u32 count = static_cast<u32>(std::min<u64>(end - first, slots[set] - first_slot));
                    if (count != 0) {
                        route.ranges.push_back({range.table_offset + first - range.base_register,
                                                set, first_slot, count});
                    }
                };
                if (shader.table_mode) {
                    const auto& runs = shader.runs[set];
                    for (auto it = runs.begin(); it != runs.end(); ++it) {
                        const auto& run = *it;
                        if (run.space != range.space) continue;
                        const u64 run_end = static_cast<u64>(run.first_register) + run.count;
                        if (run_end > (u64{1} << 32)) return std::nullopt;
                        const u64 first = std::max(run.first_register, range.base_register);
                        const u64 end = std::min(range_end, run_end);
                        if (first >= end) continue;
                        // Some shader runs alias earlier ones (slot_of uses
                        // the first match). Keep those plans on normal replay.
                        if (std::any_of(runs.begin(), it, [&](const auto& earlier) {
                                return earlier.space == range.space && earlier.first_register < end &&
                                       static_cast<u64>(earlier.first_register) + earlier.count > first;
                            })) {
                            return std::nullopt;
                        }
                        const u32 first_slot = run.first_slot + static_cast<u32>(first - run.first_register);
                        if (first_slot < slots[set]) append(first, end, first_slot);
                    }
                } else if (range.space == 0 && range.base_register < slots[set]) {
                    append(range.base_register, range_end, range.base_register);
                }
            }
            if (!route.ranges.empty()) plan.parameters.push_back(std::move(route));
            continue;
        }
        u32 set;
        switch (parameter.type) {
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
        case D3D12_ROOT_PARAMETER_TYPE_CBV: set = SET_CBV; break;
        case D3D12_ROOT_PARAMETER_TYPE_SRV: set = SET_SRV; break;
        case D3D12_ROOT_PARAMETER_TYPE_UAV: set = SET_UAV; break;
        default: continue;
        }
        const u32 slot = shader.slot_of(set, parameter.space, parameter.shader_register);
        if (slot < slots[set]) plan.parameters.push_back({index, set, slot, {}});
    }
    for (usize k = 0; k < shader.heap_window.segments.size(); ++k) {
        const auto& segment = shader.heap_window.segments[k];
        plan.heap_window_param_words =
            std::max(plan.heap_window_param_words, segment.base_word + 1u);
        if (segment.parameter == CompiledShader::HeapWindow::kHeapStart ||
            heap_window_parameter_visible(*plan.root, segment.parameter, STAGE_COMPUTE)) {
            plan.heap_window_segments.push_back(k);
        }
    }
    return plan;
}

const Descriptor* Replayer::copied_record(DescriptorHeap& heap, u64 slot) {
    DescriptorSlotGroup& from = heap.slot_group(slot);
    ReplayResources::RecordGroup* group = m_record_group;
    if (group == nullptr || group->from != &from) {
        auto& known = rr.record_group_of[&from];
        if (known == nullptr) {
            if (rr.record_groups_used == rr.record_groups.size()) {
                rr.record_groups.push_back(std::make_unique<ReplayResources::RecordGroup>());
            }
            known = rr.record_groups[rr.record_groups_used++].get();
            known->from = &from;
            known->heap = heap.address;
            known->serial = heap.serial;
            known->first = slot - slot % DescriptorSlotGroup::kSlots;
            known->writes = from.writes.load(std::memory_order_acquire);
            known->taken = 0;
        }
        group = m_record_group = known;
    }
    const usize at = slot % DescriptorSlotGroup::kSlots;
    const u64 bit = u64{1} << at;
    if ((group->taken & bit) == 0) {
        from.hold(bit);
        group->records[at] = heap.records[slot];
        from.release(bit);
        group->taken |= bit;
    }
    return &group->records[at];
}

void Replayer::bind_stage_gather_closed_compute(
    const ClosedComputeBindingPlan& plan, const std::vector<ReplayState::RootArg>& args,
    bool sampler_fast_hit) {
    using Source = BindingSource;
    auto& sources = m_binding_sources;
    for (const auto& route : plan.parameters) {
        const auto* arg = route.index < args.size() ? &args[route.index] : nullptr;
        if (!route.ranges.empty()) {
            if (arg == nullptr || !arg->set) continue;
            u32 base = 0;
            DescriptorHeap* heap = f.gpu_descriptor(arg->table, base);
            if (heap == nullptr) continue;
            for (const auto& range : route.ranges) {
                if (sampler_fast_hit && range.set == SET_SAMPLER) continue;
                const u64 first = static_cast<u64>(base) + range.offset;
                if (first >= heap->records.size()) continue;
                const u32 count = static_cast<u32>(
                    std::min<u64>(range.count, heap->records.size() - first));
                for (u32 offset = 0; offset < count; ++offset) {
                    sources[range.set][range.slot + offset] = {
                        Source::Kind::Record,
                        range.set == SET_SAMPLER ? &heap->records[first + offset]
                                                 : table_record(*heap, first + offset),
                        0, route.index, nullptr};
                }
            }
        } else if (plan.root->parameters[route.index].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            sources[route.set][route.slot] = {
                Source::Kind::Constants, nullptr, 0, route.index, nullptr};
        } else if (arg != nullptr && arg->set) {
            sources[route.set][route.slot] = {
                Source::Kind::View, nullptr, arg->va, route.index, nullptr};
        }
    }
}

void Replayer::bind_stage_gather_root(
    u32 stage, const CompiledShader& shader, const RootLayout* root,
    const std::vector<ReplayState::RootArg>& args,
    const std::array<u32, 4>& slots, bool sampler_fast_hit) {
    using Source = BindingSource;
    auto& sources = m_binding_sources;
    for (u32 index = 0; index < root->parameters.size(); ++index) {
        const BindingParameter& p = root->parameters[index];
        if (!visible_to(p.visibility, stage)) continue;
        const auto* arg = index < args.size() ? &args[index] : nullptr;
        switch (p.type) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
            if (arg == nullptr || !arg->set) break;
            u32 base = 0;
            DescriptorHeap* heap = f.gpu_descriptor(arg->table, base);
            if (heap == nullptr) break;
            for (const BindingRange& range : p.ranges) {
                // Each register of the range the shader declares lands on
                // its slot: the register itself for a 5.0 shader (space 0),
                // the remapped run's slot for a 5.1 one.
                const u32 set = set_of_range(range.type);
                if (sampler_fast_hit && set == SET_SAMPLER) continue;
                const u64 available =
                    heap->records.size() > static_cast<u64>(base) + range.table_offset
                        ? heap->records.size() - base - range.table_offset
                        : 0u;
                const u64 count = range.count == 0xFFFFFFFFu
                                      ? available
                                      : std::min<u64>(range.count, available);
                // Visit only what the shader can declare: its runs in this
                // space (5.1), or the table's registers (5.0).
                const auto bind_register = [&](u32 reg) {
                    if (reg < range.base_register ||
                        reg - range.base_register >= count) {
                        return;
                    }
                    const u32 slot = shader.slot_of(set, range.space, reg);
                    if (slot >= slots[set]) return;
                    const u64 at = static_cast<u64>(base) + range.table_offset +
                                   (reg - range.base_register);
                    sources[set][slot] = {Source::Kind::Record,
                                          set == SET_SAMPLER ? &heap->records[at]
                                                             : table_record(*heap, at),
                                          0, index, nullptr};
                };
                if (shader.table_mode) {
                    for (const auto& run : shader.runs[set]) {
                        if (run.space != range.space) continue;
                        for (u32 k = 0; k < run.count; ++k) {
                            bind_register(run.first_register + k);
                        }
                    }
                } else if (range.space == 0) {
                    for (u32 reg = range.base_register;
                         reg < slots[set] && reg - range.base_register < count;
                         ++reg) {
                        bind_register(reg);
                    }
                }
            }
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
            const u32 slot =
                shader.slot_of(SET_CBV, p.space, p.shader_register);
            if (slot < slots[SET_CBV]) {
                sources[SET_CBV][slot] = {Source::Kind::Constants, nullptr, 0,
                                          index, nullptr};
            }
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
        case D3D12_ROOT_PARAMETER_TYPE_UAV: {
            const u32 set = p.type == D3D12_ROOT_PARAMETER_TYPE_CBV ? SET_CBV
                            : p.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? SET_SRV
                                                                       : SET_UAV;
            const u32 slot = shader.slot_of(set, p.space, p.shader_register);
            if (slot < slots[set] && arg != nullptr && arg->set) {
                sources[set][slot] = {Source::Kind::View, nullptr, arg->va,
                                      index, nullptr};
            }
            break;
        }
        default:
            break;
        }
    }
}

void Replayer::bind_stage_gather_reserved(
    ReplayState& st, u32 stage, const CompiledShader& shader,
    const RootLayout* root, const std::array<u32, 4>& slots,
    bool sampler_fast_hit) {
    using Source = BindingSource;
    auto& sources = m_binding_sources;
    // SM 6.6 SamplerDescriptorHeap[] (graphics::kDxbcSamplerHeapSpace):
    // element e is slot e of the bound sampler heap, the whole of it
    // (D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE slots, compile_shader).
    if (shader.table_mode && st.heaps[1] != nullptr && !sampler_fast_hit) {
        DescriptorHeap* samplers = st.heaps[1];
        for (const auto& run : shader.runs[SET_SAMPLER]) {
            if (run.space != ::vitreo::graphics::kDxbcSamplerHeapSpace) continue;
            for (u32 k = 0; k < run.count && k < samplers->records.size(); ++k) {
                const u32 slot = run.first_slot + k;
                if (slot >= slots[SET_SAMPLER]) break;
                sources[SET_SAMPLER][slot] = {Source::Kind::Record,
                                              &samplers->records[k], 0, 0,
                                              nullptr};
            }
        }
    }
    {
        // The reserved bindings (CompiledShader::rt_reserved): a top level's
        // blob view always; a DispatchRays megakernel's shader tables and
        // dispatch constants.
        // Local root descriptors first (what 6): their acceleration
        // structures have companions too.
        for (const auto& r : shader.rt_reserved) {
            if (r.what != 6 || rt_dispatch_ == nullptr || r.as_slot >= rt_dispatch_->local_views.size()) continue;
            const auto& vas = rt_dispatch_->local_views[r.as_slot];
            for (u32 e = 1; e < vas.size() && e < r.count; ++e) {
                if (r.slot + e < slots[r.set] && vas[e] != 0) {
                    sources[r.set][r.slot + e] = {Source::Kind::View, nullptr, vas[e], 0, nullptr};
                }
            }
        }
        for (const auto& r : shader.rt_reserved) {
            if (r.slot >= slots[r.set] || r.what == 6) continue;
            // A sampler-memo hit gathers no sampler sources: a local static
            // sampler (what 8) is the shader's own, so the memo already
            // holds its record.
            if (r.set == SET_SAMPLER && sampler_fast_hit) continue;
            if (r.what != 5 && r.what != 8 && rt_dispatch_ == nullptr) continue;
            if (r.what < 4) {
                if (rt_dispatch_->tables[r.what] != 0) {
                    sources[r.set][r.slot] = {Source::Kind::View, nullptr, rt_dispatch_->tables[r.what], 0, nullptr};
                }
            } else if (r.what == 4) {
                sources[r.set][r.slot] = {Source::Kind::Direct, nullptr, 0, 0, nullptr};
            } else if (r.what == 7) {
                sources[r.set][r.slot] = {Source::Kind::Translation, nullptr, 0, 0, nullptr};
            } else if (r.what == 8) {
                if (r.as_slot < shader.rt_samplers.size()) {
                    sources[r.set][r.slot] = {Source::Kind::Static, nullptr, 0, 0, &shader.rt_samplers[r.as_slot]};
                }
            } else {
                // Each element's blob view: the VA its element is bound from.
                for (u32 e = 0; e < r.count; ++e) {
                    if (r.as_slot + e >= slots[SET_SRV] || r.slot + e >= slots[r.set]) break;
                    const Source& as = sources[SET_SRV][r.as_slot + e];
                    const u64 va = as.kind == Source::Kind::View ? as.va
                                   : as.kind == Source::Kind::Record && as.record != nullptr
                                       ? as.record->first_element
                                       : 0u;
                    if (va != 0) sources[r.set][r.slot + e] = {Source::Kind::View, nullptr, va, 0, nullptr};
                }
            }
        }
    }
    for (const BindingSampler& s : root->static_samplers) {
        const u32 slot =
            shader.slot_of(SET_SAMPLER, s.space, s.shader_register);
        if (!sampler_fast_hit && slot < slots[SET_SAMPLER] && visible_to(s.visibility, stage)) {
            sources[SET_SAMPLER][slot] = {Source::Kind::Static, nullptr, 0, 0,
                                          &s.state};
        }
    }
}

bool Replayer::bind_stage_sampler_memo(
    BindStageState& s, u32 set, ReplayResources::SamplerMemo* memo,
    ::vitreo::graphics::BackendDescriptorTable* t,
    std::vector<std::pair<u8, const void*>>& sampler_key) {
    using Source = BindingSource;
    auto& sources = m_binding_sources;
    const auto& shader = s.shader;
    const auto& slots = s.slots;
    auto& out = s.out;
    auto& push = s.push;
    auto& sampler_records = s.sampler_records;
    u32& point_mip_mask = s.point_mip_mask;
    u32& nudge_mask = s.nudge_mask;
    if (s.sampler_fast_hit && memo->table == t) {
        s.memo_records = memo;
        for (u32 k = 0; k < 16 && k < push.size(); ++k) {
            if ((memo->bias_mask & (1u << k)) != 0u) push[k] = memo->bias[k];
        }
        point_mip_mask |= memo->point_mip_mask;
        nudge_mask |= memo->nudge_mask;
        out[set] = t;
        return true;
    }
    sampler_key.reserve(slots[set]);
    for (const Source& src : sources[SET_SAMPLER]) {
        sampler_key.emplace_back(
            static_cast<u8>(src.kind),
            src.kind == Source::Kind::Static
                ? static_cast<const void*>(src.sampler)
                : static_cast<const void*>(src.record));
    }
    const DescriptorHeap* heap = s.st.heaps[1];
    const u64 generation = heap != nullptr ? heap->watch() : 0u;
    if (memo->valid && memo->shader == &shader && memo->table == t &&
        memo->heap == heap && memo->generation == generation &&
        memo->sources == sampler_key &&
        (!memo->opaque_black || memo->misplaced_alpha == s.misplaced_alpha) &&
        memo->records.size() == sampler_records.size()) {
        if (memo->record_buffer) {
            s.memo_records = memo;
        } else {
            sampler_records = memo->records;
        }
        for (u32 k = 0; k < 16 && k < push.size(); ++k) {
            if ((memo->bias_mask & (1u << k)) != 0u) push[k] = memo->bias[k];
        }
        point_mip_mask |= memo->point_mip_mask;
        nudge_mask |= memo->nudge_mask;
        out[set] = t;
        return true;
    }
    memo->valid = false;
    memo->heap = heap;
    memo->generation = generation;
    return false;
}

void Replayer::bind_stage_slot(BindStageState& s, u32 set, u32 slot,
                               ::vitreo::graphics::BackendDescriptorTable* t) {
    using Source = BindingSource;
    auto& sources = m_binding_sources;
    const auto& shader = s.shader;
    const auto& args = s.args;
    const bool dynamic_samplers = s.dynamic_samplers;
    const u32 real_samplers = s.real_samplers;
    const Source& src = sources[set][slot];
    if (set == SET_SAMPLER && dynamic_samplers && slot >= real_samplers) {
        // The border twin of real slot `slot - real_samplers`: no
        // root-signature source names the upper half itself, so it
        // follows its primary whatever that primary's source is.
        const Source& from = sources[SET_SAMPLER][slot - real_samplers];
        const SamplerState* primary =
            from.kind == Source::Kind::Static ? from.sampler
            : from.kind == Source::Kind::Record && from.record != nullptr &&
                    from.record->type == DescriptorType::Sampler
                ? &from.record->sampler
                : nullptr;
        if (primary == nullptr ||
            !d3d_sampler_record_needs_border_twin(sampler_fields(*primary), s.misplaced_alpha)) {
            t->clear_slot(slot);
            return;
        }
        ::vitreo::graphics::BackendSamplerDesc twin{};
        d3d_backend_sampler(sampler_fields(*primary), twin, nullptr);
        // Opaque white: the blend weight is hi - lo.
        twin.border_color = 0xffffffffu;
        (void)t->set_sampler(slot, twin);
        return;
    }
    switch (src.kind) {
    case Source::Kind::None:
        // Internal CBV records bind after the shader's ordinary slots.
        // Avoid invalidating a binding they are about to write again.
        if (!s.reuse_cbv_payloads || set != SET_CBV || !s.overwrites_cbv(slot)) {
            t->clear_slot(slot);
        }
        if (set == SET_CBV) s.note_cbv_limit(slot, 0);
        else if (set == SET_SRV || set == SET_UAV) s.note_null(set, slot, true);
        break;
    case Source::Kind::Direct:
        // The DispatchRays constants (Replayer::rt_dispatch_).
        if (rt_dispatch_ == nullptr ||
            !t->set_buffer(slot, rt_dispatch_->constants, rt_dispatch_->constants_offset)) {
            t->clear_slot(slot);
            if (set == SET_CBV) s.note_cbv_limit(slot, 0);
            break;
        }
        if (set == SET_CBV) s.note_cbv_limit(slot, ::vitreo::graphics::kRtConstWords / 4u);
        break;
    case Source::Kind::Translation:
        // The local root descriptor translation (Replayer::rt_dispatch_).
        if (rt_dispatch_ == nullptr || rt_dispatch_->translation == nullptr ||
            !t->set_buffer(slot, rt_dispatch_->translation, rt_dispatch_->translation_offset)) {
            t->clear_slot(slot);
            s.note_null(set, slot, true);
            break;
        }
        s.note_null(set, slot, false);
        s.note_view_size(set, slot, rt_dispatch_->translation_words);
        break;
    case Source::Kind::Constants: {
        const auto& values = args[src.parameter].constants;
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        u64 offset = 0;
        const u32 zero = 0;
        if (!upload(values.empty() ? static_cast<const void*>(&zero)
                                   : values.data(),
                    values.empty() ? 4u : values.size() * 4u, buffer,
                    offset, nullptr,
                    ::vitreo::graphics::frame_profile::Counter::DispatchUploadRootConstantsBytes)) {
            t->clear_slot(slot);
            if (set == SET_CBV) s.note_cbv_limit(slot, 0);
            break;
        }
        (void)t->set_buffer(slot, buffer, static_cast<unsigned>(offset));
        if (set == SET_CBV) {
            s.note_cbv_limit(
                slot, values.empty()
                          ? 0u
                          : static_cast<u32>((values.size() + 3u) / 4u));
        }
        break;
    }
    case Source::Kind::View: {
        if (set == SET_SRV && slot < shader.srv_slot_acceleration.size() &&
            shader.srv_slot_acceleration[slot] != 0) {
            // A root SRV naming a top-level acceleration structure.
            (void)bind_acceleration_structure(*t, slot, src.va);
            s.note_null(set, slot, false);
            break;
        }
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        u64 offset = 0;
        if (!f.resolve_va(src.va, 0, buffer, offset)) {
            if (set == SET_CBV) {
                install_null_constants(f, *t, slot);
                s.note_cbv_limit(slot, 0);
            } else {
                t->clear_slot(slot);
                if (set == SET_SRV || set == SET_UAV) s.note_null(set, slot, true);
            }
            break;
        }
        if (!t->set_buffer(slot, buffer, offset)) {
            if (offset > 0xFFFFFFFFull) {
                unimplemented("ExecuteCommandLists",
                              "a buffer view more than 4 GiB into "
                              "its heap");
                t->clear_slot(slot);
                if (set == SET_CBV) s.note_cbv_limit(slot, 0);
                else if (set == SET_SRV || set == SET_UAV) {
                    s.note_null(set, slot, true);
                }
                break;
            }
        }
        if (set == SET_CBV) {
            s.note_cbv_limit(slot, f.buffer_words_from_va(src.va) / 4u);
        } else if (set == SET_SRV || set == SET_UAV) {
            s.note_view_size(set, slot, f.buffer_words_from_va(src.va));
            s.note_null(set, slot, false);
        }
        break;
    }
    case Source::Kind::Static:
    case Source::Kind::Record: {
        bind_stage_record_slot(s, set, slot, t, src);
        break;
    }
    }
}

namespace {
/// The Descriptor fields bind_view reads for an SRV or UAV.
[[nodiscard]] bool same_view(const Descriptor& a, const Descriptor& b) noexcept {
    return a.type == b.type && a.dimension == b.dimension && a.format == b.format &&
           a.resource == b.resource && a.resource_serial == b.resource_serial &&
           a.component_mapping == b.component_mapping && a.flags == b.flags &&
           a.first_element == b.first_element && a.num_elements == b.num_elements &&
           a.structure_stride == b.structure_stride &&
           a.most_detailed_mip == b.most_detailed_mip && a.mip_levels == b.mip_levels &&
           a.first_slice == b.first_slice && a.array_size == b.array_size &&
           a.plane_slice == b.plane_slice;
}
}  // namespace

u32 Replayer::bind_view_memo(u32 stage, ::vitreo::graphics::BackendDescriptorTable& t,
                             unsigned slot, const Descriptor& d, bool uav,
                             bool& bound, bool uint_view, bool buffer_view, bool array_view) {
    // Not memoised: what bind_view also records or traces, and an
    // acceleration structure (re-resolved when the VA map changes).
    const bool eligible =
        stage < rr.view_memo.size() && !f.m_stage_capturing &&
        !(!uav && d.dimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) &&
        !trace_srv_lod_enabled();
    if (!eligible) return bind_view(t, slot, d, uav, bound, uint_view, buffer_view, array_view);
    std::vector<ReplayResources::ViewMemo>& memos = rr.view_memo[stage][uav ? 1u : 0u];
    if (memos.size() <= slot) memos.resize(static_cast<usize>(slot) + 1u);
    ReplayResources::ViewMemo& m = memos[slot];
    const u8 mode = static_cast<u8>((uint_view ? 1u : 0u) | (buffer_view ? 2u : 0u) |
                                    (array_view ? 4u : 0u));
    u64 word = 0;
    const void* owned = nullptr;
    const void* storage = nullptr;
    if (m.table == &t && m.mode == mode && same_view(m.d, d) &&
        t.slot_contents(slot, word, owned, storage) && word == m.word &&
        owned == m.owned && storage == m.storage) {
        bound = m.bound;
        m_typed_raw_words = m.raw_words;
        if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            ::vitreo::graphics::frame_profile::add(
                ::vitreo::graphics::frame_profile::Counter::ViewMemoHits);
        }
        return m.words;
    }
    const u32 words = bind_view(t, slot, d, uav, bound, uint_view, buffer_view, array_view);
    if (t.slot_contents(slot, m.word, m.owned, m.storage)) {
        m.table = &t;
        m.d = d;
        m.mode = mode;
        m.bound = bound;
        m.words = words;
        m.raw_words = m_typed_raw_words;
    } else {
        m.table = nullptr;
    }
    return words;
}

void Replayer::bind_stage_record_slot(BindStageState& s, u32 set, u32 slot,
                                      ::vitreo::graphics::BackendDescriptorTable* t,
                                      const BindingSource& src) {
    using Source = BindingSource;
    const auto& shader = s.shader;
    auto& push = s.push;
    auto& sampler_records = s.sampler_records;
    const u32 real_samplers = s.real_samplers;
    u32& point_mip_mask = s.point_mip_mask;
    u32& nudge_mask = s.nudge_mask;
    if (set == SET_SAMPLER) {
        const auto state_of = [](const Source& from) -> const SamplerState* {
            if (from.kind == Source::Kind::Static) return from.sampler;
            if (from.kind == Source::Kind::Record &&
                from.record != nullptr &&
                from.record->type == DescriptorType::Sampler) {
                return &from.record->sampler;
            }
            return nullptr;
        };
        const SamplerState* state = state_of(src);
        if (state == nullptr) {
            t->clear_slot(slot);
            return;
        }
        const D3DSamplerFields fields = sampler_fields(*state);
        ::vitreo::graphics::BackendSamplerDesc sampler{};
        float bias = 0.0f;
        d3d_backend_sampler(fields, sampler, &bias);
        s.opaque_black |= d3d_sampler_binds_opaque_black(fields, false);
        if (d3d_sampler_binds_opaque_black(fields, s.misplaced_alpha)) {
            sampler.border_color = 0xFF000000u;
        }
        (void)t->set_sampler(slot, sampler);
        if (!sampler_records.empty() && slot < real_samplers) {
            s.sampler_features |= d3d_write_sampler_state_record(
                fields, bias,
                sampler_records.data() +
                    slot * ::vitreo::graphics::kSamplerStateRecordWords,
                s.misplaced_alpha);
        } else if (slot < 16) {
            std::memcpy(push.data() + slot, &bias, 4);
            if (d3d_point_mip_filter(state->filter)) {
                point_mip_mask |= 1u << slot;
            }
            if (d3d_point_mip_tie_nudged(state->filter)) {
                nudge_mask |= 1u << slot;
            }
        }
        return;
    }
    const Descriptor& d = *src.record;
    if (set == SET_CBV) {
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        u64 offset = 0;
        if (d.type != DescriptorType::Cbv ||
            !f.resolve_va(d.first_element, d.num_elements, buffer,
                          offset)) {
            install_null_constants(f, *t, slot);
            s.note_cbv_limit(slot, 0);
            return;
        }
        if (!t->set_buffer(slot, buffer, offset)) {
            if (offset > 0xFFFFFFFFull) {
                unimplemented("ExecuteCommandLists",
                              "a buffer view more than 4 GiB "
                              "into its heap");
                install_null_constants(f, *t, slot);
                s.note_cbv_limit(slot, 0);
                return;
            }
        }
        // SizeInBytes is a multiple of 256 (Learn,
        // D3D12_CONSTANT_BUFFER_VIEW_DESC). One vector is 16 bytes.
        s.note_cbv_limit(slot, d.num_elements / 16u);
        return;
    }
    const bool uav = set == SET_UAV;
    if (d.type != (uav ? DescriptorType::Uav : DescriptorType::Srv)) {
        t->clear_slot(slot);
        return;
    }
    bool bound = false;
    const bool uint_view = uav && shader.uint_view_uav(set, slot);
    const bool buffer_view = shader.buffer_view_slot(set, slot);
    const u32 words = bind_view_memo(s.stage, *t, slot, d, uav, bound,
                                     uint_view, buffer_view, shader.array_texture_slot(set, slot));
    s.note_view_size(set, slot, words);
    s.note_typed_bias(set, slot, words);
    s.note_null(set, slot, !bound);
    // The size table: t0..t127, then u0..u7 (dxbc_to_spirv.hpp
    // kGuardSizeTableOffset); a slot past it is unguarded.
    // Shader model 5.0 reads this push block. 5.1 reads
    // srv_view_sizes / uav_view_sizes instead.
    const u32 entry = uav ? ::vitreo::graphics::kGuardSizeSrvSlots + slot : slot;
    if ((uav ? slot < ::vitreo::graphics::kGuardSizeUavSlots
             : slot < ::vitreo::graphics::kGuardSizeSrvSlots)) {
        push[::vitreo::graphics::kGuardSizeTableOffset / 4 + entry] = words;
    }
}

bool Replayer::bind_stage_sampler_records(BindStageState& s) {
    const u32 stage = s.stage;
    const auto& shader = s.shader;
    auto& sampler_records = s.sampler_records;
    ReplayResources::SamplerMemo* const memo_records = s.memo_records;
    ReplayResources::SamplerMemo* const memo_filled = s.memo_filled;
    if (memo_records != nullptr) {
        auto* cbv = rr.tables[stage][SET_CBV].get();
        if (cbv == nullptr ||
            !cbv->set_buffer(shader.sampler_state_slot, memo_records->record_buffer.get(), 0))
            return false;
    } else if (!sampler_records.empty()) {
        // After the sampler table is resolved: the records are complete.
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        u64 offset = 0;
        auto* cbv = rr.tables[stage][SET_CBV].get();
        if (memo_filled != nullptr && cbv != nullptr) {
            // A buffer of the memo's own, which later matching draws bind
            // again; the one it replaces lives until the GPU is past it.
            const u64 now = generation();
            auto& retired = rr.retired_sampler_records;
            // Appended in generation order and completed in that order: the
            // retired entries are a prefix (no walk of the whole list).
            retired.erase(retired.begin(),
                          std::find_if(retired.begin(), retired.end(),
                                       [&](const auto& r) {
                                           return !f.m_backend.generation_complete(r.second);
                                       }));
            if (memo_filled->record_buffer) {
                retired.emplace_back(std::move(memo_filled->record_buffer), now);
            }
            ::vitreo::graphics::BackendBufferDesc desc{};
            desc.byte_width = sampler_records.size() * 4u;
            desc.shader_resource = true;
            desc.constant_buffer = true;
            const bool cache_enabled =
                switches::d3d12::d3d12_sampler_record_cache.enabled();
            const bool reuse = cache_enabled &&
                !diagnostics::ab_cycle_off("d3d12-sampler-record-cache");
            auto created = reuse ? rr.sampler_record_buffers.find(sampler_records)
                                 : SamplerRecordBufferCache::Buffer{};
            ::vitreo::graphics::compile_profile::note(created ? ::vitreo::graphics::compile_profile::SamplerBufferHit
                                                     : ::vitreo::graphics::compile_profile::SamplerBufferMiss);
            if (!created) {
                created = f.m_backend.create_buffer(desc, sampler_records.data());
                if (reuse && created && created->valid())
                    (void)rr.sampler_record_buffers.remember(sampler_records, created);
            }
            if (created && created->valid()) {
                memo_filled->record_buffer = std::move(created);
                if (!cbv->set_buffer(shader.sampler_state_slot,
                                      memo_filled->record_buffer.get(), 0)) return false;
                sampler_records.clear();
            }
        }
        if (!sampler_records.empty()) {
            if (cbv == nullptr ||
                !upload(sampler_records.data(), sampler_records.size() * 4u, buffer,
                        offset, nullptr,
                        ::vitreo::graphics::frame_profile::Counter::DispatchUploadSamplerRecordsBytes) ||
                !cbv->set_buffer(shader.sampler_state_slot, buffer, offset)) return false;
        }
    }
    return true;
}

bool Replayer::bind_stage_view_sizes(BindStageState& s) {
    using Counter = ::vitreo::graphics::frame_profile::Counter;
    const u32 stage = s.stage;
    const auto& shader = s.shader;
    const auto bind_view_sizes = [&](const std::vector<u32>& words,
                                     u32 size_slot, CbvPayload payload,
                                     Counter category) -> bool {
        if (words.empty() || size_slot == ~0u) return true;
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        u64 offset = 0;
        auto* cbv = rr.tables[stage][SET_CBV].get();
        const usize bytes = words.size() * sizeof(u32);
        if (cbv != nullptr && bytes > CONSTANT_CHUNK_BYTES) {
            // Past one upload chunk (a table of thousands of slots: a
            // DispatchRays megakernel's local view arrays at 8 typed-bias
            // words a slot): a buffer of its own, kept until the GPU is
            // past this recording.
            ::vitreo::graphics::BackendBufferDesc desc{};
            desc.byte_width = bytes;
            desc.shader_resource = true;
            desc.constant_buffer = true;
            std::shared_ptr<::vitreo::graphics::BackendBuffer> own =
                f.m_backend.create_buffer(desc, words.data());
            if (!own || !own->valid()) return false;
            (void)cbv->set_buffer(size_slot, own.get(), 0);
            auto& retired = rr.retired_sampler_records;
            // Appended in generation order and completed in that order: the
            // retired entries are a prefix (no walk of the whole list).
            retired.erase(retired.begin(),
                          std::find_if(retired.begin(), retired.end(),
                                       [&](const auto& r) {
                                           return !f.m_backend.generation_complete(r.second);
                                       }));
            retired.emplace_back(std::move(own), generation());
            return true;
        }
        if (cbv == nullptr) return false;
        const bool reuse = s.reuse_cbv_payloads && payload != CbvPayload::Count;
        const bool uploaded = reuse
                                  ? upload_cbv_payload(stage, words, payload, buffer, offset, category)
                                  : upload(words.data(), bytes, buffer, offset, nullptr, category);
        if (!uploaded || offset > 0xFFFFFFFFull) return false;
        if (!cbv->set_buffer(size_slot, buffer, static_cast<unsigned>(offset)) && reuse) {
            const auto& sources = m_binding_sources[SET_CBV];
            if (size_slot < sources.size() && sources[size_slot].kind == BindingSource::Kind::None) {
                cbv->clear_slot(size_slot);
            }
        }
        return true;
    };
    if (!bind_view_sizes(s.srv_view_sizes, shader.srv_view_size_slot, CbvPayload::SrvSize,
                         Counter::DispatchUploadViewSizesBytes) ||
        !bind_view_sizes(s.uav_view_sizes, shader.uav_view_size_slot, CbvPayload::UavSize,
                         Counter::DispatchUploadViewSizesBytes) ||
        !bind_view_sizes(s.cbv_limits, shader.cbv_limit_slot,
                         s.reuse_cbv_limits ? CbvPayload::Limit : CbvPayload::Count,
                         Counter::DispatchUploadCbvLimitsBytes) ||
        !bind_view_sizes(s.srv_null, shader.srv_null_slot, CbvPayload::SrvNull,
                         Counter::DispatchUploadNullFlagsBytes) ||
        !bind_view_sizes(s.uav_null, shader.uav_null_slot, CbvPayload::UavNull,
                         Counter::DispatchUploadNullFlagsBytes) ||
        !bind_view_sizes(s.srv_typed_bias, shader.srv_typed_bias_slot, CbvPayload::SrvBias,
                         Counter::DispatchUploadTypedBiasBytes) ||
        !bind_view_sizes(s.uav_typed_bias, shader.uav_typed_bias_slot, CbvPayload::UavBias,
                         Counter::DispatchUploadTypedBiasBytes)) {
        return false;
    }
    return true;
}

u64 Replayer::window_segment_base(const CompiledShader::HeapWindow::Segment& segment,
                                  const RootLayout& root, u32 stage,
                                  const std::vector<ReplayState::RootArg>& args,
                                  DescriptorHeap*& heap, bool visible) {
    constexpr u64 nowhere = ~u64{0};
    if (segment.parameter == CompiledShader::HeapWindow::kHeapStart) return 0;
    if (!visible && !heap_window_parameter_visible(root, segment.parameter, stage)) return nowhere;
    if (segment.parameter >= args.size() || !args[segment.parameter].set) return nowhere;
    u32 base = 0;
    DescriptorHeap* found = f.gpu_descriptor(args[segment.parameter].table, base);
    if (found == nullptr || found->type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return nowhere;
    if (heap == nullptr) heap = found;
    return found == heap ? static_cast<u64>(base) + segment.table_offset : nowhere;
}

void Replayer::reach_array_views(const CompiledShader& shader, DescriptorHeap& heap,
                                 std::span<const u64> bases) {
    const auto& window = shader.heap_window;
    const u64 limit = heap.records.size();
    // Which slots an open-ended array reads is not known here. Past this many
    // only the descriptors that are array views have one.
    constexpr u64 kMostSlots = 4096;
    const auto reach = [&](u64 first, u64 end) {
        end = std::min(end, limit);
        if (first >= end) return;
        if (end - first > kMostSlots) {
            unimplemented("ExecuteCommandLists",
                          "an array of array textures read at views without an array past its "
                          "first 4096 descriptors");
            end = first + kMostSlots;
        }
        heap.reach_array_views(first, end);
        m_window_array_ranges.push_back({static_cast<u32>(first), static_cast<u32>(end)});
    };
    for (usize k = 0; k < bases.size(); ++k) {
        const auto& segment = window.segments[k];
        if (!segment.array_texture || bases[k] >= limit) continue;
        const bool unbounded = segment.count == ::vitreo::graphics::kDxbcUnboundedRange;
        const bool direct = segment.parameter == CompiledShader::HeapWindow::kHeapStart;
        const std::vector<u32>* offsets =
            !unbounded ? nullptr
            : direct   ? (window.direct_indices ? &*window.direct_indices : nullptr)
                       : (segment.literal_offsets.empty() ? nullptr : &segment.literal_offsets);
        if (offsets != nullptr) {
            for (const u32 offset : *offsets) reach(bases[k] + offset, bases[k] + offset + 1u);
        } else {
            // Indexing past the root signature's range is undefined.
            reach(bases[k], bases[k] + std::min(segment.count, segment.range_left));
        }
    }
}

std::optional<Replayer::WindowBound> Replayer::window_bound(
    const BindStageState& s, const ::vitreo::graphics::HeapWindowUpperBound& bound) const {
    const RootLayout* const root = s.root;
    const u32 slot = s.shader.slot_of(SET_CBV, bound.space, bound.shader_register);
    const auto& sources = m_binding_sources[SET_CBV];
    if (slot >= sources.size()) return std::nullopt;
    const BindingSource& source = sources[slot];
    if (source.parameter >= root->parameters.size() || source.parameter >= s.args.size() ||
        !s.args[source.parameter].set) return std::nullopt;
    const BindingParameter& parameter = root->parameters[source.parameter];
    const auto& arg = s.args[source.parameter];
    if (source.kind == BindingSource::Kind::Constants) {
        if (bound.word < parameter.num_32bit_values && bound.word < arg.constants.size()) {
            return WindowBound{0, arg.constants[bound.word]};
        }
        return std::nullopt;
    }
    // The ordinary bound CBV, excluding unsupported/uninstalled views.
    if (slot >= s.cbv_limits.size() || bound.word / 4u >= s.cbv_limits[slot])
        return std::nullopt;
    if (source.kind != BindingSource::Kind::View ||
        parameter.type != D3D12_ROOT_PARAMETER_TYPE_CBV ||
        source.va != arg.va) return std::nullopt;
    if (root->version != D3D_ROOT_SIGNATURE_VERSION_1_0 &&
        parameter.flags != D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC &&
        parameter.flags != D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE) return std::nullopt;
    // STATIC_WHILE_SET_AT_EXECUTE does not guarantee data before GPU
    // execution. The other eligible flags and private UPLOAD memory
    // together exclude CPU updates after submission and GPU writes.
    const u64 byte_offset = static_cast<u64>(bound.word) * sizeof(u32);
    if (source.va == 0 || byte_offset > UINT64_MAX - source.va) return std::nullopt;
    return WindowBound{source.va + byte_offset, 0};
}

void Replayer::reach_window(const BindStageState& s, DescriptorHeap& heap,
                            std::span<const u64> bases) {
    const auto& window = s.shader.heap_window;
    const u64 limit = heap.records.size();
    for (usize k = 0; k < bases.size(); ++k) {
        const auto& segment = window.segments[k];
        // Vertex stages note what they read, the others what they write.
        if (bases[k] >= limit ||
            (s.stage != STAGE_VERTEX && segment.views.type != DescriptorType::Uav)) {
            continue;
        }
        ReachedRun run{.heap = &heap, .first = bases[k], .views = segment.views};
        const auto slots = [&](const std::vector<u32>& offsets) {
            for (const u32 offset : offsets) {
                run.first = bases[k] + offset;
                run.end = run.first + 1u;
                reach_run(run);
            }
        };
        if (segment.count != ::vitreo::graphics::kDxbcUnboundedRange) {
            run.end = run.first + segment.count;
        } else if (segment.parameter == CompiledShader::HeapWindow::kHeapStart) {
            if (window.direct_indices) {
                slots(*window.direct_indices);
                continue;
            }
            run.end = limit;
        } else if (literal_table_window_reach_ && !segment.literal_offsets.empty()) {
            slots(segment.literal_offsets);
            continue;
        } else {
            run.end = run.first + segment.range_left;
            const auto bound = runtime_table_window_reach_ && segment.upper_bound
                                   ? window_bound(s, *segment.upper_bound)
                                   : std::nullopt;
            if (bound) {
                run.bound_scale = segment.upper_bound->scale;
                run.bound_add = segment.upper_bound->add;
                run.bound_least = segment.largest_literal;
                run.bound_va = bound->va;
                if (bound->va == 0) run.end = run.end_for(bound->value);
            }
        }
        reach_run(run);
    }
}

bool Replayer::bind_stage_heap_window(BindStageState& s,
                                      const ClosedComputeBindingPlan* compute_bindings) {
    ReplayState& st = s.st;
    const u32 stage = s.stage;
    const auto& shader = s.shader;
    const RootLayout* root = s.root;
    const auto& args = s.args;
    auto& out = s.out;
    // The heap window (CompiledShader::heap_window): the bound
    // CBV/SRV/UAV heap, and for each segment the slot its table range
    // starts at. Replay resolves reachable dirty slots and leaves others
    // pending. A segment this stage cannot see, or
    // whose table is unset or in another heap, gets base = limit and
    // drops out (an element no segment covers reads the sentinel).
    DescriptorHeap* heap = st.heaps[0];
    auto& bases = m_window_bases;
    bases.assign(shader.heap_window.segments.size(), ~u64{0});
    const auto resolve_base = [&](usize k, bool visible) {
        bases[k] = window_segment_base(shader.heap_window.segments[k], *root, stage, args, heap,
                                       visible);
    };
    if (compute_bindings != nullptr) {
        for (usize k : compute_bindings->heap_window_segments) resolve_base(k, true);
    } else {
        for (usize k = 0; k < bases.size(); ++k) resolve_base(k, false);
    }
    const u32 limit = heap != nullptr ? static_cast<u32>(heap->records.size()) : 0u;
    if (reach_ != nullptr && heap != nullptr) reach_window(s, *heap, bases);
    const HeapWindowRegions& regions = shader.heap_window.regions;
    m_window_array_ranges.clear();
    if (regions.array_views && heap != nullptr) reach_array_views(shader, *heap, bases);
    // Tiled buffer residency is uploaded for the entire mirror.
    const bool tiled_residency = shader.heap_window.residency_slot != ~0u;
    u32 suffix_begin = limit;
    u32 prefix_end = 0;
    u64 literal_table_segments = 0;
    u64 runtime_table_segments = 0;
    std::optional<std::array<u32, 4>> residue_suffixes;
    const auto observe_bound = [&](const ::vitreo::graphics::HeapWindowUpperBound& bound)
        -> std::optional<u32> {
        // A translation cannot rely on a value read now: the list may run
        // with another one.
        if (rt_dispatch_ != nullptr || f.m_stage_capturing || translation_ != nullptr) return std::nullopt;
        const auto found = window_bound(s, bound);
        if (!found) return std::nullopt;
        u32 value = found->value;
        if (found->va != 0 && !f.read_upload_va(found->va, &value, sizeof(value), true)) {
            return std::nullopt;
        }
        return value;
    };
    m_window_ranges.clear();
    for (usize k = 0; !tiled_residency && suffix_begin != 0 && k < bases.size(); ++k) {
        if (bases[k] >= limit) continue;
        const auto& segment = shader.heap_window.segments[k];
        if (segment.parameter == CompiledShader::HeapWindow::kHeapStart &&
            shader.heap_window.direct_indices) continue;
        const u32 first = static_cast<u32>(bases[k]);
        const u32 count = segment.count;
        if (count == ::vitreo::graphics::kDxbcUnboundedRange) {
            if (literal_table_window_reach_ && !segment.literal_offsets.empty()) {
                ++literal_table_segments;
                for (const u32 offset : segment.literal_offsets) {
                    if (offset >= limit - first) break;  // sorted at translation
                    const u32 slot = first + offset;
                    m_window_ranges.push_back({slot, slot + 1u});
                }
                continue;
            }
            const u32 residue_mask = segment.residue_mask & 0xfu;
            if (runtime_table_window_reach_ && segment.upper_bound) {
                const auto& bound = *segment.upper_bound;
                if (const auto value = observe_bound(bound)) {
                    const u64 upper = std::max<u64>(segment.largest_literal,
                        static_cast<u64>(*value) * bound.scale + bound.add);
                    if (upper < limit - first - 1u) {
                        const u32 end = first + static_cast<u32>(upper) + 1u;
                        const u32 mask = literal_table_window_reach_ && residue_mask ? residue_mask : 0xfu;
                        m_window_ranges.push_back({first, end, static_cast<u8>(mask), true});
                        if (first == 0 && mask == 0xfu) prefix_end = std::max(prefix_end, end);
                        ++runtime_table_segments;
                        continue;
                    }
                }
            }
            if (literal_table_window_reach_ &&
                segment.parameter != CompiledShader::HeapWindow::kHeapStart &&
                residue_mask != 0u && residue_mask != 0xfu) {
                if (!residue_suffixes) residue_suffixes = std::array{limit, limit, limit, limit};
                // Each relative residue becomes an absolute slot residue at
                // this table's base. Suffixes for one residue union by min.
                for (u32 offset = 0; offset < std::min(4u, limit - first); ++offset) {
                    if ((residue_mask & (1u << offset)) == 0u) continue;
                    const u32 slot = first + offset;
                    u32& begin = (*residue_suffixes)[slot & 3u];
                    begin = std::min(begin, slot);
                }
                continue;
            }
            // The shader accepts offsets below limit - base. Every valid
            // index is therefore in this suffix, including base zero for
            // direct resource heap indexing.
            suffix_begin = std::min(suffix_begin, first);
        } else {
            const u32 end = first + std::min(count, limit - first);
            m_window_ranges.push_back({first, end});
            if (first == 0) prefix_end = std::max(prefix_end, end);
        }
    }
    const bool full = tiled_residency || prefix_end >= suffix_begin;
    const std::array<u32, 4>* filtered_suffixes = nullptr;
    if (!full && residue_suffixes) {
        for (u32& begin : *residue_suffixes) {
            if (begin < suffix_begin) filtered_suffixes = &*residue_suffixes;
            begin = std::min(begin, suffix_begin);
        }
    }
    if (!full && shader.heap_window.direct_indices) {
        for (const u32 slot : *shader.heap_window.direct_indices) {
            if (slot < suffix_begin) m_window_ranges.push_back({slot, slot + 1u});
        }
    }
    namespace fp = ::vitreo::graphics::frame_profile;
    fp::Counter profile_reason = fp::Counter::Count;
    if (fp::enabled()) [[unlikely]] {
        for (u64 n = 0; n < runtime_table_segments; ++n) fp::note_internal("window-runtime-table-bound");
        if (literal_table_segments != 0) {
            fp::add(fp::Counter::WindowLiteralTableSegments, literal_table_segments);
        }
        // Attribute each resolve once, with tiled residency taking
        // precedence when the stage also has unconstrained direct access.
        if (tiled_residency) {
            profile_reason = fp::Counter::WindowResolvesTiled;
        } else if (!shader.heap_window.direct_indices &&
                   std::any_of(shader.heap_window.segments.begin(), shader.heap_window.segments.end(),
                               [](const auto& segment) {
                                   return segment.parameter == CompiledShader::HeapWindow::kHeapStart;
                               })) {
            profile_reason = fp::Counter::WindowResolvesDirectUnknown;
        } else if (full) {
            profile_reason = fp::Counter::WindowResolvesFull;
        } else if (suffix_begin < limit || filtered_suffixes != nullptr) {
            profile_reason = fp::Counter::WindowResolvesSuffix;
        } else {
            profile_reason = fp::Counter::WindowResolvesBounded;
        }
    }
    auto* cbv = rr.tables[stage][SET_CBV].get();
    if (cbv == nullptr) return false;
    const bool publish = heap != nullptr && switches::d3d12::d3d12_atomic_window_replay.enabled();
    ::vitreo::graphics::BackendDescriptorTable* table = nullptr;
    ::vitreo::graphics::BackendBuffer* side = nullptr;
    if (publish && parallel_ && !tiled_residency && !f.m_stage_capturing) {
        const auto& ready = heap->published_window;
        const u64 sequence = ready.sequence.load();
        if ((sequence & 1u) == 0u) {
            auto* const candidate = ready.table.load();
            auto* const candidate_side = ready.side.load();
            if (candidate != nullptr && candidate_side != nullptr &&
                (regions.bits() & ~ready.regions.load()) == 0u &&
                heap->unchanged_since(ready.generation.load()) &&
                ready.rt_generation.load() == f.m_rt_generation &&
                ready.sequence.load() == sequence) {
                table = candidate;
                side = candidate_side;
                if (profile_reason != fp::Counter::Count) [[unlikely]] {
                    fp::add(fp::Counter::WindowSyncs);
                }
            }
        }
    }
    // A list's later draws bind the window its first one found, without the
    // lock a sync of the heap holds throughout: ExecuteCommandLists refuses
    // the translation if the heap's window is another by then.
    if (table == nullptr && translation_ != nullptr && heap != nullptr && !tiled_residency &&
        !f.m_stage_capturing) {
        for (const auto& seen : translation_->windows) {
            if (seen.heap == heap->address && seen.serial == heap->serial &&
                seen.regions.hold(regions)) {
                table = seen.table;
                side = seen.side;
                break;
            }
        }
        // Its first draw binds the window as it stands: execute resolves its
        // dirty slots before the operations are submitted.
        if (table == nullptr) {
            std::lock_guard hold(heap->window_shape_mutex);
            const auto& shape = heap->window_shape;
            if (shape.table != nullptr && shape.regions.hold(regions)) {
                table = shape.table;
                side = shape.side;
            }
        }
    }
    std::vector<u32> residency;
    if (table == nullptr) {
        // Keep the mirror stable through sync and the residency snapshot.
        // The serial replay owner does not run concurrently with workers,
        // but does with Close-time translations.
        std::unique_lock<std::mutex> replay_hold;
        if ((parallel_ || close_translate_) && heap != nullptr) {
            replay_hold = std::unique_lock(heap->window_replay_mutex);
        }
        const bool publish_update = publish &&
            (parallel_ || !clean_heap_window(*heap, regions));
        if (publish_update) heap->published_window.sequence.fetch_add(1);
        auto* window = sync_heap_window(heap, regions, full, suffix_begin,
                                        m_window_ranges, filtered_suffixes, profile_reason);
        if (heap != nullptr && !f.m_stage_capturing) heap->note_window_shape(window);
        if (window != nullptr) {
            table = window->table.get();
            side = window->side->buffer();
            if (tiled_residency) window_residency_words(heap, *window, residency);
        }
        if (publish_update) {
            auto& ready = heap->published_window;
            if (table != nullptr && window->clean_generation && !f.m_stage_capturing) {
                ready.side.store(side);
                ready.regions.store(window->regions.bits());
                ready.generation.store(*window->clean_generation);
                ready.rt_generation.store(window->rt_generation);
                ready.table.store(table);
            } else {
                ready.table.store(nullptr);
            }
            ready.sequence.fetch_add(1);
        }
        if (table == nullptr) return false;
    }
    if (translation_ != nullptr && heap != nullptr) {
        u32 reach_begin = full ? 0u : suffix_begin;
        if (!full && residue_suffixes) {
            for (const u32 begin : *residue_suffixes) reach_begin = std::min(reach_begin, begin);
        }
        if (!note_close_window(*heap, table, side, regions, reach_begin)) return false;
    }
    if (stage == STAGE_VERTEX) m_window_side = side;
    // Side storage stays owned by the heap and region growth retains the old
    // table. Shader-write declaration uses the backend's thread-safe state.
    if (shader.heap_window.writes) table->declare_shader_writes();
    if (shader.heap_window.residency_slot != ~0u) {
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        u64 offset = 0;
        if (!upload(residency.data(), residency.size() * sizeof(u32), buffer,
                    offset, nullptr, fp::Counter::DispatchUploadTiledResidencyBytes) ||
            !cbv->set_buffer(shader.heap_window.residency_slot, buffer,
                             offset)) {
            return false;
        }
    }
    u32 words = 4;
    if (compute_bindings != nullptr) {
        words = compute_bindings->heap_window_param_words;
    } else {
        for (const auto& segment : shader.heap_window.segments) {
            words = std::max(words, segment.base_word + 1u);
        }
    }
    auto& params = m_window_params;
    params.assign(words, 0u);
    params[0] = limit;
    for (usize k = 0; k < shader.heap_window.segments.size(); ++k) {
        params[shader.heap_window.segments[k].base_word] =
            static_cast<u32>(std::min<u64>(bases[k], limit));
    }
    ::vitreo::graphics::BackendBuffer* buffer = nullptr;
    u64 offset = 0;
    if (!upload_heap_window_params(params, buffer, offset) ||
        !cbv->set_buffer(shader.heap_window.params_slot, buffer, offset) ||
        !cbv->set_buffer(shader.heap_window.side_slot, side, 0)) {
        return false;
    }
    out[::vitreo::graphics::BACKEND_DESCRIPTOR_SET_HEAP_WINDOW] = table;
    return true;
}

bool Replayer::bind_stage_tiled_sources(u32 stage, const CompiledShader& shader,
                                        const std::array<u32, 4>& slots) {
    using Source = BindingSource;
    auto& sources = m_binding_sources;
    // Tiled resources tier 2: what the real slots are bound to, for
    // their companions, status twins and residency records.
    TiledStatusSources tiled;
    const auto take = [&](u32 set, u32 count, std::vector<const Descriptor*>& records,
                          std::vector<u64>* vas) {
        records.assign(count, nullptr);
        if (vas != nullptr) vas->assign(count, 0u);
        for (u32 slot = 0; slot < count && slot < sources[set].size(); ++slot) {
            const Source& src = sources[set][slot];
            if (src.kind == Source::Kind::Record) records[slot] = src.record;
            if (src.kind == Source::Kind::View && vas != nullptr) {
                (*vas)[slot] = src.va;
            }
        }
    };
    take(SET_SRV, shader.srv_companion_base, tiled.srv, &tiled.srv_va);
    take(SET_UAV, slots[SET_UAV], tiled.uav, &tiled.uav_va);
    tiled.samplers.assign(shader.status_sampler_count, nullptr);
    for (u32 slot = 0; slot < shader.status_sampler_count &&
                       slot < sources[SET_SAMPLER].size();
         ++slot) {
        const Source& src = sources[SET_SAMPLER][slot];
        if (src.kind == Source::Kind::Static) {
            tiled.samplers[slot] = src.sampler;
        } else if (src.kind == Source::Kind::Record && src.record != nullptr &&
                   src.record->type == DescriptorType::Sampler) {
            tiled.samplers[slot] = &src.record->sampler;
        }
    }
    if (!bind_tiled_status(stage, shader, tiled)) return false;
    return true;
}

template <typename Visit>
bool Replayer::visit_window_reach(ReplayState& st, u32 stage, const CompiledShader& shader,
                                  const RootLayout& root,
                                  const std::vector<ReplayState::RootArg>& args, Visit&& visit) {
    const DescriptorHeap* const heap = st.heaps[0];
    if (!shader.heap_window.present || heap == nullptr) return false;
    for (const auto& segment : shader.heap_window.segments) {
        if (segment.parameter == CompiledShader::HeapWindow::kHeapStart) {
            if (!shader.heap_window.direct_indices) return visit(u64{0}, u64{0});
            for (const u32 slot : *shader.heap_window.direct_indices) {
                if (visit(u64{slot}, u64{1})) return true;
            }
            continue;
        }
        if (!heap_window_parameter_visible(root, segment.parameter, stage) ||
            segment.parameter >= args.size() || !args[segment.parameter].set) continue;
        u32 base = 0;
        if (f.gpu_descriptor(args[segment.parameter].table, base) != heap) continue;
        const u64 first = u64{base} + segment.table_offset;
        if (segment.count != ::vitreo::graphics::kDxbcUnboundedRange) {
            if (segment.count != 0 && visit(first, u64{segment.count})) return true;
        } else if (segment.literal_offsets.empty()) {
            return visit(u64{0}, u64{0});
        } else {
            for (const u32 offset : segment.literal_offsets) {
                if (visit(first + offset, u64{1})) return true;
            }
        }
    }
    return false;
}

bool Replayer::stage_reads_misplaced_alpha(
    ReplayState& st, u32 stage, const CompiledShader& shader,
    const RootLayout& root, const std::vector<ReplayState::RootArg>& args) {
    const DescriptorHeap* heap = st.heaps[0];
    if (heap == nullptr || heap->misplaced_alpha_count.load(std::memory_order_relaxed) == 0u) {
        return false;
    }
    for (const BindingSource& source : m_binding_sources[SET_SRV]) {
        if (source.kind == BindingSource::Kind::Record && source.record != nullptr &&
            source.record->misplaces_border_alpha()) return true;
    }
    return visit_window_reach(st, stage, shader, root, args, [heap](u64 first, u64 count) {
        return count == 0u || heap->misplaces_alpha_in(first, count);
    });
}

void Replayer::note_plain_alpha(ReplayState& st, u32 stage, const CompiledShader& shader,
                                const RootLayout& root,
                                const std::vector<ReplayState::RootArg>& args) {
    // Draws in a row share most of their tables: a repeat of a recent run is
    // dropped, an older one only checked twice.
    constexpr usize kRecent = 16;
    auto& runs = translation_->plain_alpha;
    (void)visit_window_reach(st, stage, shader, root, args, [&](u64 first, u64 count) {
        const CloseTranslation::PlainAlpha run{st.heaps[0]->address, st.heaps[0]->serial, first,
                                               count};
        const usize recent = std::min(runs.size(), kRecent);
        if (std::find(runs.end() - static_cast<std::ptrdiff_t>(recent), runs.end(), run) ==
            runs.end()) {
            runs.push_back(run);
        }
        return false;
    });
}

bool Replayer::bind_stage(
    ReplayState& st, u32 stage, const CompiledShader& shader,
    std::array<const ::vitreo::graphics::BackendDescriptorTable*,
                               ::vitreo::graphics::BACKEND_MAX_DESCRIPTOR_SETS>& out,
    std::vector<u32>& push, const ClosedComputeBindingPlan* compute_bindings,
    bool reuse_draw_payloads) {
    out.fill(nullptr);
    push.assign(::vitreo::graphics::kPushBlockBytes / 4, 0u);
    if (!shader.present) return true;
    const u32 bind_point = stage == STAGE_COMPUTE ? 1u : 0u;
    const RootLayout* root = st.roots[bind_point].get();
    if (root == nullptr) return false;
    const std::array<u32, 4> slots{shader.registers.cbv_slots,
                                   shader.registers.srv_slots,
                                   shader.registers.sampler_slots,
                                   shader.registers.uav_slots};
    const std::array<::vitreo::graphics::BackendDescriptorClass, 4> classes{
        ::vitreo::graphics::BackendDescriptorClass::Buffer,
        ::vitreo::graphics::BackendDescriptorClass::Texture,
        ::vitreo::graphics::BackendDescriptorClass::Sampler,
        ::vitreo::graphics::BackendDescriptorClass::Texture};
    // Only storage is reused: every source is gathered again from the current
    // root arguments and descriptors, including writes after Close/replay.
    auto& sources = m_binding_sources;
    for (auto& source_set : sources) source_set.clear();
    const auto& args = st.args[bind_point];
    // What the sampler sources are a function of: the shader, the root
    // signature (its ranges and static samplers), each sampler table's GPU
    // handle and the sampler heap with its write generation. When the
    // stage's memo was filled from the same, its sources are not gathered
    // again (thousands of slots for an unbounded or heap-indexed table).
    u64 sampler_fast_key = 0;
    bool sampler_fast_hit = false;
    bind_stage_sampler_fast_key(st, stage, shader, root, args, slots,
                                sampler_fast_key, sampler_fast_hit);
    bool misplaced_alpha = false;
    for (;;) {
        for (u32 set = 0; set < 4; ++set) {
            if (set != SET_SAMPLER || !sampler_fast_hit) sources[set].resize(slots[set]);
        }
        if (compute_bindings != nullptr) {
            bind_stage_gather_closed_compute(*compute_bindings, args, sampler_fast_hit);
            if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
                ::vitreo::graphics::frame_profile::add(
                    ::vitreo::graphics::frame_profile::Counter::ClosedComputeBindingHits);
            }
        } else {
            bind_stage_gather_root(stage, shader, root, args, slots, sampler_fast_hit);
        }
        bind_stage_gather_reserved(st, stage, shader, root, slots, sampler_fast_hit);
        // What a (0,0,0,1) border binds as depends on the views it is read
        // with (d3d_sampler_binds_opaque_black). A memo that holds one keeps
        // only while they say the same; otherwise gather its samplers too.
        const auto* memo = sampler_fast_hit ? &rr.sampler_memo[stage] : nullptr;
        if (slots[SET_SAMPLER] == 0 || (memo != nullptr && !memo->opaque_black)) break;
        misplaced_alpha = stage_reads_misplaced_alpha(st, stage, shader, *root, args);
        if (memo == nullptr || memo->misplaced_alpha == misplaced_alpha) break;
        sampler_fast_hit = false;
        for (auto& source_set : sources) source_set.clear();
    }
    if (translation_ != nullptr && !close_translatable(st, shader, sampler_fast_hit)) {
        return false;
    }
    // A 5.1 shader reads its samplers' MipLODBias / POINT-mip state from
    // records in the CBV table (DxbcTranslationOptions::sampler_state_buffer),
    // not from the push block.
    // Twins occupy the upper half of a descriptor-table sampler argument
    // buffer (compile_shader doubles sampler_slots). Records are one per
    // real slot, indexed by that slot's binding.
    const bool dynamic_samplers = shader.table_mode &&
                                  shader.sampler_state_slot != ~0u &&
                                  slots[SET_SAMPLER] > 0u;
    // A tiled-status shader's table also holds a status twin per real
    // sampler after the border twins (CompiledShader::status_sampler_base).
    const u32 real_samplers =
        shader.tiled_status ? shader.status_sampler_count
        : dynamic_samplers  ? slots[SET_SAMPLER] / 2u
                            : slots[SET_SAMPLER];
    // Reused storage (Replayer::m_stage_scratch): no allocation per draw.
    std::vector<u32>& sampler_records = m_stage_scratch.sampler_records;
    sampler_records.clear();
    if (shader.table_mode && shader.sampler_state_slot < slots[SET_CBV] && !sampler_fast_hit) {
        sampler_records.assign(
            std::max(1u, real_samplers) * ::vitreo::graphics::kSamplerStateRecordWords,
            0u);
    }
    // Learn (ByteAddressBuffer / StructuredBuffer): one word-count per table
    // slot. 0 is a null or empty view, so a load returns 0. A root descriptor
    // has no NumElements; its size is the resource from the GPU VA.
    std::vector<u32>& srv_view_sizes = m_stage_scratch.srv_view_sizes;
    srv_view_sizes.clear();
    std::vector<u32>& uav_view_sizes = m_stage_scratch.uav_view_sizes;
    uav_view_sizes.clear();
    if (shader.table_mode && shader.srv_view_size_slot != ~0u) {
        srv_view_sizes.assign(std::max(1u, slots[SET_SRV]), 0u);
    }
    if (shader.table_mode && shader.uav_view_size_slot != ~0u) {
        uav_view_sizes.assign(std::max(1u, slots[SET_UAV]), 0u);
    }
    // D3D11.3 7.5: vector count of the constant buffer bound at each slot.
    // 0 is a null or empty view, so every element reads 0. A root CBV has
    // no SizeInBytes; its count is the resource from the GPU VA. Root
    // constants are the dwords the signature supplied.
    std::vector<u32>& cbv_limits = m_stage_scratch.cbv_limits;
    cbv_limits.clear();
    if (shader.table_mode && shader.cbv_limits) {
        cbv_limits.assign(std::max(1u, slots[SET_CBV]), 0u);
    }
    // D3D11.3 22.4.14 / 22.4.1: 1 marks a null descriptor, so GetDimensions
    // returns 0 without querying the image. Slots start null.
    std::vector<u32>& srv_null = m_stage_scratch.srv_null;
    srv_null.clear();
    std::vector<u32>& uav_null = m_stage_scratch.uav_null;
    uav_null.clear();
    if (shader.srv_null_slot != ~0u) {
        srv_null.assign(std::max(1u, slots[SET_SRV]), 1u);
    }
    if (shader.uav_null_slot != ~0u) {
        uav_null.assign(std::max(1u, slots[SET_UAV]), 1u);
    }
    // Learn (D3D12_BUFFER_SRV / D3D12_BUFFER_UAV): one packed element-bias
    // entry per table slot. 0 is a null slot or a view with no bias whose
    // format has alpha. bind_view's return is that entry for a typed view
    // and a word count for a raw or structured one; a typed shader reads
    // only its own slots.
    std::vector<u32>& srv_typed_bias = m_stage_scratch.srv_typed_bias;
    srv_typed_bias.clear();
    std::vector<u32>& uav_typed_bias = m_stage_scratch.uav_typed_bias;
    uav_typed_bias.clear();
    if (shader.srv_typed_bias_slot != ~0u) {
        srv_typed_bias.assign(
            std::max(1u, slots[SET_SRV]) * ::vitreo::graphics::kTypedBufferEntryWords, 0u);
    }
    if (shader.uav_typed_bias_slot != ~0u) {
        uav_typed_bias.assign(
            std::max(1u, slots[SET_UAV]) * ::vitreo::graphics::kTypedBufferEntryWords, 0u);
    }
    u32 point_mip_mask = 0;
    u32 nudge_mask = 0;
    // A memo hit whose records already sit in their own buffer; a fill that
    // refreshes a memo (its records go to a new buffer).
    ReplayResources::SamplerMemo* memo_records = nullptr;
    ReplayResources::SamplerMemo* memo_filled = nullptr;
    const bool reuse_compute_payloads =
        stage == STAGE_COMPUTE && !f.m_stage_capturing &&
        current_command_ != nullptr && std::holds_alternative<cmd::Dispatch>(*current_command_) &&
        switches::d3d12::d3d12_reuse_cbv_payloads.enabled();
    BindStageState s{st,
                     stage,
                     shader,
                     root,
                     args,
                     slots,
                     out,
                     push,
                     sampler_fast_hit,
                     dynamic_samplers,
                     real_samplers,
                     sampler_records,
                     srv_view_sizes,
                     uav_view_sizes,
                     cbv_limits,
                     srv_null,
                     uav_null,
                     srv_typed_bias,
                     uav_typed_bias,
                     m_typed_raw_words,
                     point_mip_mask,
                     nudge_mask,
                     memo_records,
                     memo_filled,
                     shader.table_mode && (reuse_compute_payloads || reuse_draw_payloads),
                     shader.table_mode && reuse_draw_payloads,
                     misplaced_alpha};
    for (u32 set = 0; set < 4; ++set) {
        if (slots[set] == 0) continue;
        ::vitreo::graphics::BackendDescriptorTable* t =
            table(stage, set, slots[set], classes[set]);
        if (t == nullptr) return false;
        // The table is as large as the largest shader needed: what a smaller
        // one leaves behind it is neither published nor resident. A stale
        // view of the render target there ended the pass at every draw.
        t->set_capture_reach(slots[set]);
        // The sampler table: unchanged sources keep the table and records
        // the last fill made (ReplayResources::SamplerMemo).
        ReplayResources::SamplerMemo* memo = nullptr;
        std::vector<std::pair<u8, const void*>> sampler_key;
        if (set == SET_SAMPLER && stage < rr.sampler_memo.size()) {
            memo = &rr.sampler_memo[stage];
            if (bind_stage_sampler_memo(s, set, memo, t, sampler_key)) continue;
        }
        const std::array<u32, 16> push_before = [&] {
            std::array<u32, 16> a{};
            for (u32 k = 0; k < 16 && k < push.size(); ++k) a[k] = push[k];
            return a;
        }();
        const u32 masks_before[2] = {point_mip_mask, nudge_mask};
        // One hold of the table for the run of slot writes, not a lock and
        // unlock per slot (BackendDescriptorTable::begin_update).
        t->begin_update();
        for (u32 slot = 0; slot < slots[set]; ++slot) {
            bind_stage_slot(s, set, slot, t);
        }
        t->end_update();
        t->set_sampler_features(set == SET_SAMPLER ? s.sampler_features : 0);
        if (::vitreo::graphics::frame_profile::enabled()) [[unlikely]] {
            // The slots a root argument or descriptor supplied (the
            // declared registers the signature covers), not the empty ones.
            u64 bound = 0;
            const auto& set_sources = sources[set];
            for (u32 slot = 0; slot < slots[set] && slot < set_sources.size(); ++slot) {
                if (set_sources[slot].kind != BindingSource::Kind::None) ++bound;
            }
            ::vitreo::graphics::frame_profile::add(
                set == SET_SAMPLER
                    ? ::vitreo::graphics::frame_profile::Counter::SamplerSlotsLowered
                    : ::vitreo::graphics::frame_profile::Counter::ViewSlotsLowered,
                bound);
        }
        if (memo != nullptr) {
            memo->valid = true;
            memo->shader = &shader;
            memo->table = t;
            memo->sources = std::move(sampler_key);
            memo->records = sampler_records;
            memo->bias_mask = 0;
            for (u32 k = 0; k < 16 && k < push.size(); ++k) {
                memo->bias[k] = push[k];
                if (push[k] != push_before[k]) memo->bias_mask |= 1u << k;
            }
            memo->point_mip_mask = point_mip_mask & ~masks_before[0];
            memo->nudge_mask = nudge_mask & ~masks_before[1];
            memo->fast_key = sampler_fast_key;
            memo->opaque_black = s.opaque_black;
            memo->misplaced_alpha = misplaced_alpha;
            memo_filled = memo;
        }
        out[set] = t;
    }
    if (translation_ != nullptr && !misplaced_alpha && slots[SET_SAMPLER] != 0 &&
        (stage < rr.sampler_memo.size() ? rr.sampler_memo[stage].opaque_black : s.opaque_black)) {
        note_plain_alpha(st, stage, shader, *root, args);
    }
    if (!bind_stage_sampler_records(s)) return false;
    if (!bind_stage_view_sizes(s)) return false;
    if (reach_ != nullptr) reach_sources(stage, shader);
    if (shader.heap_window.present) {
        if (!bind_stage_heap_window(s, compute_bindings)) return false;
    }
    if (shader.tiled_status) {
        if (!bind_stage_tiled_sources(stage, shader, slots)) return false;
    }
    push[::vitreo::graphics::kPointMipMaskOffset / 4] = point_mip_mask;
    push[::vitreo::graphics::kPointMipNudgeMaskOffset / 4] = nudge_mask;
    return true;
}

bool Replayer::bind_tiled_status(u32 stage, const CompiledShader& shader,
                                 const TiledStatusSources& in) {
    using Dim = ::vitreo::graphics::BackendTextureViewDimension;
    ::vitreo::graphics::BackendDescriptorTable* srv_table = rr.tables[stage][SET_SRV].get();
    ::vitreo::graphics::BackendDescriptorTable* sampler_table =
        rr.tables[stage][SET_SAMPLER].get();
    ::vitreo::graphics::BackendDescriptorTable* cbv = rr.tables[stage][SET_CBV].get();
    // Residency companions, in the declared shape of each texture slot
    // (D3D10_SB_RESOURCE_DIMENSION: 2/3 1D/2D, 4 2DMS, 5 3D, 6 cube,
    // 7/8 1D/2D array, 9 2DMS array, 10 cube array; a Texture1D is the 2D
    // row the translator reads).
    const auto bind_companion = [&](u32 slot, const Descriptor* d, bool uav,
                                    u8 declared) {
        if (srv_table == nullptr || slot >= srv_table->slot_count()) return;
        if (declared == 0u || declared == 1u || declared > 10u) {
            srv_table->clear_slot(slot);
            return;
        }
        bool bound = false;
        if (declared == 5u) {
            // Volumes are never tiled (tiled resources tier 3).
            bound = srv_table->set_residency_texture_3d(slot);
        } else {
            const Dim dimension =
                declared == 4u ? Dim::Texture2DMS
                : declared == 9u ? Dim::Texture2DMSArray
                : declared == 6u ? (uav ? Dim::Texture2DArray : Dim::TextureCube)
                : declared == 10u ? (uav ? Dim::Texture2DArray : Dim::TextureCubeArray)
                : declared == 7u || declared == 8u ? Dim::Texture2DArray
                                                   : Dim::Texture2D;
            const bool ms = dimension == Dim::Texture2DMS ||
                            dimension == Dim::Texture2DMSArray;
            Resource* r = d != nullptr ? resource(d->resource, d->resource_serial)
                                       : nullptr;
            const ::vitreo::graphics::BackendTexture2D* texture =
                r != nullptr && r->reserved && r->texture ? r->texture.get() : nullptr;
            ::vitreo::graphics::BackendTextureViewDesc view{};
            view.dimension = dimension;
            unsigned samples = ms ? 4u : 1u;
            if (texture != nullptr) {
                view.most_detailed_mip = d->most_detailed_mip;
                view.mip_levels = uav ? 1u : d->mip_levels;
                view.first_array_slice = d->first_slice;
                view.array_size = d->array_size;
                samples = std::max(1u, texture->desc().sample_count);
            }
            bound = srv_table->set_residency_texture(slot, texture, view, samples);
        }
        if (!bound) {
            unimplemented("ExecuteCommandLists",
                          "a residency companion the backend cannot bind");
            srv_table->clear_slot(slot);
        }
    };
    for (u32 k = 0; k < in.srv.size(); ++k) {
        bind_companion(shader.srv_companion_base + k, in.srv[k], false,
                       k < shader.srv_slot_dimension.size()
                           ? shader.srv_slot_dimension[k]
                           : 0u);
    }
    for (u32 k = 0; k < in.uav.size(); ++k) {
        bind_companion(shader.uav_companion_base + k, in.uav[k], true,
                       k < shader.uav_slot_dimension.size()
                           ? shader.uav_slot_dimension[k]
                           : 0u);
    }
    // Status twins: s#'s filter and addressing with no comparison and no
    // min/max reduction (the plain filter weighs the same texels), and an
    // opaque white border, which reads as mapped.
    for (u32 k = 0; k < in.samplers.size(); ++k) {
        const u32 slot = shader.status_sampler_base + k;
        if (sampler_table == nullptr || slot >= sampler_table->slot_count()) break;
        if (in.samplers[k] == nullptr) {
            sampler_table->clear_slot(slot);
            continue;
        }
        D3DSamplerFields fields = sampler_fields(*in.samplers[k]);
        fields.filter &= ~(D3D12_FILTER_REDUCTION_TYPE_MASK
                           << D3D12_FILTER_REDUCTION_TYPE_SHIFT);
        ::vitreo::graphics::BackendSamplerDesc twin{};
        d3d_backend_sampler(fields, twin, nullptr);
        twin.comparison_enabled = false;
        twin.border_color = 0xffffffffu;
        (void)sampler_table->set_sampler(slot, twin);
    }
    // Buffer residency records (graphics::kTiledResidency*): header word k
    // is slot k's record offset, 0 for a view of a resource that is not
    // tiled.
    const auto records = [&](const std::vector<const Descriptor*>& views,
                             const std::vector<u64>& vas) {
        std::vector<u32> words(std::max<usize>(views.size(),
                                                ::vitreo::graphics::kTiledResidencyMinWords),
                               0u);
        for (u32 k = 0; k < views.size(); ++k) {
            const std::vector<u32>* bits = nullptr;
            u64 tiles = 0;
            u64 start = 0;
            u64 units = 0;
            u32 unit_bytes = 1;
            if (const Descriptor* d = views[k]; d != nullptr) {
                const u32 offset = append_buffer_residency(*d, words);
                words[k] = offset;
                continue;
            } else if (k < vas.size() && vas[k] != 0) {
                // A root SRV / UAV: raw or structured bytes from the VA to
                // the end of the resource.
                const ReservedVa* span = f.reserved_span(vas[k]);
                if (span == nullptr || !span->resident) continue;
                start = vas[k] - span->va;
                if (start >= span->resource_bytes) continue;
                units = span->resource_bytes - start;
                tiles = span->bytes / ::vitreo::graphics::BACKEND_TILE_BYTES;
                bits = span->resident.get();
            } else {
                continue;
            }
            if (units > 0xFFFFFFFFull || tiles > 0xFFFFFFFFull) {
                unimplemented("ExecuteCommandLists",
                              "tiled status of a buffer view past 4 GiB");
                continue;
            }
            words[k] = static_cast<u32>(words.size());
            words.push_back(static_cast<u32>(tiles));
            words.push_back(static_cast<u32>(start / ::vitreo::graphics::BACKEND_TILE_BYTES));
            words.push_back(static_cast<u32>(start % ::vitreo::graphics::BACKEND_TILE_BYTES));
            words.push_back(static_cast<u32>(units));
            words.push_back(unit_bytes);
            const usize count = (static_cast<usize>(tiles) + 31u) / 32u;
            for (usize w = 0; w < count; ++w) {
                words.push_back(bits != nullptr && w < bits->size() ? (*bits)[w] : 0u);
            }
        }
        return words;
    };
    const auto bind_records = [&](const std::vector<u32>& words, u32 slot) {
        if (slot == ~0u || cbv == nullptr || slot >= cbv->slot_count()) return true;
        ::vitreo::graphics::BackendBuffer* buffer = nullptr;
        u64 offset = 0;
        if (!upload(words.data(), words.size() * sizeof(u32), buffer, offset, nullptr,
                    ::vitreo::graphics::frame_profile::Counter::DispatchUploadTiledResidencyBytes)) {
            return false;
        }
        return cbv->set_buffer(slot, buffer, offset);
    };
    return bind_records(records(in.srv, in.srv_va), shader.srv_residency_slot) &&
           bind_records(records(in.uav, in.uav_va), shader.uav_residency_slot);
}

void CloseTranslation::Window::add_range(std::vector<HeapWindowRange>& ranges, u32 begin,
                                         u32 end) {
    if (begin >= end) return;
    if (!ranges.empty() && begin <= ranges.back().end && end >= ranges.back().begin) {
        ranges.back().begin = std::min(ranges.back().begin, begin);
        ranges.back().end = std::max(ranges.back().end, end);
        return;
    }
    // It may span far more slots than were written.
    ranges.push_back({begin, end, 0xfu, true});
}

void CloseTranslation::Window::order_ranges(std::vector<HeapWindowRange>& ranges) {
    const auto noted = std::exchange(ranges, {});
    auto ordered = noted;
    std::sort(ordered.begin(), ordered.end(),
              [](const HeapWindowRange& a, const HeapWindowRange& b) { return a.begin < b.begin; });
    for (const HeapWindowRange& range : ordered) add_range(ranges, range.begin, range.end);
}

void CloseTranslation::Window::order_reach() {
    order_ranges(reach);
    order_ranges(array_reach);
    std::sort(textured.begin(), textured.end());
    textured.erase(std::unique(textured.begin(), textured.end()), textured.end());
}

bool Replayer::sync_close_window(DescriptorHeap& heap, const CloseTranslation::Window& use) {
    // The thread that translated a list has resolved its views. The one that
    // submits it sees so here, without waiting for those resolving others'.
    DescriptorHeap::WindowShape shape;
    {
        std::lock_guard hold(heap.window_shape_mutex);
        shape = heap.window_shape;
    }
    if (shape.table != nullptr && shape.table == use.table && shape.regions.hold(use.regions) &&
        heap.window->rt_generation == f.m_rt_generation && heap.settled(use.reach)) {
        return true;
    }
    std::lock_guard<std::mutex> hold(heap.window_replay_mutex);
    HeapWindowMirror* window =
        sync_heap_window(&heap, use.regions, false, ~0u, use.reach, nullptr,
                         ::vitreo::graphics::frame_profile::Counter::Count);
    heap.note_window_shape(window);
    return window != nullptr && window->table.get() == use.table;
}

bool Replayer::close_translatable(const ReplayState& st, const CompiledShader& shader,
                                  bool sampler_fast_hit) {
    const auto refuse = [this](const char* reason) {
        translation_->refusal = reason;
        if (t_parallel_replay_abort != nullptr) *t_parallel_replay_abort = true;
        return false;
    };
    // Tiled residency words are read from the records per draw.
    if (shader.heap_window.present && shader.heap_window.residency_slot != ~0u) {
        return refuse("close-fallback:tiled-residency");
    }
    // Learn (Root Signature Version 1.0 / DESCRIPTORS_VOLATILE): a record a
    // table names may change until the list is executed. The records bound
    // slot by slot are copies (copied_record), compared when the list is
    // submitted. What a view stands for must not change without a write to
    // its record: a tiled resource's residency and the structure at an
    // address do.
    for (const u32 set : {SET_CBV, SET_SRV, SET_UAV}) {
        for (const BindingSource& source : m_binding_sources[set]) {
            if (source.kind != BindingSource::Kind::Record) continue;
            if (shader.tiled_status) return refuse("close-fallback:tiled-residency");
            if (set == SET_SRV && source.record->type == DescriptorType::Srv &&
                source.record->dimension ==
                    D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
                return refuse("close-fallback:acceleration-structure");
            }
        }
    }
    // Sampler records may be copied: ExecuteCommandLists replays the list
    // instead when their heap was written since the translation began.
    const auto snapshotted = [this](const DescriptorHeap* heap) {
        return std::any_of(translation_->sampler_heaps.begin(), translation_->sampler_heaps.end(),
                           [heap](const auto& s) { return s.object == heap; });
    };
    if (sampler_fast_hit) {
        return st.heaps[1] == nullptr || snapshotted(st.heaps[1]) ||
               refuse("close-fallback:sampler-heap");
    }
    for (const BindingSource& source : m_binding_sources[SET_SAMPLER]) {
        if (source.kind != BindingSource::Kind::Record) continue;
        const bool inside = std::any_of(
            translation_->sampler_heaps.begin(), translation_->sampler_heaps.end(),
            [&](const auto& s) {
                const auto& records = s.object->records;
                return source.record >= records.data() &&
                       source.record < records.data() + records.size();
            });
        if (!inside) return refuse("close-fallback:sampler-heap");
    }
    return true;
}

bool Replayer::note_close_window(const DescriptorHeap& heap,
                                 ::vitreo::graphics::BackendDescriptorTable* table,
                                 ::vitreo::graphics::BackendBuffer* side,
                                 const HeapWindowRegions& regions, u32 suffix_begin) {
    auto& windows = translation_->windows;
    auto found = std::find_if(windows.begin(), windows.end(), [&](const auto& w) {
        return w.heap == heap.address && w.serial == heap.serial;
    });
    if (found == windows.end()) {
        windows.push_back({heap.address, heap.serial, table, side, regions});
        found = std::prev(windows.end());
    }
    for (const HeapWindowRange& range : m_window_ranges) found->add_reach(range.begin, range.end);
    found->add_reach(suffix_begin, static_cast<u32>(heap.records.size()));
    for (const HeapWindowRange& range : m_window_array_ranges) {
        found->add_array_reach(range.begin, range.end);
    }
    // A region added since: the earlier operations bind the retired table,
    // which no later sync writes.
    if (found->table != table) {
        translation_->refusal = "close-fallback:window-regions";
        if (t_parallel_replay_abort != nullptr) *t_parallel_replay_abort = true;
        return false;
    }
    found->regions.add(regions);
    return true;
}

}  // namespace vitreo::winapi::d3d12
