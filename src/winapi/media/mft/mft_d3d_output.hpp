// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_d3d_output.hpp
/// @brief D3D11 mode of a video decoder MFT: the DXGI device manager it was
/// given, the output samples it provides over D3D11 textures (zero copy over
/// the VideoToolbox surface where the description allows, one GPU copy
/// otherwise; M7 D1: H.264 outputs are slices of one texture array filled by
/// a GPU copy, as winoracle-gpu's decoder hands out), and the back-pressure
/// on outstanding samples. The per-codec rules come from the video profile
/// (mft_video_profile.hpp, mf_m4_d3d_video_probe / mf_m7_gpu_probe); the
/// Learn notes below are the M4 baseline.
///
/// Learn-only until mf_m4_d3d_video_probe: no adapter with a D3D11 video
/// decoder has been recorded yet, so every rule here is the provisional one
/// of the plan's "D3D mode in the decoder MFTs" table, cited to Learn
/// ("Direct3D-Aware MFTs", "Supporting Direct3D 11 Video Decoding in Media
/// Foundation", IMFTransform::ProcessOutput, MF_SA_D3D11_BINDFLAGS / _USAGE /
/// _SHARED*, MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT):
///  - the provided sample is tracked, has one IMFDXGIBuffer (subresource 0,
///    current length = max length) over a texture of the current output
///    type's frame size (the coded size);
///  - the device is locked through the handle opened at SET_D3D_MANAGER
///    (reopened on MF_E_DXGI_NEW_VIDEO_DEVICE), not a handle per frame;
///  - a returned sample comes back on the releasing thread (a host hook,
///    no work-queue hop: its owner is never guest code); a copied output's
///    sample (texture + IMFDXGIBuffer) is kept and reused for the next copy
///    of the same description on the same device, as a sample allocator's
///    recycled sample is (no attributes, time or duration carried over);
///  - at most max(MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT, 1) + 17 samples are out
///    (16 = the H.264 / HEVC maximum DPB, + the picture being output); when
///    the cap is reached ProcessOutput waits, with no MF lock held, for a
///    release, a flush, SET_D3D_MANAGER(0) or the decoder's end, with no
///    timeout (Windows' answer is unrecorded; a single-threaded client that
///    keeps every output would wait forever).
/// Deviation: decoding runs on VideoToolbox, not on ID3D11VideoDevice (the
/// device keeps refusing it until a later program).

#pragma once

#include <vitreo/common.hpp>
#include "media/contracts/video_decoder.hpp"
#include "winapi/media/mfplat/mf_d3d11_bridge.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <utility>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mft {

class MftD3DOutput : public std::enable_shared_from_this<MftD3DOutput> {
public:
    explicit MftD3DOutput(MfPlatManager& mgr) : m_mgr(mgr) {}
    ~MftD3DOutput();

    /// SET_D3D_MANAGER with a manager whose device is Vitreo's: takes over
    /// @p manager (one IMFDXGIDeviceManager reference) and its open @p handle.
    void attach(Marshaler& m, GuestAddr manager, u64 handle);
    /// SET_D3D_MANAGER(0) / final release: leaves D3D mode, wakes waiters.
    /// Outstanding samples stay valid.
    void detach(Marshaler& m);
    [[nodiscard]] bool active() const;
    /// The manager's device was replaced (ResetDevice with another device)
    /// since the held handle was opened: TestDevice on it answers
    /// MF_E_DXGI_NEW_VIDEO_DEVICE, or a device section already reopened it.
    /// False out of D3D mode.
    [[nodiscard]] bool device_replaced(Marshaler& m);
    /// NV12 (8-bit) and P010 (10-bit) outputs are textures; other subtypes
    /// stay system memory in D3D mode.
    [[nodiscard]] static bool texture_subtype(const MfGuid& subtype);
    /// Snapshot before reading the transform state that determines a wait.
    [[nodiscard]] u64 wait_generation() const;
    /// Blocks until fewer than @p cap samples are out; false if the wait
    /// generation changed since the caller's snapshot.
    [[nodiscard]] bool wait_for_slot(u32 cap, u64 generation);
    void cancel_waits();
    /// (H.264, media::codec::H264DecodeModel): a free slice of a
    /// @p slices array exists when the pictures the decoder holds
    /// (@p occupied) and the tags of the samples out are fewer than
    /// @p slices (a picture both holds counts once).
    /// Blocks until a slice is available or the generation changes.
    [[nodiscard]] bool wait_for_slice(const std::set<u64>& occupied, u32 slices,
                                      u64 generation);

    struct Picture {
        const vitreo::media::DecodedPicture* pic{nullptr};
        MfTextureDesc desc{};
        std::optional<i64> time, duration;
        /// Sample attributes to set (UINT32 values).
        std::vector<std::pair<MfGuid, u32>> attributes;
        /// Renders the picture into guest memory in the contiguous layout
        /// at @p pitch (only when the picture has no host surface).
        std::function<u32(Marshaler&, GuestAddr dst, u32 pitch)> render_cpu;
        /// (the Video Processor): a picture with no decoded image (pic null)
        /// is drawn into the output texture on @p device by render_gpu; when
        /// that is not set or answers E_INVALIDARG (an input the GPU pass
        /// cannot read), by render_cpu at cpu_pitch, cpu_bytes long, uploaded
        /// with write_subresource.
        std::function<u32(Marshaler&, MfD3D11Bridge&, GuestAddr device, GuestAddr texture)> render_gpu;
        u32 cpu_pitch{0};
        u64 cpu_bytes{0};
        /// (H.264): when non-zero and the picture has a host surface, the
        /// output is a slice of one texture array of this many slices (desc
        /// with array_size = array_slices), filled by one GPU copy; the
        /// sample's IMFDXGIBuffer names the slice ("H264 h264_a drain
        /// texture: 192x144 ... array=23", "outputs=24 distinct_textures=1").
        u32 array_slices{0};
        /// The decode model's picture id the sample carries while it is out
        /// (0: none).
        u64 tag{0};
    };
    /// The provided sample for @p p: zero copy or one GPU copy (no CPU plane
    /// copy unless the picture has no surface). Writes the IMFSample cell
    /// (one reference) to @p sample.
    [[nodiscard]] u32 make_sample(Marshaler& m, const Picture& p, GuestAddr& sample);

