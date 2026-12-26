// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_video_sample_allocator.hpp
/// @brief The video sample allocator: IMFVideoSampleAllocator,
/// IMFVideoSampleAllocatorEx, IMFVideoSampleAllocatorCallback and
/// MFCreateVideoSampleAllocatorEx, in system memory and over a DXGI device
/// manager. Staged for M7 (create_mfplat_dxgi_exports).
///
/// Contract sources: Learn IMFVideoSampleAllocator / Ex / Callback /
/// IMFVideoSampleAllocatorNotify(Ex), MFCreateVideoSampleAllocatorEx,
/// MF_SA_D3D11_* / MF_SA_BUFFERS_PER_SAMPLE; SDK 10.0.26100 mfidl.h,
/// mftransform.h; and the rows winoracle recorded (mf_dxgi_probe
/// "== IMFVideoSampleAllocatorEx system" / "d3d11" /
/// "== IMFVideoSampleAllocatorCallback", mf_m4_dxgi_probe "== Allocator
/// more" / "== Allocator notify ex"):
///  - InitializeSampleAllocator(n) is Ex(n, n); Ex(initial > max)
///    E_INVALIDARG; Ex(0, 0) S_OK and then allocates on demand without a
///    maximum; InitializeSampleAllocator(0) E_INVALIDARG; NULL type
///    E_POINTER; a type without MF_MT_FRAME_SIZE MF_E_ATTRIBUTENOTFOUND;
///    re-initialising replaces the pool; `initial` samples are made at
///    initialisation (their creation failure is its result);
///  - system samples: tracked, one MFCreate2DMediaBuffer(w, h, FOURCC) per
///    MF_SA_BUFFERS_PER_SAMPLE; D3D samples: one texture per buffer
///    (ID3D11Device::CreateTexture2D under LockDevice), DXGI format by
///    MFMapDX9FormatToDXGIFormat, default bind 0 for YUV and
///    SHADER_RESOURCE | RENDER_TARGET for RGB, MF_SA_D3D11_BINDFLAGS taken as
///    given (UINT32 only), USAGE DEFAULT / DYNAMIC -> DEFAULT, STAGING ->
///    STAGING with CPU READ | WRITE, IMMUTABLE E_INVALIDARG, SHARED ->
///    KEYEDMUTEX, SHARED_WITHOUT_MUTEX -> SHARED, both E_INVALIDARG,
///    HW_PROTECTED and ALLOCATE_DISPLAYABLE_RESOURCES E_INVALIDARG;
///  - AllocateSample: NULL E_POINTER, before init / after uninit
///    MF_E_NOT_INITIALIZED, past the maximum MF_E_SAMPLEALLOCATOR_EMPTY; a
///    returned sample comes back as the same IMFSample with the same
///    buffers and no attributes, time, duration or flags;
///  - a returned sample is recycled on a work-queue thread, which then calls
///    IMFVideoSampleAllocatorNotify::NotifyRelease; NotifyPrune is never
///    called; nothing after UninitializeSampleAllocator (its outstanding
///    samples are freed when they come back);
///  - SetDirectXManager uninitialises the allocator and AddRefs the manager
///    (NULL releases it); a non-manager is E_NOINTERFACE and the allocator
///    stays in system memory; SetCallback AddRefs the notify, NULL releases
///    it; GetFreeSampleCount counts the pool's free samples;
///  - an outstanding sample keeps the allocator alive.
///
/// evr.dll's MFCreateVideoSampleAllocator is the same object in its D3D9 mode
/// (Learn MFCreateVideoSampleAllocator, rows of mf_m6_session_probe "== DXVA2
/// manager"): it answers IMFVideoSampleAllocator and
/// IMFVideoSampleAllocatorCallback (no Ex); SetDirectXManager takes an
/// IDirect3DDeviceManager9; InitializeSampleAllocator before a manager is S_OK
/// (unrecorded what it then allocates: Vitreo makes nothing, AllocateSample
/// stays MF_E_NOT_INITIALIZED), (0, type) S_OK and (n, NULL) E_POINTER; the pool
/// is exactly n samples, past it DXVA2_E_VIDEO_DEVICE_LOCKED (recorded
/// "AllocateSample 2 -> 80041002"); each sample is tracked, answers
/// IMFDesiredSample and holds one surface buffer (mf_d3d9_samples.hpp) over
/// IDirect3DDevice9:: CreateOffscreenPlainSurface(w, h, the subtype's D3DFORMAT,
/// D3DPOOL_DEFAULT) on the manager's device, made under LockDevice (recorded
/// "allocated sample surface: 64x32 format 22 pool 0 usage 0").
///
/// The EVR stream sink's allocator (MR_VIDEO_ACCELERATION_SERVICE,
/// IID_IMFVideoSampleAllocator on the stream sink; rows of
/// mf_m6_session_probe "== EVR stream sink allocator") is the evr.dll
/// allocator over the presenter's manager with two differences: past the
/// pool AllocateSample is MF_E_SAMPLEALLOCATOR_EMPTY ("AllocateSample 3 ->
/// c00d4a3e"), and once its stream sink is shut down it is uninitialised
/// and InitializeSampleAllocator is MF_E_INVALIDMEDIATYPE ("after sink
/// Shutdown -> c00d36b4", AllocateSample then MF_E_NOT_INITIALIZED).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_d3d11_bridge.hpp"
#include "winapi/media/mfplat/mf_media_type_convert.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfPlatManager;

