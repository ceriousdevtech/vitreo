// SPDX-License-Identifier: LGPL-2.1-only
// @file d3d11_manager_members.inc
// @brief D3D11Manager class body, part 16 of 17: the main data members,
//   m_memory through m_arena_pool (declaration order is the constructor's
//   initialisation order).
//
// A fragment of the D3D11Manager definition in d3d11.hpp, which
// includes it inside the class, in this order; not a standalone header.

    GuestMemory& m_memory;
    bool m_is_64bit;
    ::vitreo::graphics::GraphicsBackendDevice& m_backend;
    DxgiManager& m_dxgi;
    MethodThunks m_method_thunks{};
    GuestAddr m_region_base{0};
    /// First address past the object arena currently being bump-allocated.
    /// Object storage grows in chunks, so this is not m_region_base +
    /// STORAGE_SIZE once the first chunk fills.
    GuestAddr m_region_end{0};
    std::atomic<bool> m_storage_ready{false};
    std::mutex m_storage_mutex;
    GuestAddr m_device_vtable{0};
    GuestAddr m_context_vtable{0};
    GuestAddr m_dxgi_device_vtable{0};
    GuestAddr m_buffer_vtable{0};
    GuestAddr m_texture_2d_vtable{0};
    GuestAddr m_dxgi_resource_vtable{0};
    GuestAddr m_keyed_mutex_vtable{0};
    GuestAddr m_shader_resource_view_vtable{0};
    GuestAddr m_unordered_access_view_vtable{0};
    GuestAddr m_render_target_view_vtable{0};
    GuestAddr m_depth_stencil_view_vtable{0};
    GuestAddr m_query_vtable{0};
    GuestAddr m_fence_vtable{0};
    GuestAddr m_command_list_vtable{0};
    GuestAddr m_deferred_context_vtable{0};
    GuestAddr m_swap_chain_vtable{0};
    GuestAddr m_annotation_vtable{0};
    GuestAddr m_swap_chain_media_vtable{0};
    GuestAddr m_vertex_shader_vtable{0};
    GuestAddr m_pixel_shader_vtable{0};
    GuestAddr m_compute_shader_vtable{0};
    GuestAddr m_geometry_shader_vtable{0};
    GuestAddr m_hull_shader_vtable{0};
    GuestAddr m_domain_shader_vtable{0};
    GuestAddr m_dxgi_surface_vtable{0};
    GuestAddr m_device_context_state_vtable{0};
    GuestAddr m_input_layout_vtable{0};
    GuestAddr m_blend_state_vtable{0};
    GuestAddr m_rasterizer_state_vtable{0};
    GuestAddr m_depth_stencil_state_vtable{0};
    GuestAddr m_sampler_state_vtable{0};
    GuestAddr m_video_context_vtable{0};
    /// The object arena (m_next_object, m_region_end, the free list and set)
    /// is one leaf section: objects are created and freed on any thread.
    d3d11::LeafLock m_arena_lock;
    GuestAddr m_next_object{0};
    std::vector<GuestAddr> m_free_objects;
    /// Exactly the addresses in m_free_objects, so free_object's "already
    /// free" check is O(1). A linear std::find over the list was ~1% of UE's
    /// RHI thread: it releases thousands of transient buffers a second.
    std::unordered_set<GuestAddr> m_free_object_set;
    /// Interfaces retained by SetPrivateDataInterface, keyed by the owning
    /// interface address and then by GUID.
    ///
    /// Deliberately here rather than inside each record's PrivateDataStore.
    /// There are eighteen release_* paths, and one that forgot to release would
    /// leak a guest reference silently -- no crash, no failing test, just an
    /// object the guest can never free. One map lets a single helper, called
    /// from the one free_object hook, cover every record type.
    bool m_shutting_down{false};
    /// Its own leaf lock (child SetPrivateDataInterface runs on any thread);
    /// the guest Release of an interface taken out of it runs after the lock.
    d3d11::LeafLock m_private_data_interfaces_lock;
    std::unordered_map<GuestAddr,
                       std::unordered_map<GuidBytes, PrivateInterface, GuidHash>>
        m_private_data_interfaces;
    GuestFunctionCaller m_guest_call;
    std::function<bool(GuestAddr)> m_is_d3d12_device;
    /// Where the next mapping's guest window is looked for: a hint only,
    /// moved by Maps of every context (atomic).
    std::atomic<GuestAddr> m_next_map_hint{0x64000000ull};
    PresentationViewResolver m_presentation_view_resolver;
    PresentationViewResolver m_foreign_surface_view_resolver;
    ForeignWindowResolver m_foreign_window_resolver;
    WindowPixelsPresenter m_window_pixels_presenter;
    WindowSurfacePresenter m_window_surface_presenter;
    WindowServices m_window_services;
    SyncServices m_sync_services;
    struct PendingForeignSurface {
        u64 hwnd{0};
        u64 shared_handle{0};
        u32 width{0};
        u32 height{0};
        u32 src_x{0};
        u32 src_y{0};
        /// The originating guest's Present SyncInterval, carried to the owner.
        u32 sync_interval{1};
        std::shared_ptr<::vitreo::graphics::GpuCompletion> completion;
        std::shared_ptr<void> retained_storage;
    };
    std::mutex m_foreign_present_mutex;
    /// Learn ("Introduction to a device in Direct3D 11", "Threading
    /// Differences between Direct3D Versions"): ID3D11Device methods are
    /// free-threaded, and the runtime serializes them -- and the immediate
    /// context -- with its own lock unless the app creates the device with
    /// D3D11_CREATE_DEVICE_SINGLETHREADED. Every guest entry into this manager
    /// holds this lock (create_d3d11_thunks). UE creates textures on worker
    /// threads while its render thread drives the context; without the lock
    /// a CreateTexture2D rehashing m_textures under a concurrent lookup
    /// crashed the host. Recursive because methods dispatch to each other.
    // DXGI calls this frontend, and this frontend retains DXGI objects.
    // Sharing the owner lock avoids a DXGI <-> D3D11 lock inversion.
    std::recursive_mutex& m_api_mutex;
    std::condition_variable m_foreign_present_cv;
    std::unordered_map<u64, PendingForeignSurface> m_pending_foreign_surfaces;
    std::unordered_map<u64, unsigned> m_foreign_surfaces_in_flight;
    std::jthread m_foreign_present_worker;
    std::unordered_map<u64, ExternalWindowSurface> m_external_surfaces;
    /// Registries: read by every entry on every thread, written at device /
    /// context / facet creation and destruction (RegistryMap).
    d3d11::RegistryMap<GuestAddr, Device> m_devices;
    /// Backend answers format_caps_context() reads; queried once.
    mutable std::optional<d3d11::FormatCapsContext> m_format_caps_base;
    mutable std::once_flag m_format_caps_once;
    /// The gate (set_media_decoder_caps): NV12 / P010 decoder output.
    std::atomic<bool> m_media_decoder_caps{false};
    d3d11::RegistryMap<GuestAddr, Interface> m_interfaces;
    d3d11::ObjectMap<Buffer> m_buffers{m_object_table,
        d3d11::ObjectKind::Buffer};
    /// Diagnostic only: what the last buffer destroyed at each object slot
    /// was, and who dropped its final reference (guest return address; 0 is
    /// an internal release such as an unbind). Object slots are reused LIFO,
    /// so a guest that still holds a destroyed buffer names the NEXT object
    /// created there; a rejection can then report what the guest meant.
    struct BufferTombstone {
        BufferDesc desc{};
        GuestAddr final_release_caller{0};
        GuestAddr create_caller{0};
    };
    /// Both under the diagnostics leaf lock (buffers are created and
    /// released on any thread).
    d3d11::LeafLock m_buffer_diag_lock;
    std::unordered_map<GuestAddr, BufferTombstone> m_buffer_tombstones;
    std::unordered_map<GuestAddr, GuestAddr> m_buffer_create_callers;
    /// Guest caller of the ID3D11Buffer::Release this thread is executing,
    /// else 0.
    static thread_local GuestAddr t_releasing_caller;
    d3d11::ObjectMap<Texture2D> m_textures{m_object_table,
        d3d11::ObjectKind::Texture};
    d3d11::ObjectMap<ShaderResourceView> m_shader_resource_views{m_object_table,
        d3d11::ObjectKind::ShaderResourceView};
    d3d11::ObjectMap<UnorderedAccessView> m_unordered_access_views{m_object_table,
        d3d11::ObjectKind::UnorderedAccessView};
    d3d11::ObjectMap<RenderTargetView> m_render_target_views{m_object_table,
        d3d11::ObjectKind::RenderTargetView};
    d3d11::ObjectMap<DepthStencilView> m_depth_stencil_views{m_object_table,
        d3d11::ObjectKind::DepthStencilView};
    d3d11::ObjectMap<Query> m_queries{m_object_table,
        d3d11::ObjectKind::Query};
    d3d11::ObjectMap<Fence> m_fences{m_object_table,
        d3d11::ObjectKind::Fence};
    d3d11::ObjectMap<CommandList> m_command_lists{m_object_table,
        d3d11::ObjectKind::CommandList};
    d3d11::ObjectMap<ClassLinkage> m_class_linkages{m_object_table,
        d3d11::ObjectKind::ClassLinkage};
    d3d11::ObjectMap<ClassInstance> m_class_instances{m_object_table,
        d3d11::ObjectKind::ClassInstance};
    GuestAddr m_class_linkage_vtable{0};
    GuestAddr m_class_instance_vtable{0};
    GuestAddr m_multithread_vtable{0};
    d3d11::ObjectMap<SwapChain> m_swap_chains{m_object_table,
        d3d11::ObjectKind::SwapChain};
    d3d11::ObjectMap<VertexShader> m_vertex_shaders{m_object_table,
        d3d11::ObjectKind::VertexShader};
    /// Written at shader creation (any thread), read at draw: its own leaf
    /// lock.
    mutable d3d11::LeafLock m_msl_hashes_lock;
    std::unordered_map<const std::string*, u64> m_msl_hashes;
    d3d11::ObjectMap<PixelShader> m_pixel_shaders{m_object_table,
        d3d11::ObjectKind::PixelShader};
    d3d11::ObjectMap<ComputeShader> m_compute_shaders{m_object_table,
        d3d11::ObjectKind::ComputeShader};
    /// The compute shader whose Dispatch is binding its stage right now (0 for
    /// the GS/HS lowerings that share bind_compute_stage). Diagnostic only:
    /// names a volume UAV's writer for the render-target dump.
    /// Per thread: set and read within one Dispatch.
    static thread_local GuestAddr t_diag_binding_shader;
    d3d11::ObjectMap<GeometryShader> m_geometry_shaders{m_object_table,
        d3d11::ObjectKind::GeometryShader};
    d3d11::ObjectMap<HullShader> m_hull_shaders{m_object_table,
        d3d11::ObjectKind::HullShader};
    d3d11::ObjectMap<DomainShader> m_domain_shaders{m_object_table,
        d3d11::ObjectKind::DomainShader};
    u32 m_device_removed_cookie{0};
    /// ID3DDeviceContextState objects, and which one each context's live
    /// bindings belong to (0 until the first SwapDeviceContextState).
    struct DeviceContextStateObject : d3d11::RecordHeader {
        GuestAddr interface_address{0};
        GuestAddr device_owner{0};
        u32 feature_level{0};
        /// EmulatedInterface was ID3D10Device or ID3D10Device1.
        bool d3d10{false};
        /// The bindings this state holds while it is not the context's.
        ContextState stored{};
        PrivateDataStore private_data;
    };
    d3d11::ObjectMap<DeviceContextStateObject> m_device_context_states{m_object_table,
        d3d11::ObjectKind::DeviceContextState};
    d3d11::RegistryMap<GuestAddr, GuestAddr> m_active_context_state;
    /// The lazily built device-independent kernels: each is built once under
    /// its own mutex, then read lock-free (BuiltinKernel). Stream-out
    /// machinery:
    BuiltinKernel m_stream_out_repack;
    BuiltinKernel m_stream_out_prepare;
    BuiltinKernel m_stream_out_compact;
    BuiltinKernel m_stream_out_drawauto;
    /// Indirect draws through the emulations: the resolve kernel (the
    /// capacity and the unread resolves are per context, ImmediateScratch).
    BuiltinKernel m_ia_resolve;
    /// PIPELINE_STATISTICS kernels, by entry point (pipeline_stats.hpp),
    /// under their own leaf lock; an entry is never erased, so the pointer
    /// handed out stays valid.
    std::mutex m_stats_kernels_mu;
    std::map<std::string, std::unique_ptr<::vitreo::graphics::BackendComputePipeline>>
        m_stats_kernels;
    /// The software tessellator's passes.
    BuiltinKernel m_tess_patch;
    BuiltinKernel m_tess_scan;
    d3d11::ObjectMap<InputLayout> m_input_layouts{m_object_table,
        d3d11::ObjectKind::InputLayout};
    d3d11::ObjectMap<BlendState> m_blend_states{m_object_table,
        d3d11::ObjectKind::BlendState};
    d3d11::ObjectMap<RasterizerState> m_rasterizer_states{m_object_table,
        d3d11::ObjectKind::RasterizerState};
    d3d11::ObjectMap<DepthStencilState> m_depth_stencil_states{m_object_table,
        d3d11::ObjectKind::DepthStencilState};
    d3d11::ObjectMap<SamplerState> m_sampler_states{m_object_table,
        d3d11::ObjectKind::SamplerState};
    /// Bumped by every insert into or erase from m_sampler_states; keys
    /// the content-compared sampler summary (an erased sampler's address
    /// can be reused). Atomic: a sampler created or released on any thread
    /// moves it, and a draw reads it (acquire) at the summary check.
    std::atomic<u64> m_sampler_set_generation{1};
    /// The same for m_shader_resource_views and the SRV summaries and
    /// descriptor-table caches.
    std::atomic<u64> m_srv_set_generation{1};
    /// State-object deduplication: canonical description key (family, device,
    /// description bytes) -> the live object, and the number of unique
    /// objects each (device, family) holds. Both under their own leaf lock
    /// (state objects are created and released on any thread). The lookup ->
    /// create -> insert sequence of acquire_* is not one section yet: D1d
    /// makes the dedupe hit a try_retain inside it.
    mutable d3d11::LeafLock m_state_pool_lock;
    std::unordered_map<std::string, GuestAddr> m_state_pool;
    std::map<std::pair<GuestAddr, u8>, u32> m_state_pool_counts;
    /// Each context's bindings; a ContextState body belongs to its context
    /// (C4), only the registry is shared.
    d3d11::RegistryMap<GuestAddr, ContextState> m_context_states;
    /// Deferred contexts by interface address, and each one's annotation
    /// facet -> the context.
    d3d11::ObjectMap<DeferredContext> m_deferred_contexts{m_object_table,
        d3d11::ObjectKind::DeferredContext};
    d3d11::RegistryMap<GuestAddr, GuestAddr> m_deferred_annotations;
    /// Released 64 KiB recording chunks, reused before mapping new ones: a
    /// deferred context typically finishes a list every frame. Under its
    /// own leaf lock: deferred contexts on several threads pop and push
    /// (Learn, *Immediate and Deferred Rendering*).
    d3d11::LeafLock m_arena_pool_lock;
    std::vector<GuestAddr> m_arena_pool;
    /// Zero-copy storage of DYNAMIC and STAGING buffers
    /// (d3d11_buffer_ring.hpp): created on the first such CreateBuffer.
    /// Every lease holds it too, so it outlives the buffers using it.
    std::shared_ptr<D3D11BufferRing> m_buffer_ring;
    /// Tests read the ring through D3D11Ws6TestPeer.
    friend struct D3D11Ws6TestPeer;
