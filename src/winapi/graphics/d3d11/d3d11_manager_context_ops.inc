// SPDX-License-Identifier: LGPL-2.1-only
// @file d3d11_manager_context_ops.inc
// @brief D3D11Manager class body, part 14 of 17: context operations (the
//   device/context extension methods and the context method families, Map,
//   tiled resources, context state, deferred contexts, resource facets,
//   queries).
//
// A fragment of the D3D11Manager definition in d3d11.hpp, which
// includes it inside the class, in this order; not a standalone header.

    /// Device and context methods beyond the core surface
    /// (d3d11_device_ext.cpp). Return false for a slot they do not serve.
    /// The texture halves of Map/Unmap, shared by the context and by
    /// IDXGISurface::Map/Unmap.
    /// @p want_pointer false: ID3D11DeviceContext::Map with a NULL
    /// pMappedResource, legal only on a DEFAULT texture with CPU access
    /// (map on default; the texture is then read and written through
    /// ID3D11Device3::ReadFromSubresource / WriteToSubresource).
    [[nodiscard]] u32 map_texture(GuestAddr resource, u32 subresource,
                                  u32 map_type, u32 map_flags,
                                  GuestAddr context_owner, GuestAddr& data_out,
                                  u32& row_pitch_out, u32& depth_pitch_out,
                                  bool want_pointer = true);
    void unmap_texture(GuestAddr resource, u32 subresource);

    using MappedImageLayout = D3D11MappedImageLayout;
    [[nodiscard]] MappedImageLayout mapped_image_layout(const Texture2D& texture,
                                                        u32 subresource) const;
    /// The subresource's shadow bytes into (store) or out of (load) a
    /// mapping image of @p layout.
    void store_mapped_image(const Texture2D& texture, u32 subresource,
                            const MappedImageLayout& layout, u8* image) const;
    void load_mapped_image(Texture2D& texture, u32 subresource,
                           const MappedImageLayout& layout, const u8* image);
    /// Map on default: the GPU texture's subresource into the shadow, after
    /// every command recorded before (read), and the shadow into the GPU
    /// texture, in order with them (write).
    [[nodiscard]] bool read_default_subresource(Texture2D& texture,
                                                u32 subresource);
    [[nodiscard]] bool write_default_subresource(Texture2D& texture,
                                                 u32 subresource);
    /// ID3D11Device3::WriteToSubresource (@p write) / ReadFromSubresource.
    void transfer_mapped_subresource(Marshaler& m, bool write);
    [[nodiscard]] u32 map_buffer(GuestAddr resource, u32 subresource,
                                 u32 map_type, u32 map_flags,
                                 GuestAddr context_owner, GuestAddr& data,
                                 u32& pitch);
    // The steps of map_buffer after validation and the GPU wait
    // (d3d11_map_buffer.cpp). map_buffer_ring and map_buffer_publish_mapping
    // return map_buffer's HRESULT; map_buffer_place_mapping returns false
    // where map_buffer returns E_OUTOFMEMORY.
    [[nodiscard]] u32 map_buffer_ring(Buffer* buffer, GuestAddr resource,
                                      u32 map_type, bool map_waits_for_gpu,
                                      bool gpu_synchronized, GuestAddr& data,
                                      u32& pitch);
    [[nodiscard]] bool map_buffer_place_mapping(Buffer* buffer,
                                                GuestAddr resource);
    [[nodiscard]] u32 map_buffer_publish_mapping(
        Buffer* buffer, GuestAddr resource, u32 map_type,
        bool map_waits_for_gpu, bool gpu_synchronized, bool allocated_mapping,
        GuestAddr& data, u32& pitch);
    void unmap_buffer(GuestAddr resource, u32 subresource);
    [[nodiscard]] bool device_ext_method(Marshaler& m, usize slot,
                                         GuestAddr self);
    /// device_ext_method's per-slot bodies (46, 53, 57-59, 60):
    /// d3d11_device_ext.cpp.
    void device_create_rasterizer_state1(Marshaler& m, GuestAddr self);
    void device_check_multisample_quality_levels1(Marshaler& m,
                                                  GuestAddr self);
    void device_create_view1(Marshaler& m, usize slot);
    void device_create_query1(Marshaler& m);
    // ID3D11Device vtable slots by area; impl_DeviceMethod
    // (d3d11_device_methods.cpp) forwards to these once the device is found.
    /// CreateQuery / CreatePredicate (24, 25): d3d11_device_methods.cpp.
    [[gnu::always_inline]] void device_create_query(Marshaler& m, usize slot,
                                                    GuestAddr self);
    /// ID3D11Device5::CreateFence (68): d3d11_device_methods.cpp.
    void device_create_fence(Marshaler& m, GuestAddr self);
    /// CreateBuffer, CreateTexture1D/2D/3D (3-6): d3d11_device_resources.cpp.
    void device_resource_method(Marshaler& m, usize slot, GuestAddr self,
                                Device* device);
    /// device_resource_method's per-slot bodies (3, 4, 5, 6).
    void device_create_buffer(Marshaler& m, GuestAddr self, Device* device);
    void device_create_texture_1d(Marshaler& m, GuestAddr self,
                                  Device* device);
    void device_create_texture_2d(Marshaler& m, GuestAddr self,
                                  Device* device);
    void device_create_texture_3d(Marshaler& m, GuestAddr self,
                                  Device* device);
    /// CreateShaderResourceView (7): d3d11_device_srv.cpp.
    void device_srv_method(Marshaler& m, usize slot, GuestAddr self,
                           Device* device);
    /// device_srv_method's steps (d3d11_device_srv.cpp).
    struct SrvTextureView;
    void device_srv_reject(Marshaler& m, GuestAddr resource,
                           GuestAddr desc_address, const char* why);
    void log_srv_buffer_bind_reject(Marshaler& m, GuestAddr resource,
                                    GuestAddr desc_address,
                                    const Buffer& buffer, u32 stride);
    void device_create_buffer_srv(Marshaler& m, GuestAddr resource,
                                  GuestAddr desc_address, GuestAddr view_out,
                                  GuestAddr device_owner,
                                  const d3d11::FormatCapsContext& caps,
                                  Buffer* buffer);
    [[nodiscard]] bool read_srv_texture_desc(Marshaler& m, GuestAddr resource,
                                             GuestAddr desc_address,
                                             const Texture2D& texture,
                                             SrvTextureView& v);
    void device_create_texture_srv(Marshaler& m, GuestAddr resource,
                                   GuestAddr desc_address, GuestAddr view_out,
                                   const d3d11::FormatCapsContext& caps,
                                   Texture2D* texture);
    /// CreateUnorderedAccessView (8): d3d11_device_uav.cpp.
    void device_uav_method(Marshaler& m, usize slot, GuestAddr self,
                           Device* device);
    /// device_uav_method's buffer and texture views.
    void device_create_buffer_uav(Marshaler& m, GuestAddr resource,
                                  GuestAddr desc_address, GuestAddr view_out,
                                  GuestAddr device_owner,
                                  const d3d11::FormatCapsContext& caps,
                                  Buffer* buffer);
    void device_create_texture_uav(Marshaler& m, GuestAddr resource,
                                   GuestAddr desc_address, GuestAddr view_out,
                                   GuestAddr device_owner,
                                   const d3d11::FormatCapsContext& caps);
    /// impl_DxgiDeviceMethod's OfferResources[1] (14, 18),
    /// ReclaimResources[1] (15, 19), EnqueueSetEvent (16), CreateSurface (8)
    /// and QueryResourceResidency (9): d3d11_dxgi_device_methods.cpp.
    void dxgi_device_offer_resources(Marshaler& m, usize slot);
    void dxgi_device_reclaim_resources(Marshaler& m);
    void dxgi_device_enqueue_set_event(Marshaler& m);
    void dxgi_device_create_surface(Marshaler& m, GuestAddr self);
    void dxgi_device_query_resource_residency(Marshaler& m);
    /// CreateRenderTargetView, CreateDepthStencilView (9, 10):
    /// d3d11_device_rtv_dsv.cpp.
    void device_rtv_dsv_method(Marshaler& m, usize slot, GuestAddr self,
                               Device* device);
    /// The view a texture RTV desc selects: the inferred defaults, then
    /// what the desc names (d3d11_device_rtv_dsv.cpp).
    struct RtvTextureViewSelection {
        u32 format = 0;
        u32 view_dimension = 0;
        u32 selected_mip = 0;
        u32 first_array_slice = 0;
        u32 array_size = 1;
        bool multisampled = false;
        bool volume = false;
        bool linear = false;
    };
    void device_create_render_target_view(Marshaler& m, GuestAddr self,
                                          Device* device);
    void device_create_buffer_render_target_view(
        Marshaler& m, Buffer* buffer, GuestAddr resource,
        GuestAddr desc_address, GuestAddr view_out, GuestAddr device_owner,
        const d3d11::FormatCapsContext& caps);
    static void rtv_reject_diag(const char* reason, u32 detail,
                                GuestAddr resource, const Texture2D* texture,
                                bool volume, u32 view_dimension);
    [[nodiscard]] bool read_render_target_view_desc(
        Marshaler& m, const Texture2D* texture, GuestAddr resource,
        GuestAddr desc_address, RtvTextureViewSelection& view);
    void device_create_depth_stencil_view(Marshaler& m, GuestAddr self,
                                          Device* device);
    /// CheckFormatSupport, CheckMultisampleQualityLevels, CheckFeatureSupport
    /// (29, 30, 33): d3d11_device_caps.cpp.
    void device_caps_method(Marshaler& m, usize slot, Device* device);
    /// device_caps_method's steps, one per slot (d3d11_device_caps.cpp).
    void caps_check_format_support(Marshaler& m, Device* device);
    void caps_check_multisample_quality_levels(Marshaler& m, Device* device);
    void caps_check_feature_support(Marshaler& m, Device* device);
    /// CheckFeatureSupport FORMAT_SUPPORT / FORMAT_SUPPORT2 (features 2, 3).
    void caps_feature_format_support(Marshaler& m, Device* device,
                                     u32 feature, GuestAddr data);
    /// CheckFeatureSupport answers written into the zeroed payload.
    void caps_fill_feature_payload(Device* device, u32 feature,
                                   std::array<u8, 64>& payload);
    void caps_fill_d3d11_options(Device* device, std::array<u8, 64>& payload);
    void caps_fill_d3d11_options2(Device* device,
                                  std::array<u8, 64>& payload);
    void caps_fill_gpu_virtual_address(std::array<u8, 64>& payload);
    /// CreateInputLayout, Create*Shader, CreateClassLinkage (11-19):
    /// d3d11_device_shaders.cpp.
    void device_shader_method(Marshaler& m, usize slot, GuestAddr self);
    /// The slot 11, 12, 15 and 18 bodies of device_shader_method:
    /// CreateInputLayout, CreateVertexShader, CreatePixelShader and
    /// CreateComputeShader (d3d11_device_shaders.cpp).
    void device_create_input_layout(Marshaler& m, GuestAddr self);
    void device_create_vertex_shader(Marshaler& m, GuestAddr self);
    void device_create_pixel_shader(Marshaler& m, GuestAddr self);
    void device_create_compute_shader(Marshaler& m, GuestAddr self);
    /// CreateBlendState / DepthStencilState / RasterizerState(2) /
    /// SamplerState (20-23, 56): d3d11_device_states.cpp.
    void device_state_method(Marshaler& m, usize slot, GuestAddr self,
                             Device* device);
    [[nodiscard]] bool context_ext_method(Marshaler& m, usize slot,
                                          GuestAddr self);
    /// impl_ContextMethod's arms by family (d3d11_context_<family>.cpp);
    /// impl_ContextMethod routes exactly the slots each one's switch lists.
    void context_constant_buffer_method(Marshaler& m, usize slot,
                                        GuestAddr self);
    /// context_constant_buffer_method's arms (d3d11_context_constant_buffers.cpp),
    /// one per slot family, each with internal linkage and one call site.
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_set_constant_buffers1(Marshaler& m, usize slot, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_get_constant_buffers1(Marshaler& m, usize slot, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_set_constant_buffers_vs_gs_hs_ds(Marshaler& m, usize slot,
                                                  GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_ps_set_constant_buffers(Marshaler& m, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_cs_set_constant_buffers(Marshaler& m, GuestAddr self);
    void context_shader_stage_method(Marshaler& m, usize slot, GuestAddr self);
    /// context_shader_stage_method's arms (d3d11_context_shader_stages.cpp).
    /// Each has internal linkage and one call site.
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_ps_set_shader_resources(Marshaler& m, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_ps_set_samplers(Marshaler& m, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_stage_set_shader_resources(Marshaler& m, usize slot,
                                            GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_stage_set_samplers(Marshaler& m, usize slot, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_cs_set_shader_resources(Marshaler& m, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_cs_set_unordered_access_views(Marshaler& m, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_cs_set_samplers(Marshaler& m, GuestAddr self);
    void context_fixed_stage_method(Marshaler& m, usize slot, GuestAddr self);
    void context_draw_method(Marshaler& m, usize slot, GuestAddr self);
    void context_copy_method(Marshaler& m, usize slot);
    /// context_copy_method's arms (d3d11_context_copy.cpp), one per slot
    /// family. Each has internal linkage and one call site, so the
    /// optimizer folds them back into context_copy_method.
    /// CopyRegionArgs carries CopySubresourceRegion's arguments.
    struct CopyRegionArgs;
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_copy_subresource_region(Marshaler& m, usize slot);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_copy_region_buffers(Marshaler& m, const CopyRegionArgs& a,
                                     Buffer* dst_buf, Buffer* src_buf);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_copy_region_textures(Marshaler& m, const CopyRegionArgs& a,
                                      Texture2D* dst_tex, Texture2D* src_tex);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_copy_resource(Marshaler& m);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_copy_structure_count(Marshaler& m);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_resolve_subresource(Marshaler& m);
    void context_cpu_access_method(Marshaler& m, usize slot, GuestAddr self);
    /// context_cpu_access_method's arms (d3d11_context_cpu_access.cpp). Each
    /// has internal linkage and one call site, so the optimizer folds them
    /// back into the dispatcher; each sets the call's return value.
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void cpu_access_update_subresource(Marshaler& m, usize slot);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void cpu_access_update_buffer(Marshaler& m, usize slot, Buffer* buffer,
                                  GuestAddr resource, u32 subresource,
                                  GuestAddr box, GuestAddr data);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void cpu_access_update_texture(Marshaler& m, Texture2D* texture,
                                   GuestAddr resource, u32 subresource,
                                   GuestAddr box, GuestAddr data,
                                   u32 row_pitch);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void cpu_access_map(Marshaler& m, GuestAddr self);
    void context_clear_method(Marshaler& m, usize slot);
    void context_getter_method(Marshaler& m, usize slot, GuestAddr self);
    /// context_getter_method's slot arms (d3d11_context_getters.cpp). Each
    /// has internal linkage and one call site.
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_om_get_blend_state(Marshaler& m, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_get_bound_objects(Marshaler& m, usize slot, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_om_get_render_targets_and_uavs(Marshaler& m,
                                                const BoundOutputs& outputs);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_ia_get_vertex_buffers(Marshaler& m, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_rs_get_rects(Marshaler& m, usize slot, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_om_get_render_targets(Marshaler& m,
                                       const BoundOutputs& outputs);
    /// OMGetRenderTargets (slot 89) and
    /// OMGetRenderTargetsAndUnorderedAccessViews (slot 90) with @p outputs
    /// bound.
    void get_bound_outputs(Marshaler& m, usize slot,
                           const BoundOutputs& outputs);
    /// impl_ContextMethod's own pieces (d3d11_context.cpp): the UAV write
    /// note it holds across the call, the D3D10 gate's refusal, and the
    /// slots it serves itself. Each has internal linkage and one call site;
    /// the ones on the common path are folded back into impl_ContextMethod.
    struct ContextUavWriteNote;
    __attribute__((internal_linkage))
    void context_d3d10_gated_method(Marshaler& m, usize slot, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_get_device(Marshaler& m, Device* device);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_query_end(Marshaler& m, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_get_data(Marshaler& m, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_fence_method(Marshaler& m, usize slot);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_flush(Marshaler& m);
    __attribute__((internal_linkage))
    void context_finish_command_list(Marshaler& m);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_set_predication(Marshaler& m, GuestAddr self);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void context_get_predication(Marshaler& m, GuestAddr self);
    __attribute__((internal_linkage))
    void context_set_resource_min_lod(Marshaler& m);
    __attribute__((internal_linkage))
    void context_get_resource_min_lod(Marshaler& m);

    // -- Tiled resources (d3d11_tiled.cpp) ---------------------------------
    /// D3D11_TILED_RESOURCES_TIER at @p feature_level: TIER_1 where the
    /// backend has tiled resources and the level is 11_0 or above (Learn,
    /// "Tier 1": "feature level 11.0 minimum"; measured WARP: 0 at 10_1).
    [[nodiscard]] u32 tiled_resources_tier(u32 feature_level) const;
    /// The tiles of a new tiled buffer / texture (null: cannot be laid out).
    [[nodiscard]] std::unique_ptr<TiledState> tiled_buffer_state(
        u32 byte_width) const;
    [[nodiscard]] std::unique_ptr<TiledState> tiled_texture_state(
        const Texture2DDesc& desc, ::vitreo::graphics::BackendTexture2D* backend);
    /// ID3D11Device2::GetResourceTiling (device slot 52).
    void get_resource_tiling(Marshaler& m);
    /// ID3D11DeviceContext2 slots 134-139 on an immediate context (or a
    /// command list's replay).
    [[nodiscard]] u32 update_tile_mappings(Marshaler& m);
    [[nodiscard]] u32 copy_tile_mappings(Marshaler& m);
    void copy_tiles(Marshaler& m);
    void update_tiles(Marshaler& m);
    [[nodiscard]] u32 resize_tile_pool(Marshaler& m);
    void tiled_resource_barrier(Marshaler& m);
    /// A UINT64 argument starting at argument @p index (two stack slots on
    /// x86), and the index of the argument after it.
    [[nodiscard]] u64 arg_u64(Marshaler& m, usize index) const;
    [[nodiscard]] usize after_u64(usize index) const {
        return m_is_64bit ? index + 1 : index + 2;
    }
    void create_blend_state1(Marshaler& m, GuestAddr self);
    void create_device_context_state(Marshaler& m, GuestAddr self);
    void swap_device_context_state(Marshaler& m, GuestAddr self);
    [[nodiscard]] u32 release_device_context_state(GuestAddr address);
    /// Release every object a (detached) ContextState holds.
    void release_bindings(ContextState&& state);

    // -- Deferred contexts and command lists (d3d11_deferred.cpp) ----------
    /// ID3D11Device::CreateDeferredContext (and 1/2/3, same arguments).
    void create_deferred_context(Marshaler& m, GuestAddr self);
    /// The deferred context @p interface_address is, or whose annotation
    /// facet it is; 0 when it is neither.
    [[nodiscard]] GuestAddr deferred_context_of(
        GuestAddr interface_address) const;
    [[nodiscard]] bool is_deferred_context(GuestAddr context) const {
        return m_deferred_contexts.contains(context);
    }
    [[nodiscard]] u32 deferred_add_ref(GuestAddr context);
    [[nodiscard]] u32 deferred_release(GuestAddr context);
    [[nodiscard]] u32 deferred_query_interface(Marshaler& m,
                                               GuestAddr context);
    /// Every ID3D11DeviceContext call on a deferred context comes here first.
    /// True when the call was fully handled (recorded, refused, or answered);
    /// false lets impl_ContextMethod run it against the deferred context's
    /// own state as well -- the state setters, whose getters must see them.
    [[nodiscard]] bool deferred_context_method(Marshaler& m, usize slot,
                                               GuestAddr self);
    /// ID3D11DeviceContext::ExecuteCommandList on an immediate context.
    void execute_command_list(GuestAddr context, GuestAddr list,
                              bool restore_state);
    /// ID3D11DeviceContext::FinishCommandList on a deferred context.
    [[nodiscard]] u32 finish_command_list(Marshaler& m, GuestAddr self);
    /// DIAGNOSTIC (d3d11_capture.hpp): copy a finished recording into an
    /// open capture window.
    void capture_finished_list(GuestAddr self, GuestAddr address,
                               u32 restore_state,
                               const DeferredRecording& recording);
    /// Dispatch @p call on @p context through a synthetic guest call frame
    /// at @p frame; returns what the method returned.
    u64 replay_call(GuestAddr context, const RecordedCall& call,
                    GuestAddr frame);
    /// replay_call on @p cpu, set up once for this bitness
    /// (init_long_mode / init_protected_mode) and reused across calls: only
    /// the argument registers, the stack pointer and the result change.
    u64 replay_call_with(::vitreo::cpu::CpuState& cpu, GuestAddr context,
                         const RecordedCall& call, GuestAddr frame);
    void replay_mapped_upload(GuestAddr context, const RecordedCall& upload,
                              GuestAddr frame);
    /// One recorded call replayed on @p context (an upload, a marker, or a
    /// method through replay_call).
    void replay_recorded(GuestAddr context, const RecordedCall& call,
                         GuestAddr frame);

    // -- Deferred translation -----------------------------------------------
    /// What a recorded call needs of the runs (DeferredRecording::Run).
    enum class RecordedCallKind : u8 {
        /// A state setter: it runs on the deferred context's own bindings
        /// as well, which translated draws and snapshots capture.
        Setter,
        /// Reads no binding when replayed.
        Independent,
        /// Reads the executing context's bindings when replayed.
        Dependent,
        /// A draw translate_deferred_draw translated.
        Translated,
    };
    /// Assign the call just appended to @p recording to a run.
    void note_recorded_call(DeferredRecording& recording, GuestAddr context,
                            RecordedCallKind kind);
    /// Translate the draw @p call (slot 12, 13, 20, 21, 39 or 40) of the
    /// deferred context @p self at record time, into its recording's
    /// relocated capture. False -- nothing captured -- when the draw is not
    /// eligible or its translation failed; the call is then replayed.
    [[nodiscard]] bool translate_deferred_draw(DeferredContext& context,
                                               GuestAddr self,
                                               const RecordedCall& call);
    /// Why the deferred context's draw cannot be translated as it stands
    /// (its bindings), or null: the checks that need no translation.
    [[nodiscard]] const char* deferred_draw_state_ineligible(
        const ContextState& state, bool indexed) const;
    /// Why @p recording cannot be spliced into @p context now, or null.
    [[nodiscard]] const char* translated_execute_refusal(
        GuestAddr context, const DeferredRecording& recording,
        const ContextState& outer) const;
    /// Make @p context's bindings @p bindings, holding them (a Replay run's
    /// Entry::Snapshot).
    void apply_entry_bindings(GuestAddr context,
                              const ContextBindings& bindings);
public:
    /// VITREO_D3D11_DEFERRED_TRANSLATE (default on; 0 is the A/B arm that
    /// records and replays as before) and a backend that relocates.
    [[nodiscard]] bool deferred_translate_enabled() const noexcept;
    /// Tests only: what the command list @p list translated -- its
    /// translated draws, its runs, and whether an execute spliced it.
    struct TranslatedListForTest {
        u32 draws{0};
        u32 runs{0};
        bool spliced{false};
    };
    [[nodiscard]] TranslatedListForTest translated_list_for_test(
        GuestAddr list) const;
    // ---- The immediate context's CS worker (d3d11_cs_thread.cpp). The guest's immediate-context calls
    // arrive at context_entry: a recordable call (cs_slot_recorded) is
    // recorded -- the deferred recorder's rules -- and replayed in order on
    // the device's worker through impl_ContextMethod; every other call
    // drains the worker and runs here, so what the guest observes is what
    // impl_ContextMethod answers on the calling thread.
    /// The guest entry of ID3D11DeviceContext (d3d11_com_method).
    void context_entry(Marshaler& m, usize slot);
    /// Drain the CS worker of the device whose locks are @p locks (null or
    /// no worker: nothing): everything recorded has run, and the
    /// references it held are dropped on this thread.
    void cs_drain(d3d11::DeviceLocks* locks);
    /// cs_drain for the device whose immediate context's annotation or
    /// video-context facet is @p facet (any other interface: nothing).
    void cs_drain_for_facet(GuestAddr facet);
    /// Tests only: cs_drain for the device of @p context; and whether that
    /// device has a worker.
    void cs_drain_for_test(GuestAddr context);
    [[nodiscard]] bool cs_active_for_test(GuestAddr context);
    /// Tests only: how often a call of the device of @p context waited for
    /// the worker (cs_drain_for_test itself does not count).
    [[nodiscard]] u64 cs_waits_for_test(GuestAddr context);
    /// The worker's thread: release_private_data_interfaces parks guest
    /// releases for the calling thread instead of running guest code.
    [[nodiscard]] static bool on_cs_worker() noexcept;
private:
    friend class D3D11CsQueue;
    /// Record @p slot into @p chunk (a CS queue's open chunk; @p rules is the
    /// queue's dummy deferred context the recording rules take); false when
    /// the slot is not recorded (d3d11_deferred.cpp, where the rules are).
    [[nodiscard]] bool cs_record_call(Marshaler& m, usize slot,
                                      GuestAddr self, DeferredRecording& chunk,
                                      DeferredContext& rules);
    /// Map(WRITE_DISCARD / WRITE_NO_OVERWRITE) and Unmap of a ring buffer
    /// on the calling thread, with the rename / mapping state recorded for
    /// the worker (d3d11_map_buffer.cpp); false: the call drains and runs
    /// as before.
    [[nodiscard]] bool cs_map_ring(Marshaler& m, GuestAddr self,
                                   DeferredRecording& chunk);
    [[nodiscard]] bool cs_unmap_ring(Marshaler& m, DeferredRecording& chunk);
    /// The worker's kCsRetarget / kCsMapState.
    void cs_replay_buffer_op(const RecordedCall& call);
    /// After a Map / Unmap of @p resource ran on the calling thread with the
    /// worker drained: its CsMapping from the worker's state.
    void cs_sync_mapping(GuestAddr resource);
    /// A recorded ExecuteCommandList may write ring buffers on the GPU:
    /// WRITE_NO_OVERWRITE drains until the next drain.
    bool m_cs_list_queued{false};
    /// A chunk's replay frame (d3d11_deferred.cpp: kReplayFrameBytes).
    [[nodiscard]] GuestAddr cs_new_replay_frame(DeferredRecording& chunk);
    /// The worker: replay @p chunk on @p context.
    void cs_replay_chunk(GuestAddr context, const DeferredRecording& chunk);
    /// Stop and join the worker of a dying device, after draining it.
    void cs_shutdown(d3d11::DeviceLocks* locks);
    /// Guest interface releases the worker parked (on_cs_worker), and
    /// their lock; the calling thread runs them at its next drain or call.
    std::vector<PrivateInterface> m_cs_parked_interfaces;
    d3d11::LeafLock m_cs_parked_lock;
    void cs_release_parked();
    /// Record UpdateSubresource(1): the box and the source bytes are copied.
    /// @p deferred: the call is a deferred context's, whose pSrcData the
    /// runtime offsets by the box (Learn, "Calling UpdateSubresource on a
    /// Deferred Context"); the immediate context's CS recording is not.
    void record_update_subresource(Marshaler& m, usize slot,
                                   DeferredRecording& recording,
                                   RecordedCall& call, bool deferred);
    /// Map on a deferred context; returns the HRESULT.
    [[nodiscard]] u32 deferred_map(Marshaler& m, GuestAddr self,
                                   DeferredContext& context);
    /// deferred_context_method's phases (d3d11_deferred.cpp), in the order
    /// it runs them. Each has internal linkage; the common-path ones have
    /// one call site and are always inlined back into it. DeferredRecord
    /// carries the call being recorded.
    struct DeferredRecord;
    [[gnu::always_inline]] __attribute__((internal_linkage))
    [[nodiscard]] bool deferred_answer_unrecorded(Marshaler& m, usize slot,
                                                  GuestAddr self,
                                                  DeferredContext& context);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void deferred_record_setter(DeferredRecord& r);
    __attribute__((internal_linkage))
    void deferred_record_execute_list(DeferredRecord& r);
    [[gnu::always_inline]] __attribute__((internal_linkage))
    void deferred_record_command(DeferredRecord& r);
    __attribute__((internal_linkage))
    [[nodiscard]] bool deferred_record_tiles(DeferredRecord& r);
    template <typename F>
    static void visit_bound_objects(const ContextBindings& bindings, F&& f);
    [[nodiscard]] GuestAddr arena_allocate(GuestArena& arena, usize bytes);
    void hold_recorded_object(DeferredRecording& recording, GuestAddr address);
    void release_recording(DeferredRecording& recording);
    [[nodiscard]] std::unique_ptr<DeferredRecording> new_recording();
    /// AddRef / Release for any object a recording may name, command lists
    /// included; hold returns false for an address that is no live object.
    [[nodiscard]] bool hold_object(GuestAddr address);
    void unhold_object(GuestAddr address);
    /// Take / drop one reference on every object @p bindings names -- the
    /// same set clear_context_state releases.
    void hold_bindings(const ContextBindings& bindings);
    void unhold_bindings(const ContextBindings& bindings);
    /// ID3D11DeviceContext1::ClearView.
    enum class DebugMarkerKind : u32 { Push = 0, Pop = 1, Signpost = 2 };
    /// A D3D event marker (ID3D11DeviceContext2 BeginEventInt / EndEvent /
    /// SetMarkerInt, ID3DUserDefinedAnnotation BeginEvent / EndEvent /
    /// SetMarker) on @p context: forwarded to the backend's GPU command
    /// stream (a deferred context records it for ExecuteCommandList).
    /// @p label is the guest's LPCWSTR (NULL allowed); @p data, the Int
    /// variants' value, is appended to it.
    void annotation_marker(GuestAddr context, DebugMarkerKind kind,
                           GuestAddr label, const i32* data);
    void emit_debug_marker(DebugMarkerKind kind, const std::string& label);
    /// ClearView's depth-stencil half: @p boxes are the rects clamped to the
    /// non-negative quadrant (none: the whole view, unless @p had_rects).
    void clear_depth_stencil_view_rects(
        const DepthStencilView& dsv, const std::array<float, 4>& color,
        const std::vector<std::array<u32, 4>>& boxes, bool had_rects);
    void clear_view(Marshaler& m, GuestAddr self);
    /// The interface of resource @p texture -- a buffer or a texture of any
    /// dimension -- that answers @p iid (the resource itself or one of its
    /// DXGI facets), or 0. Every facet's QueryInterface uses it.
    [[nodiscard]] GuestAddr texture_interface_for(GuestAddr texture,
                                                  const GuidBytes& iid);
    /// QueryInterface (this, riid, ppv) on resource @p resource or any of its
    /// facets: *ppv NULLed, E_POINTER / E_NOINTERFACE, one public reference.
    [[nodiscard]] u32 resource_query_interface(Marshaler& m,
                                               GuestAddr resource);
    /// The interface of buffer @p address that @p iid names (0: none), as
    /// its own QueryInterface answers.
    [[nodiscard]] GuestAddr buffer_interface_for(GuestAddr address,
                                                 const GuidBytes& iid);
    [[nodiscard]] u32 multisample_quality_levels(u32 dxgi_format,
                                                 u32 sample_count) const;
    /// The host-GPU facts the per-format capability table
    /// (d3d11_format_caps.hpp) answers from, for a device at @p feature_level.
    [[nodiscard]] d3d11::FormatCapsContext format_caps_context(
        u32 feature_level) const;
    /// The context for @p device: its feature level, and the Direct3D 10.0
    /// API's format set when D3D10CreateDevice made it.
    [[nodiscard]] d3d11::FormatCapsContext format_caps_context(
        const Device& device) const;
    /// Whether a stream-output query is building on @p context.
    [[nodiscard]] bool stream_out_queries_building(GuestAddr context) const;
    /// Hand a streaming draw's stats record (graphics::SO_STATS_WORDS, filled
    /// by the GPU accounting) to every stream-output query building on
    /// @p context; their data is final once the recorded work completes.
    void note_stream_out_stats(
        GuestAddr context,
        const std::shared_ptr<::vitreo::graphics::BackendBuffer>& stats);
    /// Queries: ID3D11DeviceContext Begin / End / GetData and the
    /// predication test applied before each operation Learn's
    /// SetPredication page lists (d3d11_context.cpp).
    [[nodiscard]] static bool query_counts_work(u32 type) noexcept;
    void query_begin(GuestAddr context, GuestAddr async);
    void query_end(GuestAddr context, GuestAddr async);
    [[nodiscard]] u32 query_get_data(GuestAddr context, GuestAddr async,
                                     GuestAddr data, u32 data_size, u32 flags);
    /// Remove @p query from the counting list of the context building it.
    void stop_counting(Query& query);
    /// True when the operation about to run on @p context must be skipped:
    /// a predicate is set and its data equals PredicateValue.
    [[nodiscard]] bool predicated_off(GuestAddr context);
    /// The occlusion counter a draw on @p context counts into, or null when
    /// no occlusion query is building there.
    [[nodiscard]] ::vitreo::graphics::GpuOcclusionCounter* occlusion_counter_for_draw(
        GuestAddr context);
