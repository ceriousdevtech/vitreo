// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_mux_stream.hpp
/// @brief MFCreateMuxStreamAttributes / MediaType / Sample (mfapi.h,
/// NTDDI_WIN10_RS2) and the mfobjects.h IMFMuxStreamAttributesManager,
/// IMFMuxStreamMediaTypeManager and IMFMuxStreamSampleManager behind them.
///
/// Recorded on winoracle-gpu (mf_m7_inventory_b_probe "== M7 inventory B" /
/// "B2"; first rows mf_m7_probe "== M7 factory inventory"):
///  - each factory takes an IMFCollection of IMFAttributes / IMFMediaType /
///    IMFSample, keeps a reference to every element (GetAttributes(0) is the
///    element itself, a change to it shows, emptying the collection later
///    keeps the count); NULL collection E_INVALIDARG, an element answering
///    another interface E_NOINTERFACE, a NULL element E_UNEXPECTED;
///  - the attributes hold one item, {6ea542b0-...} = the manager; the type
///    {13c78fb5-...} = the manager then MF_MT_MAJOR_TYPE =
///    MFMediaType_MultiplexedFrames; the sample {8dcdee79-...} = the
///    manager, one 8-byte memory buffer (current length 8, contents
///    unspecified: Windows leaves them uninitialised), the smallest sample
///    time of the elements that have one (none: no time), the largest
///    duration (0 when none), flags 0;
///  - Get*(index) beyond the count: MF_E_INVALIDSTREAMNUMBER with *pp NULL;
///    a NULL out pointer E_INVALIDARG;
///  - the type manager's stream configurations are a sorted set of masks
///    within (1 << count) - 1: Add of a present mask S_FALSE, of a mask with
///    other bits MF_E_INVALIDREQUEST, 0 allowed; Remove of an absent mask
///    S_FALSE; GetStreamConfiguration beyond the count MF_E_INVALIDINDEX
///    with *mask 0;
///  - the sample manager's GetStreamConfiguration is (1 << count) - 1.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mfplat {

class MfPlatManager;

enum class MfMuxKind : u8 { Attributes, MediaType, Sample };

/// The factory: @p collection's elements into a new object at @p out.
[[nodiscard]] u32 mf_create_mux_stream(MfPlatManager& mgr, Marshaler& m, MfMuxKind kind, GuestAddr collection,
                                       GuestAddr out);

}  // namespace vitreo::winapi::mfplat
