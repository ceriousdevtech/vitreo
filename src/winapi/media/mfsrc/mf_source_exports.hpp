// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_source_exports.hpp
/// @brief the staged mfplat source exports (the source resolver, local
/// handler registration, the supported scheme / MIME lists) and the source
/// class factory. Reached only from ctest while the gate is off: the live mfplat table
/// keeps today's refusals.
///
/// Contract sources: Learn MFCreateSourceResolver,
/// MFRegisterLocalSchemeHandler, MFRegisterLocalByteStreamHandler,
/// MFGetSupportedSchemes, MFGetSupportedMimeTypes (a VT_VECTOR | VT_LPWSTR
/// PROPVARIANT the caller clears with PropVariantClear); x86 stdcall bytes
/// in mf_export_table.inc; rows of mf_m5_source_probe "== Supported lists",
/// "== Local handlers", "== Class factories".

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"

#include <string>
#include <vector>

namespace vitreo::winapi::inline mfsrc {

[[nodiscard]] DllExports create_mfplat_source_exports(MfPlatManager& mgr);

/// The scheme / MIME lists Vitreo answers: its built-in handlers' names
/// plus the local registrations.
[[nodiscard]] std::vector<std::u16string> mf_supported_schemes(MfPlatManager& mgr);
[[nodiscard]] std::vector<std::u16string> mf_supported_mime_types(MfPlatManager& mgr);

/// DllGetClassObject's part for the source, read/write and converter
/// classes: an IClassFactory for CLSID_MFReadWriteClassFactory
/// (mfreadwrite.dll), CLSID_VideoProcessorMFT, CLSID_CColorConvertDMO and
/// CLSID_CResamplerMediaObject (recorded "== Class factories" InprocServer32
/// rows). CLSID_MFSourceResolver is not a registered class on Windows
/// (recorded "CoCreateInstance(CLSID_MFSourceResolver, IMFSourceResolver)
/// -> 80040154"), so no factory is served for it: CLASS_E_CLASSNOTAVAILABLE,
/// *ppv NULL, as for any other CLSID this component does not serve.
[[nodiscard]] u32 mf_source_class_factory(MfPlatManager& mgr, Marshaler& m, const MfGuid& clsid, const MfGuid& iid,
                                          GuestAddr out);

/// An IClassFactory over a host transform class
/// (MfTransformRegistry::host_class: the built-in decoders and converters)
/// for @p iid into @p out; CLASS_E_CLASSNOTAVAILABLE with *out NULL when no
/// host class is registered for @p clsid.
[[nodiscard]] u32 mf_host_transform_class_factory(MfPlatManager& mgr, Marshaler& m, const MfGuid& clsid,
                                                  const MfGuid& iid, GuestAddr out);

}  // namespace vitreo::winapi::mfsrc
