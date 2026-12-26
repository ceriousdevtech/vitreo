// SPDX-License-Identifier: LGPL-2.1-only

/// @file mfreadwrite_exports.hpp
/// @brief the staged mfreadwrite.dll exports (MFCreateSourceReaderFromURL /
/// FromByteStream / FromMediaSource) and the read/write class factory
/// (IMFReadWriteClassFactory, CLSID_MFReadWriteClassFactory). Reached only from ctest
/// while the gate is off: the live mfreadwrite table keeps today's refusals.
///
/// Contract sources: Learn MFCreateSourceReaderFromURL,
/// MFCreateSourceReaderFromByteStream, MFCreateSourceReaderFromMediaSource,
/// IMFReadWriteClassFactory (CreateInstanceFromURL / CreateInstanceFromObject),
/// "Source Reader" (the reader made from a URL or byte stream owns its
/// source); x86 stdcall bytes from mf_export_table.inc (the SDK import
/// libraries); rows of mf_reader_probe "== Reader creation" and
/// mf_m5_source_probe "== Class factories" / "== Reader more"
/// ("-- byte stream references").

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"

namespace vitreo::winapi::inline mfreadwrite {

[[nodiscard]] DllExports create_mfreadwrite_exports(MfPlatManager& mgr);

/// The three creation functions' host halves (the exports and the class
/// factory share them). @p out receives the IMFSourceReader (0 on failure).
[[nodiscard]] u32 mf_source_reader_from_url(MfPlatManager& mgr, Marshaler& m, GuestAddr url, GuestAddr attributes,
                                            GuestAddr& out);
[[nodiscard]] u32 mf_source_reader_from_byte_stream(MfPlatManager& mgr, Marshaler& m, GuestAddr byte_stream,
                                                    GuestAddr attributes, GuestAddr& out);
[[nodiscard]] u32 mf_source_reader_from_media_source(MfPlatManager& mgr, Marshaler& m, GuestAddr source,
                                                     GuestAddr attributes, GuestAddr& out);

/// A new IMFReadWriteClassFactory (one reference).
[[nodiscard]] GuestAddr mf_new_read_write_class_factory(MfPlatManager& mgr, Marshaler& m);

}  // namespace vitreo::winapi::mfreadwrite
