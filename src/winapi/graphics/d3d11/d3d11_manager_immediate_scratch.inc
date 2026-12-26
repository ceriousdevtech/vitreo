// SPDX-License-Identifier: LGPL-2.1-only
// @file d3d11_manager_immediate_scratch.inc
// @brief D3D11Manager class body: ImmediateScratch, the draw path's
//   context-local storage.
//
// A fragment of the D3D11Manager definition in d3d11.hpp, which
// includes it inside the class, in this order; not a standalone header.
//
// D3D11.3 functional spec 6.3.1: "a Context (either Immediate or Deferred)
// cannot be manipulated by more than one CPU thread simultaneously. Two
// Contexts, however, can be manipulated simultaneously." Everything below is
// written and read only by the thread driving one context (and the draws it
// nests), so it needs no lock once the global device lock goes (D1d) -- the
// spec's context-local storage (6.4.4). Before D1c it was manager-wide, which
// two devices drawing on two threads would have torn.
//
// One per device, for its immediate context (Device::scratch), and one per
// deferred context that executes draws itself (DeferredContext::scratch;
// today a deferred context records and replays through the immediate
// context, so this one stays unallocated). Built on first use. A memo here
// reads only records the context's bindings hold (Learn, *SetShaderResources
// and the other binds: "The method will hold a reference to the interfaces
// passed in"), keyed by process-wide binding stamps (d3d11_draw_memo.hpp) or
// by the atomic generations of the manager, so no other thread invalidates
// it.

    /// A device-independent kernel built on first use (the stream-out,
    /// IA-resolve and tessellator passes.3 "lazily built shared kernels").
    /// The first caller builds it under the kernel's own mutex and publishes
    /// it with a release store; every later reader takes one acquire load. A
    /// null build is retried by the next caller, a built but invalid one is
    /// kept, as when these were plain members.
    class BuiltinKernel {
    public:
        template <typename Make>
        [[nodiscard]] ::vitreo::graphics::BackendComputePipeline* get(Make&& make) {
            if (::vitreo::graphics::BackendComputePipeline* kernel =
                    m_kernel.load(std::memory_order_acquire)) {
                return kernel;
            }
            const std::lock_guard<std::mutex> lock(m_mu);
            if (::vitreo::graphics::BackendComputePipeline* kernel =
                    m_kernel.load(std::memory_order_relaxed)) {
                return kernel;
            }
            m_owned = make();
            m_kernel.store(m_owned.get(), std::memory_order_release);
            return m_owned.get();
        }
        /// The kernel once get() built it, else null.
        [[nodiscard]] ::vitreo::graphics::BackendComputePipeline* built() const noexcept {
            return m_kernel.load(std::memory_order_acquire);
        }

    private:
        std::mutex m_mu;
        std::unique_ptr<::vitreo::graphics::BackendComputePipeline> m_owned;
        std::atomic<::vitreo::graphics::BackendComputePipeline*> m_kernel{nullptr};
    };

    /// The software tessellator's batch scratch.
    struct TessScratch {
        std::shared_ptr<::vitreo::graphics::BackendBuffer> counts;
        std::shared_ptr<::vitreo::graphics::BackendBuffer> points;
        std::shared_ptr<::vitreo::graphics::BackendBuffer> indices;
        std::shared_ptr<::vitreo::graphics::BackendBuffer> records;
    };
    struct IndirectFeedback {
        std::shared_ptr<::vitreo::graphics::BackendBuffer> resolved;
        u64 generation{0};
        u32 record_capacity{0};
    };
    struct ImmediateScratch {
        explicit ImmediateScratch(::vitreo::graphics::GraphicsBackendDevice& backend)
            : transient(backend) {}
        ImmediateScratch(const ImmediateScratch&) = delete;
        ImmediateScratch& operator=(const ImmediateScratch&) = delete;

        /// draw_memo::active_mask() for the draw being executed, taken once
        /// at the top of execute_draw.
        u32 draw_memo_mask{0};
        [[nodiscard]] bool memo_on(d3d11::draw_memo::Part part) const noexcept {
            return ((draw_memo_mask >> static_cast<u32>(part)) & 1u) != 0;
        }
        /// The stage summaries (pixel 0, vertex 1): content-compared, or
        /// keyed by the binding stamp (R4 stage-memo).
        std::array<SamplerStageSummary, 2> sampler_summary{};
        std::array<SrvStageSummary, 2> srv_summary{};
        /// R4 sampler-memo / srv-memo / om-memo / vb-memo / key-memo.
        std::array<ResolvedSamplers, 2> resolved_samplers{};
        std::array<ResolvedSrvs, 2> resolved_srvs{};
        OmMemo om_memo{};
        ResolvedVbs resolved_vbs{};
        KeyMemo key_memo{};
        /// R4 engagement counters (printed by draw_memo ticks; summed over
        /// the live scratches, plus retired_draw_memo, by
        /// draw_memo_counters()).
        DrawMemoCounters r4{};
        /// Zeros bound to an input slot the input layout reads but the guest
        /// left unbound: D3D11.3 8.19.2 treats it as a buffer of size 0,
        /// every fetch out of bounds, which returns 0 (plus the
        /// missing-component defaults).
        std::unique_ptr<::vitreo::graphics::BackendBuffer> zero_vertex_buffer;
        /// gs-ring: the geometry emulation's per-draw buffers
        /// (d3d11_transient_ring.hpp). A buffer goes back to it before the
        /// draw that took it returns.
        TransientBufferRing transient;
        /// Draws and dispatches recorded on the immediate context since the
        /// last early submit (note_immediate_gpu_work).
        u32 work_since_submit{0};
        /// Stream-out / capture target the emulations rasterize into.
        std::unique_ptr<::vitreo::graphics::BackendTexture2D> stream_out_target;
        /// Stats record for streaming draws no query is watching.
        std::shared_ptr<::vitreo::graphics::BackendBuffer> stream_out_scratch_stats;
        /// The software tessellator's batch scratch, which only the GPU
        /// writes: kept between draws.
        TessScratch tess{};
        /// Indirect draws through the emulations: the capture capacity
        /// (records) they are sized for -- raised when a draw overflowed
        /// it -- and the resolves whose overflow flag is unread.
        u32 indirect_record_capacity{1u << 14};
        std::vector<IndirectFeedback> indirect_feedback;
        /// Pipeline keys whose mesh pipeline failed to build (never
        /// retried), and the GS draws that took the mesh path.
        std::unordered_set<u64> gs_mesh_refused;
        u64 gs_mesh_draws{0};
        /// R3c native-state: the NULL depth-stencil state's variants
        /// (settle_native_states), and whether the backend builds none.
        std::array<std::shared_ptr<::vitreo::graphics::BackendDepthStencilState>, 4>
            default_depth_stencil_states{};
        bool native_depth_stencil_unsupported{false};
        /// A deferred context's scratch while execute_draw translates one of
        /// its recorded draws into the list's relocated capture
        /// (d3d11_deferred.cpp, translate_deferred_draw). execute_draw then
        /// reads no record field another context writes (the owner-immediate
        /// fields), writes none, and records no diagnostics; what would need
        /// either sets translate_reject and ends the draw, which is then
        /// replayed at execute instead.
        bool translating{false};
        const char* translate_reject{nullptr};
    };
    /// The scratch of @p context: its device's for the immediate context
    /// (or any device facet), the deferred context's own for a deferred
    /// one. Built on first use. A context no device owns (none is reachable
    /// from a guest call; execute_draw drops a draw without a context state)
    /// gets m_unowned_scratch.
    [[nodiscard]] ImmediateScratch& scratch_for(GuestAddr context);
    /// The slot scratch_for fills for @p context (no allocation).
    [[nodiscard]] std::shared_ptr<ImmediateScratch>* scratch_slot(
        GuestAddr context);
    std::shared_ptr<ImmediateScratch> m_unowned_scratch;
    /// The R4 counters of scratches whose device or deferred context is gone,
    /// so draw_memo_counters() stays monotonic. The m_retired_* totals:
    /// folded by whichever thread destroys a context, read by the diagnostic
    /// sums (a leaf lock).
    d3d11::LeafLock m_retired_scratch_lock;
    DrawMemoCounters m_retired_draw_memo{};
    TransientBufferRing::Stats m_retired_transient_stats{};
    u64 m_retired_gs_mesh_draws{0};
    /// Fold a dying scratch's counters into the m_retired_* totals.
    void retire_scratch(const std::shared_ptr<ImmediateScratch>& scratch);
    /// @p f on every live scratch (the sums above; contexts idle).
    template <typename F>
    void for_each_scratch(F&& f);
    /// Set by a guest Draw* entry just before it calls execute_draw, which
    /// takes it at once: that outermost draw alone may give the lock up
    /// around a pipeline compile (draw_compile_may_release_lock). Nested
    /// emulation draws find it clear. Per thread: the flag travels from the
    /// entry to the draw it makes on the same thread.
    static thread_local bool t_draw_may_release_lock;
    /// ID3D11Device3::CreateTexture2D1 / CreateTexture3D1 hand their
    /// D3D11_TEXTURE_LAYOUT to the base creators' body (device methods 5 and
    /// 6) through this, which the body takes (and resets) on entry. Per
    /// thread: device methods are free-threaded (Learn, *Introduction to
    /// Multithreading in Direct3D 11*), and the hand-off is within one call.
    static thread_local u32 t_pending_texture_layout;
    /// > 0 while a D3D10 method runs the D3D11 implementation on this
    /// thread: the ID3D11DeviceContext methods a D3D10 state disables stay
    /// reachable for that call only.
    static thread_local u32 t_d3d10_forwarding;
