// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file xmllite.hpp
/// @brief XmlLite.dll: CreateXmlReader, CreateXmlWriter and their input /
/// output constructors, with IXmlReader, IXmlWriter and IXmlWriterLite
/// objects projected from the host engines (xml_reader.hpp, xml_writer.hpp).
///
/// Exports and ordinals are the real DLL's (Windows 11 System32 and SysWOW64
/// xmllite.dll, ordinal base 1): 1 CreateXmlReader, 2
/// CreateXmlReaderInputWithEncodingCodePage, 3
/// CreateXmlReaderInputWithEncodingName, 4 CreateXmlWriter, 5
/// CreateXmlWriterOutputWithEncodingCodePage, 6
/// CreateXmlWriterOutputWithEncodingName; stdcall sizes from the SDK x86
/// xmllite.lib (@12 @24 @24 @12 @16 @16). Vtable layouts are generated from
/// the SDK xmllite.idl (xmllite_sdk.inc).

#include "winapi/core/thunk_registry.hpp"

#include <vitreo/common.hpp>

#include <functional>

namespace vitreo::winapi::xmllite {

/// What the guest-facing objects need from the runtime: calling guest COM
/// methods (the caller's streams, resolver and IMalloc) and guest memory for
/// the objects and the strings they hand out.
struct XmlLiteRuntime {
    std::function<u64(GuestAddr fn, const u64* args, usize count, bool is_64bit)> guest_call;
    std::function<GuestAddr(u64 size)> allocate;
    std::function<void(GuestAddr address)> free;
};
void set_xmllite_runtime(XmlLiteRuntime runtime);

/// The export table. @p registry resolves the vtable slot thunks (internal
/// exports, absent from GetProcAddress) when an object is created.
[[nodiscard]] DllExports create_xmllite_thunks(ThunkRegistry& registry);

} // namespace vitreo::winapi::xmllite
