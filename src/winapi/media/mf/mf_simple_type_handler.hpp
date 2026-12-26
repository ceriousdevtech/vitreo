// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_simple_type_handler.hpp
/// @brief mf.dll MFCreateSimpleTypeHandler, recorded on winoracle in
/// mf_m6_session_probe{64,32}.expected section == Simple type handler.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline mf {

/// MFCreateSimpleTypeHandler(IMFMediaTypeHandler** ppHandler): a handler
/// that holds one current type and offers it (recorded == Simple type
/// handler on winoracle, 64 and 32 bit alike):
///  - QI: IMFMediaTypeHandler only.
///  - GetMediaTypeCount 1 always; GetMediaTypeByIndex(0) the current type
///    (the same object; with none Windows faults AddRef'ing NULL and
///    Vitreo raises the same access violation), (1) MF_E_NO_MORE_TYPES.
///  - GetCurrentMediaType S_OK with NULL when none; GetMajorType
///    MF_E_NOT_INITIALIZED with none, MF_E_ATTRIBUTENOTFOUND for a type
///    without MF_MT_MAJOR_TYPE. SetCurrentMediaType takes any type.
///  - IsMediaTypeSupported: MF_E_UNEXPECTED with no current type (closest
///    untouched); else S_OK when every attribute of the current type is in
///    the candidate with the same value (extra ones allowed), E_FAIL
///    otherwise, the closest out set to NULL either way; a NULL candidate
///    faults (access violation).
[[nodiscard]] u32 mf_create_simple_type_handler(MfPlatManager& mgr, Marshaler& m, GuestAddr out);

}  // namespace vitreo::winapi::mf
