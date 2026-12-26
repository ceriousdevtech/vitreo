// SPDX-License-Identifier: LGPL-2.1-only

/// @file decrypt_file_exports.cpp
/// @brief advapi32!DecryptFileA/W.
///
/// Registration order is ABI-visible: thunk addresses follow entries[] order
/// and the by-name table keeps the last of any duplicate names. The call order
/// lives in security_registration.cpp; this file only supplies registrations.

#include "capsule/vfs/vfs.hpp"
#include "winapi/advapi32/security/security_exports.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <memory>
#include <string>
#include <utility>

namespace vitreo::winapi::inline advapi32 {

namespace {

/// The capsule VFS pointer add_decrypt_file_exports received (held by value;
/// it may be null).
struct DecryptFileCtx {
    capsule::Vfs* vfs;
};

// BOOL DecryptFileA/W(LPCTSTR lpFileName, DWORD dwReserved)
// Microsoft Learn: succeeds (nonzero) when the file is not encrypted.
// Vitreo has no EFS; unencrypted capsule files therefore succeed. Missing
// paths still fail with ERROR_FILE_NOT_FOUND when a VFS is wired.
void decrypt_file(Marshaler& m, bool ansi, capsule::Vfs* const vfs) {
    const GuestAddr path_ptr = m.arg_ptr(0);
    const u32 reserved = static_cast<u32>(m.arg(1));
    if (path_ptr == 0 || reserved != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (vfs != nullptr) {
        std::string path;
        if (ansi) {
            auto r = m.read_ansi_string(path_ptr);
            if (r.is_err()) {
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                m.set_return(0);
                return;
            }
            path = std::move(r.value());
        } else {
            auto r = m.read_wide_string(path_ptr);
            if (r.is_err()) {
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                m.set_return(0);
                return;
            }
            path = std::move(r.value());
        }
        if (vfs->stat(path).is_err()) {
            set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
            m.set_return(0);
            return;
        }
    }
    m.set_return(1); // TRUE -- not encrypted / decrypt no-op
}

void advapi32_DecryptFileA(Marshaler& m, DecryptFileCtx& c) { decrypt_file(m, true, c.vfs); }

void advapi32_DecryptFileW(Marshaler& m, DecryptFileCtx& c) { decrypt_file(m, false, c.vfs); }

constexpr ExportRow<DecryptFileCtx> kDecryptFileExports[] = {
    row<DecryptFileCtx, advapi32_DecryptFileA>("DecryptFileA", 0, 8),
    row<DecryptFileCtx, advapi32_DecryptFileW>("DecryptFileW", 0, 8),
};

}  // namespace

/// Registers DecryptFileA/W.
void add_decrypt_file_exports(DllExports& exports, capsule::Vfs* vfs) {
    auto ctx = std::make_shared<DecryptFileCtx>(DecryptFileCtx{vfs});
    append_rows(exports, kDecryptFileExports, std::move(ctx));
}

} // namespace vitreo::winapi::advapi32
