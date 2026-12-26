// SPDX-License-Identifier: LGPL-2.1-only

/// @file mft_codec_api.hpp
/// @brief ICodecAPI on the built-in decoders: the property table and the 15
/// methods, over the decoder's GetAttributes store (one state: the
/// recorded "codecapi mirrors attributes" rows show a SetValue visible
/// through IMFAttributes::GetUINT32 and an IMFAttributes::SetUINT32 visible
/// through GetValue).
///
/// Contract sources: Learn ICodecAPI (every method), strmif.h (vtable:
/// SetAllDefaultsWithNotify(GUID** ChangedParam, ULONG* ChangedParamCount)),
/// codecapi.h (property GUIDs and VARIANT types), vfwmsgs.h
/// (VFW_E_CODECAPI_LINEAR_RANGE); recordings mf_video_mft_probe
/// "H264 CODECAPI_*" and mf_m3_decoder_probe "== CodecAPI":
///   - a supported property: IsSupported / IsModifiable S_OK, ranges as
///     listed, GetParameterValues VFW_E_CODECAPI_LINEAR_RANGE with count 0;
///     SetValue stores any value of the property's VARIANT type (no range
///     check: "SetValue 100000 -> 00000000 then GetValue ...:100000"), any
///     other type is E_INVALIDARG with the value unchanged;
///   - any other GUID: IsSupported / Get* / SetValue E_NOTIMPL, IsModifiable
///     and GetParameterRange S_FALSE;
///   - NULL GUID or VARIANT pointers: E_INVALIDARG;
///   - RegisterForEvent, UnregisterForEvent, SetAllDefaults, the *WithNotify
///     methods and the *AllSettings methods: E_NOTIMPL, outputs untouched.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"

#include <optional>
#include <vector>

namespace vitreo::winapi::inline mft {

struct MftCodecProperty {
    MfGuid key;
    u16 vt;  // VT_UI4 or VT_I4
    u32 default_value;
    u32 min, max, step;  // the recorded GetParameterRange values (two's complement for VT_I4)
};

/// The H.264 decoder's six properties ("== CodecAPI ... range").
[[nodiscard]] const std::vector<MftCodecProperty>& h264_codec_properties();

class MftCodecApi {
public:
    MftCodecApi(MfAttributeStore& store, const std::vector<MftCodecProperty>& props) : m_store(store), m_props(props) {}
    /// ICodecAPI slot @p slot (3..17); arg 0 is the interface.
    [[nodiscard]] u32 call(u32 slot, Marshaler& m);

private:
    [[nodiscard]] const MftCodecProperty* find(Marshaler& m, GuestAddr api, bool& null_api) const;
    MfAttributeStore& m_store;
    const std::vector<MftCodecProperty>& m_props;
};

/// VARIANT (oaidl.h): vt at 0, the value at 8 (16 bytes on x86, 24 on x64).
void mft_write_variant(Marshaler& m, GuestAddr v, u16 vt, u32 value);

}  // namespace vitreo::winapi::mft
