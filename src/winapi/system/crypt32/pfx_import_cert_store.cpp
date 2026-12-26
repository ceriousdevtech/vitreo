// SPDX-License-Identifier: LGPL-2.1-only

/// @file pfx_import_cert_store.cpp
/// @brief CRYPT32.dll PFXImportCertStore (PKCS#12 import is not implemented).

#include "crypt32.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "x509_parse.hpp"
#include "guest_block.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "ipc/ipc_gate.hpp"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <Security/Security.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CommonCrypto/CommonDigest.h>
#endif

namespace vitreo::winapi::inline crypt32 {

// PFXImportCertStore: PKCS#12 import needs private-key storage.
u32 Crypt32Manager::pfx_import_cert_store() {
    crypt32::report_unimplemented("crypt32!PFXImportCertStore", "PKCS#12 import");
    set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    return 0;
}

} // namespace vitreo::winapi::crypt32
