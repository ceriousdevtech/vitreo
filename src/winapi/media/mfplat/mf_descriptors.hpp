// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_descriptors.hpp
/// @brief IMFStreamDescriptor + IMFMediaTypeHandler (MFCreateStreamDescriptor)
/// and IMFPresentationDescriptor (MFCreatePresentationDescriptor,
/// MFSerializePresentationDescriptor, MFDeserializePresentationDescriptor).
///
/// Contract sources: Learn IMFStreamDescriptor, IMFMediaTypeHandler,
/// IMFPresentationDescriptor, MFCreateStreamDescriptor,
/// MFCreatePresentationDescriptor, MFSerializePresentationDescriptor (the
/// blob is opaque), "Presentation Descriptors"; recordings
/// mf_platform_probe{64,32}.expected sections "IMFStreamDescriptor",
/// "IMFMediaTypeHandler" and "IMFPresentationDescriptor" (the stream
/// descriptor IS its media type handler: one object answering both
/// interfaces; no types is E_INVALIDARG; any type may become current;
/// streams start deselected; a clone shares the stream descriptors).

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"

#include <memory>
#include <mutex>
#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfStreamDescriptorObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::StreamDescriptor;
    MfStreamDescriptorObject(MfRuntime& rt, u32 id, std::vector<GuestAddr> types)
        : MfAttributeObject(rt), m_id(id), m_types(std::move(types)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    [[nodiscard]] u32 id() const { return m_id; }
    [[nodiscard]] std::vector<GuestAddr> types() const;
    [[nodiscard]] GuestAddr current() const;
    /// Make @p type current, taking over a reference the caller holds.
    void adopt_current(GuestAddr type) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_current = type;
    }

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::StreamDescriptor; }

private:
    [[nodiscard]] u64 call_handler(u32 slot, Marshaler& m);
    u32 m_id;
    mutable std::mutex m_mutex;
    std::vector<GuestAddr> m_types;  // each AddRef'd
    GuestAddr m_current{0};          // AddRef'd
};

class MfPresentationDescriptorObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::PresentationDescriptor;
    struct Stream {
        GuestAddr sd{0};  // AddRef'd
        bool selected{false};
    };
    MfPresentationDescriptorObject(MfRuntime& rt, std::vector<Stream> streams)
        : MfAttributeObject(rt), m_streams(std::move(streams)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;
    [[nodiscard]] std::vector<Stream> streams() const;

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::PresentationDescriptor; }

private:
    mutable std::mutex m_mutex;
    std::vector<Stream> m_streams;
};

class MfDescriptors {
public:
    explicit MfDescriptors(MfRuntime& rt) : m_rt(rt) {}
    /// MFCreateStreamDescriptor(dwStreamIdentifier, cMediaTypes, apMediaTypes, ppDescriptor).
    [[nodiscard]] u32 create_stream_descriptor(Marshaler& m, u32 id, u32 count, GuestAddr types, GuestAddr out);
    /// MFCreatePresentationDescriptor(cStreamDescriptors, apStreamDescriptors, ppPD).
    [[nodiscard]] u32 create_presentation_descriptor(Marshaler& m, u32 count, GuestAddr sds, GuestAddr out);
    /// MFSerializePresentationDescriptor(pPD, pcbData, ppbData): CoTaskMem blob.
    [[nodiscard]] u32 serialize(Marshaler& m, GuestAddr pd, GuestAddr cb_out, GuestAddr data_out);
    /// MFDeserializePresentationDescriptor(cbData, pbData, ppPD).
    [[nodiscard]] u32 deserialize(Marshaler& m, u32 cb, GuestAddr data, GuestAddr out);

private:
    MfRuntime& m_rt;
};

} // namespace vitreo::winapi::mfplat
