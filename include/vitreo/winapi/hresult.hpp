#pragma once
/// @file hresult.hpp
/// @brief The common HRESULT values, one definition for every module.
///
/// Values are the Windows SDK winerror.h ones. A module that wants a name
/// in its own namespace takes it with a using-declaration:
///
///     using hresult::E_INVALIDARG;
///
/// The type is u32 because guest return values travel as u32; compare
/// against a signed HRESULT only after converting it.

#include <vitreo/types.hpp>

namespace vitreo::winapi::hresult {

inline constexpr u32 S_OK           = 0x00000000u;
inline constexpr u32 S_FALSE        = 0x00000001u;
inline constexpr u32 E_NOTIMPL      = 0x80004001u;
inline constexpr u32 E_NOINTERFACE  = 0x80004002u;
inline constexpr u32 E_POINTER      = 0x80004003u;
inline constexpr u32 E_ABORT        = 0x80004004u;
inline constexpr u32 E_FAIL         = 0x80004005u;
inline constexpr u32 E_UNEXPECTED   = 0x8000FFFFu;
inline constexpr u32 E_ACCESSDENIED = 0x80070005u;
inline constexpr u32 E_HANDLE       = 0x80070006u;
inline constexpr u32 E_OUTOFMEMORY  = 0x8007000Eu;
inline constexpr u32 E_INVALIDARG   = 0x80070057u;
inline constexpr u32 DXGI_ERROR_INVALID_CALL = 0x887A0001u;
inline constexpr u32 DXGI_ERROR_NOT_FOUND = 0x887A0002u;
inline constexpr u32 DXGI_ERROR_MORE_DATA = 0x887A0003u;
inline constexpr u32 DXGI_ERROR_UNSUPPORTED = 0x887A0004u;
inline constexpr u32 DXGI_ERROR_FRAME_STATISTICS_DISJOINT = 0x887A000Bu;
inline constexpr u32 DXGI_ERROR_NOT_CURRENTLY_AVAILABLE = 0x887A0022u;
inline constexpr u32 DXGI_ERROR_SDK_COMPONENT_MISSING = 0x887A002Du;
inline constexpr u32 DXGI_STATUS_OCCLUDED = 0x087A0001u;
inline constexpr u32 DXGI_STATUS_MODE_CHANGE_IN_PROGRESS = 0x087A0008u;

} // namespace vitreo::winapi::hresult
