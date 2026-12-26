// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_codec_api.hpp"

#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"

namespace vitreo::winapi::inline mft {

using namespace mft;

namespace {

// ICodecAPI slots (strmif.h).
enum : u32 {
    kIsSupported = 3, kIsModifiable, kGetParameterRange, kGetParameterValues, kGetDefaultValue, kGetValue,
    kSetValue, kRegisterForEvent, kUnregisterForEvent, kSetAllDefaults, kSetValueWithNotify,
    kSetAllDefaultsWithNotify, kGetAllSettings, kSetAllSettings, kSetAllSettingsWithNotify,
};

}  // namespace

const std::vector<MftCodecProperty>& h264_codec_properties() {
    // Defaults: mf_video_mft_probe "H264 CODECAPI_* -> ... default=...";
    // ranges: mf_m3_decoder_probe "H264 CODECAPI_* range -> 00000000 min= max= step=".
    static const std::vector<MftCodecProperty> k = {
        {CODECAPI_AVDecVideoAcceleration_H264, kVtUi4, 1, 0, 1, 1},
        {CODECAPI_AVLowLatencyMode, kVtUi4, 0, 0, 1, 1},
        {CODECAPI_AVDecNumWorkerThreads, kVtI4, 0xFFFFFFFFu, 0xFFFFFFFFu, 32, 1},
        {CODECAPI_AVDecVideoMaxCodedWidth, kVtUi4, 8192, 64, 8192, 32},
        {CODECAPI_AVDecVideoMaxCodedHeight, kVtUi4, 4320, 64, 4320, 32},
        {CODECAPI_AVDecVideoThumbnailGenerationMode, kVtUi4, 0, 0, 1, 1},
    };
    return k;
}

void mft_write_variant(Marshaler& m, GuestAddr v, u16 vt, u32 value) {
    (void)m.write_u16(v, vt);
    (void)m.write_u16(v + 2, 0);
    (void)m.write_u32(v + 4, 0);
    (void)m.write_u32(v + 8, value);
    (void)m.write_u32(v + 12, 0);
}

const MftCodecProperty* MftCodecApi::find(Marshaler& m, GuestAddr api, bool& null_api) const {
    null_api = api == 0;
    if (null_api) return nullptr;
    MfGuid g;
    if (!MfAttributeStore::read_guid(m, api, g)) {
        null_api = true;
        return nullptr;
    }
    for (const auto& p : m_props)
        if (p.key == g) return &p;
    return nullptr;
}

u32 MftCodecApi::call(u32 slot, Marshaler& m) {
    bool null_api = false;
    const MftCodecProperty* p = nullptr;
    if (slot >= kIsSupported && slot <= kSetValueWithNotify && slot != kSetAllDefaults) p = find(m, m.arg_ptr(1), null_api);
    switch (slot) {
        case kIsSupported:
            if (null_api) return kEInvalidArg;  // "H264 IsSupported(NULL) -> 80070057"
            return p ? kSOk : kENotImpl;
        case kIsModifiable:
            if (null_api) return kEInvalidArg;
            return p ? kSOk : kSFalse;  // "H264 unknown IsModifiable -> 00000001"
        case kGetParameterRange: {
            if (null_api) return kEInvalidArg;
            if (!p) return kSFalse;  // "H264 unknown GetParameterRange -> 00000001"
            const GuestAddr mn = m.arg_ptr(2), mx = m.arg_ptr(3), st = m.arg_ptr(4);
            if (mn == 0 || mx == 0 || st == 0) return kEPointer;
            mft_write_variant(m, mn, p->vt, p->min);
            mft_write_variant(m, mx, p->vt, p->max);
            mft_write_variant(m, st, p->vt, p->step);
            return kSOk;
        }
        case kGetParameterValues: {
            if (null_api) return kEInvalidArg;
            const GuestAddr values = m.arg_ptr(2), count = m.arg_ptr(3);
            if (values == 0 || count == 0) return kEPointer;
            // Every supported property is a linear range: no value list
            // ("values -> 80040310 count=0"); unknown: E_NOTIMPL.
            (void)m.write_ptr(values, 0);
            (void)m.write_u32(count, 0);
            return p ? kVfwECodecApiLinearRange : kENotImpl;
        }
        case kGetDefaultValue:
        case kGetValue: {
            if (null_api) return kEInvalidArg;
            const GuestAddr v = m.arg_ptr(2);
            if (v == 0) return kEInvalidArg;  // "GetValue(NULL) -> 80070057"
            if (!p) return kENotImpl;         // "H264 unknown GetValue -> 80004001 ...VT_EMPTY"
            const u32 value =
                slot == kGetDefaultValue ? p->default_value : m_store.get_u32(p->key).value_or(p->default_value);
            mft_write_variant(m, v, p->vt, value);
            return kSOk;
        }
        case kSetValue: {
            if (null_api) return kEInvalidArg;
            const GuestAddr v = m.arg_ptr(2);
            if (v == 0) return kEInvalidArg;  // "SetValue(NULL) -> 80070057"
            if (!p) return kENotImpl;         // "H264 unknown SetValue -> 80004001"
            const u16 vt = m.read_u16(v).value_or(0);
            if (vt != p->vt) return kEInvalidArg;  // "SetValue wrong vt 1 / VT_BOOL / VT_UI8 / VT_EMPTY -> 80070057"
            m_store.set_u32(m, p->key, m.read_u32(v + 8).value_or(0));
            return kSOk;
        }
        case kRegisterForEvent:
        case kUnregisterForEvent:
        case kSetAllDefaults:
        case kSetValueWithNotify:
        case kSetAllDefaultsWithNotify:
        case kGetAllSettings:
        case kSetAllSettings:
        case kSetAllSettingsWithNotify:
            // "RegisterForEvent(0) -> 80004001", "SetAllDefaults -> 80004001",
            // "SetValueWithNotify ... -> 80004001 count=0", "GetAllSettings -> 80004001 size=0".
            return kENotImpl;
        default:
            return kENotImpl;
    }
}

}  // namespace vitreo::winapi::mft
