// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_transform_protocol.hpp
/// @brief The interfaces the topology loader and the Media Session ask an
/// application-supplied transform for, in the recorded order.
///
/// mf_m6_session_probe "== EVR software decoder session" logs every call
/// a wrapper IMFTransform receives, once per phase (x64 == x86):
///  - resolve: QI IPersist, IPersistStorage, IPersistPropertyBag (the
///    loader, before GetAttributes / SetInputType); after the types and
///    GetOutputStreamInfo, QI IMFActivate, {0b5e1c7e-...}, {506d9f5c-...},
///    {13bc074b-...}, NOTIFY_BEGIN_STREAMING, QI IPropertyStore,
///    IMFGetService (the rate service, Learn "Implementing Rate Control"),
///    IMFQualityAdvise2, IMFQualityAdvise;
///  - first pull after Start: QI IPropertyStore, NOTIFY_START_OF_STREAM,
///    QI {6ef2a662-...}, GetOutputStreamInfo, ProcessOutput (the GetAttributes
///    and QI IMFVideoProcessorControl this phase showed before pass 22 were
///    the probe's own node naming: "swv session full topology call");
///  - Stop / Close: COMMAND_FLUSH (no START_OF_STREAM after it), QI
///    IMFGetService, QI {506d9f5c-...}, GetAttributes; no
///    NOTIFY_END_STREAMING.
/// Three of the IIDs are in none of the SDK headers (mfidl.h, mfobjects.h,
/// mftransform.h, mfapi.h); they are named here by their recorded values.
///
/// "== EVR answering decoder session" (the wrapper answers IPersist,
/// IMFQualityAdvise, IPropertyStore and IMFGetService; phases flushed at
/// display control / started / paused / stopped / closed) records the
/// success paths:
///  - IPersist answered: GetClassID, the class id becomes the node's
///    MF_TOPONODE_TRANSFORM_OBJECTID, IPersistStorage / IPersistPropertyBag
///    are not asked;
///  - IPropertyStore answered (at build and at the first pull): GetValue(
///    MFPKEY_EXATTRIBUTE_SUPPORTED) (Learn: whether the MFT copies sample
///    attributes itself);
///  - IMFGetService answered: GetService(MF_RATE_CONTROL_SERVICE,
///    IMFRateSupport) then (..., IMFRateControl) at resolution; at the
///    session's MFGetService (MR_VIDEO_RENDER_SERVICE: the transform is asked
///    before the sink); after the first output following Start
///    GetService(IID_IMFClock, IID_IMFClock) then the rate support; the rate
///    support again at Pause, after Stop's flush and at Close;
///  - IMFQualityAdvise answered (IMFQualityAdvise2 refused): QI
///    {3041c46c-...} (in no SDK header), GetQualityLevel, GetDropMode at
///    resolution, and GetQualityLevel, GetDropMode again after the first
///    output following Start;
/// "== EVR D3D aware decoder session": a wrapper reporting MF_SA_D3D_AWARE
/// (and MF_SA_D3D11_AWARE) gets exactly the calls of one that does not: no
/// MFT_MESSAGE_SET_D3D_MANAGER on an application transform node.
///
/// "== EVR unrecorded answers / property bag / clock / processor control
/// decoder session" (pass 22): IPersistStorage / IPersistPropertyBag
/// GetClassID (persist_class_id), IMFRateControl SetRate (set_transform_rate),
/// the IMFClock service's GetCorrelatedTime at Stop (transform_clock),
/// IMFQualityAdvise2 (quality_advise; the sinks' MEQualityNotify forwarded:
/// notify_quality); an answered IMFVideoProcessorControl
/// gets no call (QI, released).
///
/// "== EVR activate answering decoder session" (pass 24): a transform that
/// also answers IMFActivate gets, right after that QI,
/// GetUINT32(MF_ACTIVATE_MFT_LOCKED) (not found) and
/// SetUINT32(MF_ACTIVATE_MFT_LOCKED, 1) through it (lock_activate); the
/// rest of the session's calls are unchanged.
///
/// Still unrecorded, released unused with one `[vitreo] UNIMPLEMENTED
/// mf!IMFMediaSession: ...` line each: the {...} IIDs (in no SDK header:
/// their vtables are unknown, so no probe can answer them).

#pragma once

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_services.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "vitreo/com_iids.hpp"

