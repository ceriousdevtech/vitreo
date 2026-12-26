// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_samples.hpp
/// @brief IMFSample (MFCreateSample) and IMFTrackedSample
/// (MFCreateTrackedSample).
///
/// Contract sources: Learn IMFSample::* , IMFTrackedSample::SetAllocator,
/// MFCreateSample, MFCreateTrackedSample, "Sample Attributes"; recordings
/// mf_core_probe{64,32}.expected sections "IMFSample" and
/// "IMFTrackedSample" (tools/oracle_probe/mf_core_probe.c).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfSampleObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::Sample;
    /// Puts the allocator callback of a tracked sample whose last reference
    /// went away (MfWorkQueues, through MfPlatManager): an async result with
    /// object = the sample, the state and the callback on the standard
    /// queue. Returns true when the item was queued (the result now holds a
    /// reference on the sample).
    using AllocatorRelease = std::function<bool(Marshaler& m, GuestAddr sample, GuestAddr callback,
                                                GuestAddr state)>;

    MfSampleObject(MfRuntime& rt, MfBuffers& buffers, bool tracked, AllocatorRelease* on_release)
        : MfAttributeObject(rt), m_buffers(buffers), m_tracked(tracked), m_on_release(on_release) {}
    [[nodiscard]] bool is_kind(MfKind k) const override {
        return k == kKind || MfAttributeObject::is_kind(k);
    }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    [[nodiscard]] bool on_last_release(Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    // ---- host access (samples built by sources and transforms, M2+) -------
    [[nodiscard]] std::vector<GuestAddr> buffers() const;
    void add_buffer(Marshaler& m, GuestAddr buffer);
    [[nodiscard]] std::optional<i64> sample_time() const;
    [[nodiscard]] std::optional<i64> sample_duration() const;
    void set_sample_time(i64 t);
    void set_sample_duration(i64 d);
    /// IMFSample::GetSampleFlags / SetSampleFlags from the host.
    [[nodiscard]] u32 sample_flags() const;
    void set_sample_flags(u32 f);
    [[nodiscard]] u32 total_length(Marshaler& m, u32& total);
    /// IMFTrackedSample::SetAllocator from the host (the video sample
    /// allocator): same rules as the guest call.
    [[nodiscard]] u32 set_allocator(Marshaler& m, GuestAddr callback, GuestAddr state);
    /// A host owner's return hook in place of an IMFAsyncCallback (a
    /// decoder's provided samples, whose owner is never guest code): run on
    /// the releasing thread when the last reference goes, consumed like the
    /// SetAllocator callback (and, like it, a later SetAllocator is refused
    /// while it is set). The hook returns true when it took a reference on
    /// the sample (kept for reuse); false lets the sample go.
    using HostReturn = std::function<bool(Marshaler& m, MfSampleObject& self)>;
    [[nodiscard]] u32 set_host_return(HostReturn hook);
    /// A recycled sample (video sample allocator, recorded "recycled sample:
    /// probe key c00d36e6 time c00d36c8"): no attributes, no time, duration
    /// or flags; the buffers stay.
    void reset_for_reuse(Marshaler& m);
    /// evr.dll's video samples (MFCreateVideoSampleFromSurface, the D3D9
    /// sample allocator) also answer IMFDesiredSample (evr.h; recorded
    /// "sample from NULL interfaces: ... IID_IMFDesiredSample"). Called
    /// before the sample is handed out.
    void enable_desired_sample() { m_desired_iface = true; }
    /// IMFDesiredSample's desired time and duration, if set.
    [[nodiscard]] std::optional<std::pair<i64, i64>> desired_time() const;

    // ---- MFCombineSamples / MFSplitSample (mfapi.h; mf_m7_more_probe) -------
    /// One sample merged in by MFCombineSamples: its time, duration and how
    /// many of this sample's buffers (in order) came from it.
    struct Part {
        i64 time{0};
        i64 duration{0};
        usize buffers{0};
    };
    /// Appends every buffer of @p from as one more part (its buffers move:
    /// "combine keeps y: y: buffers=0 ... time=100000 duration=100000") and
    /// adds its duration to this sample's ("combined: ... duration=200000",
    /// also across a gap). The caller checked both have a time and duration.
    void absorb(MfSampleObject& from);
    /// The parts of a combined sample (two or more), else 0. A buffer list
    /// changed since the last combine (AddBuffer, RemoveBuffer...) ends it.
    [[nodiscard]] usize part_count() const;
    /// Splits a combined sample: this sample keeps the first part's buffers,
    /// time and duration ("after split: buffers=1 length=10 time=0
    /// duration=100000"); the other parts come back in order.
    [[nodiscard]] std::vector<std::pair<Part, std::vector<GuestAddr>>> take_parts();

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::Sample; }

private:
    [[nodiscard]] u64 call_sample(u32 slot, Marshaler& m);
    MfBuffers& m_buffers;
    bool m_tracked;
    AllocatorRelease* m_on_release;
    mutable std::mutex m_mutex;
    std::vector<GuestAddr> m_list;
    std::vector<Part> m_parts;  ///< MFCombineSamples record (valid while it covers m_list)
    std::optional<i64> m_time;
    std::optional<i64> m_duration;
    u32 m_flags{0};
    GuestAddr m_alloc_cb{0};
    GuestAddr m_alloc_state{0};
    HostReturn m_host_return;
    bool m_desired_iface{false};
    std::optional<std::pair<i64, i64>> m_desired;
};

class MfSamples {
public:
    /// @p on_release hands a tracked sample to its allocator callback (a
    /// result on a work queue); required, so no tracked sample can exist
    /// whose allocator callback would be dropped (Learn
    /// IMFTrackedSample::SetAllocator: invoked when the last reference goes).
    MfSamples(MfRuntime& rt, MfBuffers& buffers, MfSampleObject::AllocatorRelease on_release)
        : m_rt(rt), m_buffers(buffers), m_release(std::move(on_release)) {}
    /// MFCreateSample(IMFSample**).
    [[nodiscard]] u32 create(Marshaler& m, GuestAddr out);
    /// MFCreateTrackedSample(IMFTrackedSample**).
    [[nodiscard]] u32 create_tracked(Marshaler& m, GuestAddr out);
    /// A tracked sample for a host component (one reference, no out cell).
    [[nodiscard]] std::shared_ptr<MfSampleObject> create_tracked_host(Marshaler& m);
    [[nodiscard]] std::shared_ptr<MfSampleObject> find(GuestAddr cell) const {
        return m_rt.table.find_as<MfSampleObject>(cell);
    }

private:
    MfRuntime& m_rt;
    MfBuffers& m_buffers;
    MfSampleObject::AllocatorRelease m_release;
};

} // namespace vitreo::winapi::mfplat
