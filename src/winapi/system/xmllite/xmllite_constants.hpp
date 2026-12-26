// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file xmllite_constants.hpp
/// @brief XmlLite constants, IIDs and vtable layouts from the Windows SDK
/// (xmllite_sdk.inc is generated from xmllite.idl by
/// tools/gen_xmllite_constants.py), plus the winerror.h HRESULTs the
/// component returns.

#include <vitreo/common.hpp>
#include <vitreo/guid.hpp>

namespace vitreo::winapi::xmllite {

/// One vtable slot: the IDL method name and its x86 stdcall argument bytes.
struct XmlLiteMethod {
    const char* name;
    u16 stdcall_bytes;
};

#include "winapi/system/xmllite/xmllite_sdk.inc"

// winerror.h
inline constexpr u32 S_OK = 0x00000000u;
inline constexpr u32 S_FALSE = 0x00000001u;
inline constexpr u32 E_NOTIMPL = 0x80004001u;
inline constexpr u32 E_NOINTERFACE = 0x80004002u;
inline constexpr u32 E_POINTER = 0x80004003u;
inline constexpr u32 E_FAIL = 0x80004005u;
inline constexpr u32 E_UNEXPECTED = 0x8000FFFFu;
inline constexpr u32 E_ACCESSDENIED = 0x80070005u;
inline constexpr u32 E_OUTOFMEMORY = 0x8007000Eu;
inline constexpr u32 E_INVALIDARG = 0x80070057u;

// objidl.h / unknwn.h IIDs.
inline constexpr Guid kIID_IUnknown{0x00000000u, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
inline constexpr Guid kIID_ISequentialStream{0x0C733A30u, 0x2A1C, 0x11CE, {0xAD, 0xE5, 0x00, 0xAA, 0x00, 0x44, 0x77, 0x3D}};
inline constexpr Guid kIID_IStream{0x0000000Cu, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};

/// The private interfaces SetInput / SetOutput ask an object for before
/// ISequentialStream (recorded QueryInterface calls: "setinput-log" and
/// "setoutput-log"); XmlLite's own input/output objects answer them.
inline constexpr Guid kIID_XmlReaderInputPrivate{0x0B3CCC9Bu, 0x9214, 0x428B, {0xA2, 0xAE, 0xEF, 0x3A, 0xA8, 0x71, 0xAF, 0xDA}};
inline constexpr Guid kIID_XmlWriterOutputPrivate{0xC1131708u, 0x0F59, 0x477F, {0x93, 0x59, 0x7D, 0x33, 0x24, 0x51, 0xBC, 0x1A}};

} // namespace vitreo::winapi::xmllite
