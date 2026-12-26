#pragma once

/// @file shlwapi_file_stream.hpp
/// @brief SHCreateStreamOnFileEx and the file-backed IStream behind it.

#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline shlwapi {

/// HRESULT SHCreateStreamOnFileEx(pszFile, grfMode, dwAttributes, fCreate,
/// pstmTemplate, ppstm).
void shlwapi_SHCreateStreamOnFileEx(Marshaler& m, ComCoreManager* com);
/// SHCreateStreamOnFileA (@p wide false) / SHCreateStreamOnFileW.
void shlwapi_SHCreateStreamOnFile(Marshaler& m, ComCoreManager* com, bool wide);

/// The stream object's IStream methods ("Vitreo_FileStream_*" thunks).
void add_shlwapi_file_stream_methods(DllExports& exports);

} // namespace vitreo::winapi::shlwapi