    // Test hooks.
    [[nodiscard]] u64 zero_copy_outputs() const { return m_zero_copy.load(); }
    [[nodiscard]] u64 copied_outputs() const { return m_copied.load(); }
    [[nodiscard]] u64 cpu_outputs() const { return m_cpu.load(); }
    [[nodiscard]] u64 gpu_outputs() const { return m_gpu.load(); }
    [[nodiscard]] u32 outstanding() const;
    [[nodiscard]] GuestAddr manager() const;
    [[nodiscard]] u64 reused_outputs() const { return m_reused.load(); }
    [[nodiscard]] u64 slice_outputs() const { return m_slice.load(); }
    /// Zero-copy outputs that reused a returned sample / texture over the
    /// same host surface.
    [[nodiscard]] u64 surface_reuses() const { return m_surface_reused.load(); }
    [[nodiscard]] usize pooled() const;
    /// The current output array (one reference held here), 0 if none.
    [[nodiscard]] GuestAddr array_texture() const;

private:
    /// A returned output's sample kept for reuse: one reference on the
    /// sample. A copied output's is reused by the next copy of its
    /// description; a zero-copy one (surface set: A3) by the next picture on
    /// the same host surface, as winoracle-gpu's HEVC decoder hands its pool
    /// textures out again ("HEVC ... distinct_textures": 6 when each sample
    /// is returned at once, 13 when held). A kept zero-copy texture holds the
    /// surface itself, not the picture, so the host decoder may recycle the
    /// surface while the sample waits here.
    struct Pooled {
        GuestAddr sample{0};
        GuestAddr texture{0};  // held by the sample's IMFDXGIBuffer
        GuestAddr device{0};   // the ID3D11Device it was made on
        MfTextureDesc desc{};
        u32 slice{kWhole};     // the array slice its buffer names, kWhole for a texture of its own
        void* surface{nullptr};  // zero copy: the host surface the texture aliases
        u64 surface_id{0};
    };
    static constexpr u32 kWhole = ~0u;
    /// Kept zero-copy samples beyond this many (a host decoder that keeps
    /// allocating new surfaces) are let go oldest first.
    static constexpr usize kMaxSurfaceSamples = 32;
    /// The H.264 output array (D1): one reference, the slices in use (a
    /// slice is busy from its copy until its sample comes back).
    struct SliceArray {
        GuestAddr texture{0};
        GuestAddr device{0};
        MfTextureDesc desc{};
        std::vector<bool> busy;
    };
    /// The array slice path of produce(): picks a free slice of the array
    /// for @p device / @p desc (creating the array first), copies the
    /// picture into it, and hands back the slice's kept sample or none.
    [[nodiscard]] u32 produce_slice(Marshaler& m, const Picture& p, GuestAddr device, void* surface,
                                    std::optional<Pooled>& reuse, Pooled& made, std::vector<Pooled>& stale,
                                    GuestAddr& stale_array);
    [[nodiscard]] bool returned(Marshaler& m, MfSampleObject& s, const Pooled* reuse, u64 tag);
    [[nodiscard]] bool slice_free_locked(const std::set<u64>& occupied, u32 slices) const;
    /// The device section: the held handle, locked; retired handles closed after.
    [[nodiscard]] u32 produce(Marshaler& m, const Picture& p, GuestAddr manager, u64& handle, GuestAddr& sample);
    [[nodiscard]] u32 finish_sample(Marshaler& m, const Picture& p, const std::shared_ptr<MfSampleObject>& obj,
                                    const Pooled* reuse);
    void release_all(Marshaler& m, std::vector<Pooled>& list);
    void close_retired(Marshaler& m);
    [[nodiscard]] static bool zero_copy_desc(const MfTextureDesc& d);

    MfPlatManager& m_mgr;
    mutable std::mutex m_mu;
    std::condition_variable m_cv;
    GuestAddr m_manager{0};  // IMFDXGIDeviceManager*, one reference
    u64 m_handle{0};
    u32 m_out{0};
    std::multiset<u64> m_out_tags;  // tags of the samples out
    u64 m_wake{0};  // bumped by cancel_waits / detach
    bool m_busy{false};  // a device section is using m_manager / m_handle
    bool m_reopened{false};  // a device section reopened the handle (D7)
    /// Managers (one reference each) and handles a SET_D3D_MANAGER replaced
    /// while a device section used them: closed when it ends.
    std::vector<std::pair<GuestAddr, u64>> m_retired;
    std::vector<Pooled> m_pool;
    SliceArray m_array;
    /// Serialises the device sections (the held handle is one per decoder).
    std::mutex m_dev_mu;
    std::atomic<u64> m_zero_copy{0}, m_copied{0}, m_cpu{0}, m_reused{0}, m_gpu{0}, m_slice{0}, m_surface_reused{0};
};

}  // namespace vitreo::winapi::mft