#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::mftproto {

// objidl.h / oaidl.h / ocidl.h.
inline constexpr MfGuid IID_IPersist = kIID_IPersist;
inline constexpr MfGuid IID_IPersistStorage = mf_guid(0x0000010a, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
inline constexpr MfGuid IID_IPersistPropertyBag = mf_guid(0x37d84f60, 0x42cb, 0x11ce, 0x81, 0x35, 0x00, 0xaa, 0x00, 0x4b, 0xb8, 0x51);
// Recorded, in no SDK header.
inline constexpr MfGuid kIidResolve0b5e1c7e = mf_guid(0x0b5e1c7e, 0xbd76, 0x46bc, 0x89, 0x6c, 0xb2, 0xed, 0xb4, 0x0d, 0xd8, 0x03);
inline constexpr MfGuid kIidPipeline506d9f5c = mf_guid(0x506d9f5c, 0x78ea, 0x4055, 0x82, 0x74, 0x30, 0x73, 0xfb, 0x14, 0x0f, 0x3f);
inline constexpr MfGuid kIidResolve13bc074b = mf_guid(0x13bc074b, 0x1b97, 0x4059, 0xac, 0x54, 0x5c, 0x71, 0x0f, 0xc8, 0x46, 0xcc);
inline constexpr MfGuid kIidStream6ef2a662 = mf_guid(0x6ef2a662, 0x47c0, 0x4666, 0xb1, 0x3d, 0xcb, 0xb7, 0x17, 0xf2, 0xfa, 0x2c);
inline constexpr MfGuid kIidQuality3041c46c = mf_guid(0x3041c46c, 0x9a45, 0x47c7, 0x9e, 0x23, 0x9c, 0x9e, 0x1e, 0x4d, 0x4d, 0x50);
// mftransform.h MFPKEY_EXATTRIBUTE_SUPPORTED = {fmtid, pid 1}.
inline constexpr MfGuid kMfpkeyExattributeSupportedFmtid =
    mf_guid(0x456fe843, 0x3c87, 0x40c0, 0x94, 0x9d, 0x14, 0x09, 0xc9, 0x7d, 0xab, 0x2c);
inline constexpr u32 kMfpkeyExattributeSupportedPid = 1;
// objidl.h IPersist::GetClassID 3; propsys.h IPropertyStore::GetValue 5;
// mfidl.h IMFQualityAdvise GetDropMode 5, GetQualityLevel 6.
inline constexpr u32 kPersistGetClassId = 3, kPropertyStoreGetValue = 5, kQaGetDropMode = 5, kQaGetQualityLevel = 6;

/// QueryInterface @p obj for each of @p iids in order; an answer is
/// released at once and logged once per interface (see the file comment).
inline void query_recorded(MfRuntime& rt, Marshaler& m, GuestAddr obj, std::initializer_list<MfGuid> iids) {
    if (obj == 0) return;
    const GuestAddr riid = rt.task_alloc(24);
    if (riid == 0) return;
    for (const MfGuid& iid : iids) {
        if (!MfAttributeStore::write_guid(m, riid, iid)) break;
        (void)m.write_ptr(riid + 16, 0);
        const u32 hr = rt.query(m, obj, riid, riid + 16);
        const GuestAddr got = static_cast<GuestAddr>(m.read_ptr(riid + 16).value_or(0));
        if (got) (void)rt.release(m, got);
        if ((hr & 0x80000000u) || !got) continue;
        static std::mutex mu;
        static std::vector<MfGuid> said;
        std::lock_guard<std::mutex> lock(mu);
        bool seen = false;
        for (const MfGuid& s : said) seen = seen || s == iid;
        if (seen) continue;
        said.push_back(iid);
        std::fprintf(stderr,
                     "[vitreo] UNIMPLEMENTED mf!IMFMediaSession: a transform answers {%08x-%04x-%04x-...}; "
                     "the pipeline's use of it is unrecorded, released unused\n",
                     iid.data1, iid.data2, iid.data3);
    }
    rt.task_free(riid);
}

namespace detail {
inline u32 call(MfRuntime& rt, Marshaler& m, GuestAddr obj, u32 slot, std::initializer_list<u64> rest) {
    std::vector<u64> a{obj};
    a.insert(a.end(), rest.begin(), rest.end());
    return rt.call(m, obj, slot, a.data(), a.size());
}
inline GuestAddr query(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& iid) {
    if (obj == 0) return 0;
    const GuestAddr riid = rt.task_alloc(24);
    if (riid == 0) return 0;
    GuestAddr got = 0;
    if (MfAttributeStore::write_guid(m, riid, iid)) {
        (void)m.write_ptr(riid + 16, 0);
        const u32 hr = rt.query(m, obj, riid, riid + 16);
        got = static_cast<GuestAddr>(m.read_ptr(riid + 16).value_or(0));
        if ((hr & 0x80000000u) && got) {
            (void)rt.release(m, got);
            got = 0;
        }
    }
    rt.task_free(riid);
    return got;
}
inline void unrecorded_once(const char* what) {
    static std::mutex mu;
    static std::vector<std::string> said;
    std::lock_guard<std::mutex> lock(mu);
    for (const auto& s : said)
        if (s == what) return;
    said.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mf!IMFMediaSession: %s\n", what);
}
}  // namespace detail

/// mfapi.h MF_ACTIVATE_MFT_LOCKED (Learn: whether the topology loader may
/// change the transform's media types).
inline constexpr MfGuid kMF_ACTIVATE_MFT_LOCKED =
    mf_guid(0xc1f6093c, 0x7f65, 0x4fbd, 0x9e, 0x39, 0x5f, 0xae, 0xc3, 0xc4, 0xfb, 0xd7);
// mfobjects.h IMFAttributes GetUINT32 7, SetUINT32 21.
inline constexpr u32 kAttrGetUint32 = 7, kAttrSetUint32 = 21;

/// The session on a resolved application transform that answers
/// IMFActivate (recorded "swt session resolve call: QI IID_IMFActivate yes,
/// ACT GetUINT32({c1f6093c-...}) c00d36e6, ACT SetUINT32({c1f6093c-...})"):
/// MF_ACTIVATE_MFT_LOCKED is read and, unless already set, set to TRUE, so
/// the transform's types stay as resolved.
inline void lock_activate(MfRuntime& rt, Marshaler& m, GuestAddr obj) {
    const GuestAddr act = detail::query(rt, m, obj, mft::IID_IMFActivate);
    if (!act) return;
    const GuestAddr key = rt.task_alloc(24);
    if (key != 0 && MfAttributeStore::write_guid(m, key, kMF_ACTIVATE_MFT_LOCKED)) {
        (void)m.write_u32(key + 16, 0);
        const u32 hr = detail::call(rt, m, act, kAttrGetUint32, {key, key + 16});
        if ((hr & 0x80000000u) || m.read_u32(key + 16).value_or(0) == 0)
            (void)detail::call(rt, m, act, kAttrSetUint32, {key, 1});
    }
    if (key) rt.task_free(key);
    (void)rt.release(m, act);
}

/// The loader on an application transform: IPersist::GetClassID when it
/// answers IPersist (the class id for MF_TOPONODE_TRANSFORM_OBJECTID),
/// otherwise QI IPersistStorage, IPersistPropertyBag (recorded, see above).
inline std::optional<MfGuid> persist_class_id(MfRuntime& rt, Marshaler& m, GuestAddr obj) {
    if (const GuestAddr p = detail::query(rt, m, obj, IID_IPersist)) {
        std::optional<MfGuid> id;
        if (const GuestAddr out = rt.task_alloc(16)) {
            MfGuid g{};
            if (!(detail::call(rt, m, p, kPersistGetClassId, {out}) & 0x80000000u) &&
                MfAttributeStore::read_guid(m, out, g))
                id = g;
            rt.task_free(out);
        }
        (void)rt.release(m, p);
        return id;
    }
    // Recorded "== EVR unrecorded answers / property bag decoder session":
    // IPersist refused, the class id comes from IPersistStorage's
    // GetClassID (IPersistPropertyBag then not asked), else from
    // IPersistPropertyBag's (both derive from IPersist: GetClassID 3).
    for (const MfGuid& iid : {IID_IPersistStorage, IID_IPersistPropertyBag}) {
        const GuestAddr p = detail::query(rt, m, obj, iid);
        if (!p) continue;
        std::optional<MfGuid> id;
        if (const GuestAddr out = rt.task_alloc(16)) {
            MfGuid g{};
            if (!(detail::call(rt, m, p, kPersistGetClassId, {out}) & 0x80000000u) &&
                MfAttributeStore::read_guid(m, out, g))
                id = g;
            rt.task_free(out);
        }
        (void)rt.release(m, p);
        return id;
    }
    return std::nullopt;
}

/// MFPKEY_EXATTRIBUTE_SUPPORTED through IPropertyStore (Learn
/// "MFPKEY_EXATTRIBUTE_SUPPORTED property": VT_BOOL VARIANT_TRUE when the MFT
/// copies sample attributes itself; no IPropertyStore, no value or another
/// type: VARIANT_FALSE, the session copies them).
inline bool exattribute_supported(MfRuntime& rt, Marshaler& m, GuestAddr obj) {
    const GuestAddr ps = detail::query(rt, m, obj, mft::IID_IPropertyStore);
    if (!ps) return false;
    bool yes = false;
    // PROPERTYKEY (20 bytes) then a PROPVARIANT (24 bytes covers x64).
    if (const GuestAddr k = rt.task_alloc(48)) {
        const GuestAddr pv = k + 24;
        for (u32 i = 0; i < 24; i += 4) (void)m.write_u32(pv + i, 0);
        if (MfAttributeStore::write_guid(m, k, kMfpkeyExattributeSupportedFmtid) &&
            m.write_u32(k + 16, kMfpkeyExattributeSupportedPid).is_ok() &&
            !(detail::call(rt, m, ps, kPropertyStoreGetValue, {k, pv}) & 0x80000000u)) {
            const u16 vt = static_cast<u16>(m.read_u32(pv).value_or(0) & 0xFFFFu);
            constexpr u16 kVtBool = 11;
            yes = vt == kVtBool && static_cast<u16>(m.read_u32(pv + 8).value_or(0) & 0xFFFFu) == 0xFFFFu;
            if (vt != kVtBool && rt.services.prop_variant_clear) (void)rt.services.prop_variant_clear(m, pv);
        }
        rt.task_free(k);
    }
    (void)rt.release(m, ps);
    return yes;
}

// mfobjects.h IMFAttributes (IMFSample derives from it): GetItem 3,
// SetItem 18, CopyAllItems 32; mferror.h MF_E_ATTRIBUTENOTFOUND.
inline constexpr u32 kAttrGetItem = 3, kAttrSetItem = 18, kAttrCopyAllItems = 32;
inline constexpr u32 kMfEAttributeNotFound = 0xC00D36E6u;

/// The session's side of MFPKEY_EXATTRIBUTE_SUPPORTED (Learn: when it is
/// VARIANT_FALSE the Media Session copies the input sample attributes to a
/// synchronous MFT's output samples, without overwriting attributes the MFT
/// set). "== Session attribute copy" (x64 == x86; no IPropertyStore, an
/// empty store and VARIANT_FALSE copy, VARIANT_TRUE does not) records which
/// input feeds which output: the attributes of the LAST input the transform
/// accepted go to its NEXT output only (an H.264 decoder that took 24
/// inputs before its first output: output 1 carries input 24's
/// attributes, outputs 2..12 none); a key the output already has keeps the
/// transform's value. Flushed inputs feed no output (the engine forgets
/// them at a flush).
///
/// After ProcessInput accepted @p in: its attributes into @p store (a
/// Vitreo attribute store, CopyAllItems replacing what it held). True when
/// they are owed to the next output.
inline bool snapshot_input_attributes(MfRuntime& rt, Marshaler& m, GuestAddr in, GuestAddr store) {
    if (!in || !store) return false;
    return !(detail::call(rt, m, in, kAttrCopyAllItems, {store}) & 0x80000000u);
}

/// After ProcessOutput gave @p out: every item of @p store that @p out
/// lacks (GetItem(key, NULL) == MF_E_ATTRIBUTENOTFOUND) is set on it.
inline void copy_input_attributes(MfRuntime& rt, Marshaler& m, GuestAddr store, GuestAddr out) {
    if (!store || !out) return;
    u32 h = 0;
    const auto items = MfAttributeStore::read_any(rt, m, store, h);
    if (!items || items->empty()) return;
    // A GUID (16) then a PROPVARIANT (24 covers x64).
    const GuestAddr k = rt.task_alloc(48);
    if (!k) return;
    const GuestAddr pv = k + 24;
    for (const auto& it : *items) {
        if (!MfAttributeStore::write_guid(m, k, it.key)) break;
        if (detail::call(rt, m, out, kAttrGetItem, {k, 0}) != kMfEAttributeNotFound) continue;
        for (u32 i = 0; i < 24; i += 4) (void)m.write_u32(pv + i, 0);
        if (MfAttributeStore::write_propvariant(rt, m, pv, it) & 0x80000000u) continue;
        (void)detail::call(rt, m, out, kAttrSetItem, {k, pv});
        if (rt.services.prop_variant_clear) (void)rt.services.prop_variant_clear(m, pv);
    }
    rt.task_free(k);
}

/// GetQualityLevel and GetDropMode on an IMFQualityAdvise (the values are
/// read, as recorded; the session's quality manager here never degrades:
/// mf_quality_manager.hpp).
inline void read_quality(MfRuntime& rt, Marshaler& m, GuestAddr qa) {
    if (!qa) return;
    if (const GuestAddr v = rt.task_alloc(8)) {
        (void)detail::call(rt, m, qa, kQaGetQualityLevel, {v});
        (void)detail::call(rt, m, qa, kQaGetDropMode, {v + 4});
        rt.task_free(v);
    }
}

/// The resolution's quality protocol: QI IMFQualityAdvise2, else
/// IMFQualityAdvise; the answer (IMFQualityAdvise2 derives from
/// IMFQualityAdvise: no second QI, recorded "swm session resolve call: QI
/// IID_IMFQualityAdvise2 yes, QI {3041c46c-...} no, QA GetQualityLevel, QA
/// GetDropMode") is asked QI {3041c46c-...}, GetQualityLevel and
/// GetDropMode and returned (one reference) for the session to read again;
/// @p v2 says which. Recorded but not implemented: the quality manager's
/// IMFQualityAdvise2::NotifyQualityEvent(MEQualityNotify) calls (see
/// notify_quality).
inline GuestAddr quality_advise(MfRuntime& rt, Marshaler& m, GuestAddr obj, bool* v2 = nullptr) {
    GuestAddr qa = detail::query(rt, m, obj, mft::IID_IMFQualityAdvise2);
    if (v2) *v2 = qa != 0;
    if (!qa) qa = detail::query(rt, m, obj, mft::IID_IMFQualityAdvise);
    if (!qa) return 0;
    query_recorded(rt, m, obj, {kIidQuality3041c46c});
    read_quality(rt, m, qa);
    return qa;
}

/// The standard quality manager's forward of a sink's MEQualityNotify to a
/// transform answering IMFQualityAdvise2 (Learn MEQualityNotify: "raised by
/// some pipeline components", VT_I8, extended type
/// MF_QUALITY_NOTIFY_PROCESSING_LATENCY or MF_QUALITY_NOTIFY_SAMPLE_LAG;
/// IMFQualityAdvise2::NotifyQualityEvent(pEvent, pdwFlags), slot 8).
/// Recorded "== EVR unrecorded answers decoder session" and "== EVR
/// quality values decoder session" (x64 == x86): NotifyQualityEvent(
/// MEQualityNotify) status 0, VT_I8, no attributes; PROCESSING_LATENCY once
/// per EVR mixer output, 0 for the preroll frame (the clock not running),
/// a few hundred microseconds after; SAMPLE_LAG once per presented frame,
/// a few milliseconds early or late: the EVR presenter's
/// EC_PROCESSING_LATENCY / EC_SAMPLE_LATENCY values (Learn "How to Write
/// an EVR Presenter", == EVR event sink), delivered after the output that
/// caused them (not inline: "qval" rows). The answer's flags
/// (MF_QUALITY_ADVISE_FLAGS) are read and not acted upon: no recorded run
/// set one.
inline constexpr u32 kQa2NotifyQualityEvent = 8;
inline void notify_quality(MfRuntime& rt, Marshaler& m, GuestAddr qa2, GuestAddr event) {
    if (!qa2 || !event) return;
    if (const GuestAddr f = rt.task_alloc(4)) {
        (void)m.write_u32(f, 0);
        (void)detail::call(rt, m, qa2, kQa2NotifyQualityEvent, {event, f});
        rt.task_free(f);
    }
}

/// The transform's IMFRateControl at resolution: recorded "swm session
/// resolve call: GS GetService(MF_RATE_CONTROL_SERVICE,IID_IMFRateControl)
/// 00000000, RC SetRate(0,1)" (the session's rate, 1.0 unthinned there),
/// then released. IMFRateControl::SetRate 3 (BOOL fThin, float flRate).
inline void set_transform_rate(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& svc, const MfGuid& iid,
                               bool thin, float rate) {
    const GuestAddr gs = detail::query(rt, m, obj, mft::IID_IMFGetService);
    if (!gs) return;
    if (const GuestAddr t = rt.task_alloc(48)) {
        (void)m.write_ptr(t + 32, 0);
        if (MfAttributeStore::write_guid(m, t, svc) && MfAttributeStore::write_guid(m, t + 16, iid)) {
            const u32 hr = detail::call(rt, m, gs, 3 /* GetService */, {t, t + 16, t + 32});
            const GuestAddr rc = static_cast<GuestAddr>(m.read_ptr(t + 32).value_or(0));
            if (!(hr & 0x80000000u) && rc) {
                u32 bits = 0;
                std::memcpy(&bits, &rate, 4);
                (void)detail::call(rt, m, rc, 3 /* SetRate */, {thin ? 1u : 0u, bits});
            }
            if (rc) (void)rt.release(m, rc);
        }
        rt.task_free(t);
    }
    (void)rt.release(m, gs);
}

/// The transform's IMFClock service, asked after the first output following
/// Start and kept (one reference; 0: none): recorded "swm/swk session
/// stopped call: CK GetCorrelatedTime(0)" before Stop's COMMAND_FLUSH, the
/// only call whether the clock answers E_NOTIMPL or S_OK (the result is
/// not used). IMFClock::GetCorrelatedTime 4 (DWORD, LONGLONG*, MFTIME*).
inline GuestAddr transform_clock(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& iid_clock) {
    const GuestAddr gs = detail::query(rt, m, obj, mft::IID_IMFGetService);
    if (!gs) return 0;
    GuestAddr ck = 0;
    if (const GuestAddr t = rt.task_alloc(48)) {
        (void)m.write_ptr(t + 32, 0);
        if (MfAttributeStore::write_guid(m, t, iid_clock) && MfAttributeStore::write_guid(m, t + 16, iid_clock)) {
            const u32 hr = detail::call(rt, m, gs, 3 /* GetService */, {t, t + 16, t + 32});
            ck = static_cast<GuestAddr>(m.read_ptr(t + 32).value_or(0));
            if ((hr & 0x80000000u) && ck) {
                (void)rt.release(m, ck);
                ck = 0;
            }
        }
        rt.task_free(t);
    }
    (void)rt.release(m, gs);
    return ck;
}
inline void clock_at_stop(MfRuntime& rt, Marshaler& m, GuestAddr ck) {
    if (!ck) return;
    if (const GuestAddr t = rt.task_alloc(16)) {
        (void)detail::call(rt, m, ck, 4 /* GetCorrelatedTime */, {0, t, t + 8});
        rt.task_free(t);
    }
}

/// IMFGetService::GetService(@p svc, @p iid) on a transform whose answer
/// the recorded pipeline asks for but whose use is unrecorded: released.
inline void ask_service(MfRuntime& rt, Marshaler& m, GuestAddr obj, const MfGuid& svc, const MfGuid& iid,
                        const char* what) {
    const GuestAddr gs = detail::query(rt, m, obj, mft::IID_IMFGetService);
    if (!gs) return;
    if (const GuestAddr t = rt.task_alloc(48)) {
        (void)m.write_ptr(t + 32, 0);
        if (MfAttributeStore::write_guid(m, t, svc) && MfAttributeStore::write_guid(m, t + 16, iid)) {
            const u32 hr = detail::call(rt, m, gs, 3 /* GetService */, {t, t + 16, t + 32});
            const GuestAddr x = static_cast<GuestAddr>(m.read_ptr(t + 32).value_or(0));
            if (x) (void)rt.release(m, x);
            if (!(hr & 0x80000000u) && x && what) detail::unrecorded_once(what);
        }
        rt.task_free(t);
    }
    (void)rt.release(m, gs);
}

}  // namespace vitreo::winapi::mftproto