class MfVideoSampleAllocator final : public MfObject, public std::enable_shared_from_this<MfVideoSampleAllocator> {
public:
    static constexpr MfKind kKind = MfKind::SampleAllocator;
    /// @p evr_d3d9: evr.dll's D3D9 sample allocator (see above).
    explicit MfVideoSampleAllocator(MfPlatManager& mgr, bool evr_d3d9 = false) : m_mgr(mgr), m_evr(evr_d3d9) {}

    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    [[nodiscard]] u32 set_directx_manager(Marshaler& m, GuestAddr manager);
    [[nodiscard]] u32 uninitialize(Marshaler& m);
    [[nodiscard]] u32 initialize(Marshaler& m, u32 requested, GuestAddr type);
    [[nodiscard]] u32 initialize_ex(Marshaler& m, u32 initial, u32 maximum, GuestAddr attrs, GuestAddr type);
    [[nodiscard]] u32 allocate(Marshaler& m, GuestAddr out);
    [[nodiscard]] u32 set_callback(Marshaler& m, GuestAddr notify);
    [[nodiscard]] u32 free_count(Marshaler& m, GuestAddr out);
    /// The EVR stream sink's allocator (see above): set before first use.
    void set_stream_sink_mode() { m_sink = true; }
    /// Its stream sink was shut down: uninitialised, and no initialisation after.
    void detach(Marshaler& m);
    /// Host side of IMFVideoSampleAllocatorCallback (the pipeline waiting
    /// for a free sample after MF_E_SAMPLEALLOCATOR_EMPTY, Learn
    /// IMFVideoSampleAllocatorNotify::NotifyRelease): @p f runs once, on the
    /// thread a sample comes back on, with no lock held; it replaces an
    /// earlier one. An empty @p f drops it.
    void set_host_waiter(std::function<void(Marshaler&)> f);

private:
    struct Config {
        u32 width{0}, height{0};
        MfGuid subtype{};
        u32 buffers_per_sample{1};
        bool d3d{false};
        MfTextureDesc tex{};
    };
    struct Slot {
        GuestAddr sample{0};     // IMFSample cell; the pool's reference while free
        GuestAddr callback{0};   // the host IMFAsyncCallback the sample returns through
        bool out{false};
    };
    [[nodiscard]] u32 read_config(Marshaler& m, GuestAddr attrs, GuestAddr type, Config& out);
    /// A new sample of the current configuration (one reference: the caller's).
    [[nodiscard]] u32 make_sample(Marshaler& m, const Config& c, GuestAddr& sample);
    [[nodiscard]] u32 make_d3d_buffers(Marshaler& m, const Config& c, GuestAddr sample);
    /// evr mode: one surface buffer on the D3D9 manager's device.
    [[nodiscard]] u32 make_d3d9_buffer(Marshaler& m, const Config& c, GuestAddr sample);
    /// Hands the sample out: SetAllocator(callback), allocator AddRef.
    [[nodiscard]] u32 hand_out(Marshaler& m, Slot& slot, GuestAddr out);
    /// The callback's Invoke: the sample is back.
    void returned(Marshaler& m, GuestAddr sample, u64 generation);
    void drop_pool(Marshaler& m, std::vector<Slot>& pool);

    MfPlatManager& m_mgr;
    const bool m_evr;
    bool m_sink{false};      // the EVR stream sink's allocator
    bool m_detached{false};  // its stream sink is shut down
    std::mutex m_mu;
    bool m_initialized{false};
    u64 m_generation{0};  // bumped by every uninitialise: older samples are freed when they return
    Config m_config;
    u32 m_max{0};         // 0: no maximum (Ex(0, 0))
    std::vector<Slot> m_pool;
    GuestAddr m_manager{0};  // IMFDXGIDeviceManager* (evr: IDirect3DDeviceManager9*), one reference
    GuestAddr m_notify{0};   // IMFVideoSampleAllocatorNotify*, one reference
    std::function<void(Marshaler&)> m_waiter;  // set_host_waiter, one shot
};

/// MFCreateVideoSampleAllocatorEx(REFIID riid, void** ppSampleAllocator).
[[nodiscard]] u32 mf_create_video_sample_allocator(MfPlatManager& mgr, Marshaler& m, GuestAddr riid, GuestAddr out);
/// evr.dll's MFCreateVideoSampleAllocator(REFIID riid, void** ppSampleAllocator).
[[nodiscard]] u32 evr_create_video_sample_allocator(MfPlatManager& mgr, Marshaler& m, GuestAddr riid, GuestAddr out);

}  // namespace vitreo::winapi::mfplat
