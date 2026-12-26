// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypt_query_object.cpp
/// @brief CRYPT32.dll CryptQueryObject: PKCS#7 signed messages from a file or blob.

#include "crypt32.hpp"
#include "vitreo/filetime.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "winapi/system/crypt32/guest_block.hpp"
#include "x509_parse.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "ipc/ipc_gate.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string>
#include <unordered_set>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <Security/Security.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CommonCrypto/CommonDigest.h>
#endif

namespace vitreo::winapi::inline crypt32 {

u32 Crypt32Manager::crypt_query_object(Marshaler& m) {
    static constexpr u32 kObjectFile = 1;
    static constexpr u32 kObjectBlob = 2;
    static constexpr u32 kContentFlagPkcs7Signed = 0x100;
    static constexpr u32 kContentFlagPkcs7SignedEmbed = 0x400;
    static constexpr u32 kFormatFlagBinary = 0x2;
    static constexpr u32 kContentPkcs7Signed = 8;
    static constexpr u32 kContentPkcs7SignedEmbed = 10;
    static constexpr u32 kFormatBinary = 1;
    static constexpr u32 kCryptENoMatch = 0x80092009u;

    const u32 object_type = static_cast<u32>(m.arg(0));
    const GuestAddr object = m.arg_ptr(1);
    const u32 expected_content = static_cast<u32>(m.arg(2));
    const u32 expected_format = static_cast<u32>(m.arg(3));
    const GuestAddr encoding_out = m.arg_ptr(5);
    const GuestAddr content_out = m.arg_ptr(6);
    const GuestAddr format_out = m.arg_ptr(7);
    const GuestAddr store_out = m.arg_ptr(8);
    const GuestAddr message_out = m.arg_ptr(9);
    const GuestAddr context_out = m.arg_ptr(10);

    auto zero_outputs = [&] {
        if (encoding_out) (void)m.write_u32(encoding_out, 0);
        if (content_out) (void)m.write_u32(content_out, 0);
        if (format_out) (void)m.write_u32(format_out, 0);
        if (store_out) (void)m.write_ptr(store_out, 0);
        if (message_out) (void)m.write_ptr(message_out, 0);
        if (context_out) (void)m.write_ptr(context_out, 0);
    };
    // Windows checks these before clearing any caller-owned outputs. The
    // reserved dwFlags is ignored (crypt_query_blob_probe, both bitnesses).
    if ((object_type != kObjectFile && object_type != kObjectBlob) ||
        object == 0 || expected_content == 0 || expected_format == 0) {
        set_last_error(0x80070057u); // E_INVALIDARG
        return 0;
    }

    // Anything that is not a readable PE or cabinet with an embedded
    // signature is CRYPT_E_NO_MATCH, outputs zeroed (crypt_msg_probe "query" rows).
    auto no_match = [&] {
        set_last_error(kCryptENoMatch);
        return 0u;
    };
    std::vector<u8> image;
    std::string path;
    if (object_type == kObjectBlob) {
        const auto size = m.read_u32(object);
        const auto pointer = m.read_ptr(object + (m.cpu_is_64bit() ? 8u : 4u));
        if (size.is_err() || pointer.is_err()) {
            crypt32::raise_access_violation(m, object, false);
            return 0;
        }
        if (size.value() == 0) {
            set_last_error(0x80070057u);
            return 0;
        }
        if (size.value() > 512u * 1024u * 1024u) {
            crypt32::report_unimplemented("crypt32!CryptQueryObject", "BLOB exceeds 512 MiB");
            set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            return 0;
        }
        image.resize(size.value());
        if (m.memory().read_bytes(pointer.value(), image.data(), image.size()).is_err()) {
            crypt32::raise_access_violation(m, pointer.value(), false);
            return 0;
        }
    } else {
        zero_outputs();
        if (m_vfs == nullptr) {
            crypt32::report_unimplemented("crypt32!CryptQueryObject", "no capsule filesystem");
            set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            return 0;
        }
        auto path_result = m.read_wide_string(object);
        if (path_result.is_err()) return no_match();
        path = std::move(path_result.value());
        auto info_result = m_vfs->stat(path);
        if (info_result.is_err() ||
            capsule::has_attribute(info_result.value().attributes, capsule::FileAttributes::Directory) ||
            info_result.value().size > 512u * 1024u * 1024u) return no_match();
        auto open_result = m_vfs->open(path, capsule::AccessMode::Read,
                                       capsule::ShareMode::ReadWrite,
                                       capsule::CreationDisposition::OpenExisting);
        if (open_result.is_err()) return no_match();
        const capsule::FileHandle file = open_result.value();
        image.resize(static_cast<usize>(info_result.value().size));
        usize total = 0;
        while (total < image.size()) {
            auto read_result = m_vfs->read(file, std::span<u8>(image).subspan(total));
            if (read_result.is_err() || read_result.value() == 0) break;
            total += read_result.value();
        }
        (void)m_vfs->close(file);
        if (total != image.size()) return no_match();
    }
    if ((expected_format & kFormatFlagBinary) == 0) {
        if (!image.empty() && image.front() == 0x30) return no_match();
        crypt32::report_unimplemented("crypt32!CryptQueryObject", "Base64 or ASN ASCII hex format");
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        return 0;
    }
    zero_outputs();

    // The subject interface packages Windows consults: a cabinet's signature
    // sits in its CFHEADER reserve area, a PE's in its certificate table
    // (crypt_signer_trio_probe "query cab_*" rows: a signed cabinet is
    // CERT_QUERY_CONTENT_PKCS7_SIGNED_EMBED like a PE; one whose signature
    // cannot be located is CRYPT_E_NO_MATCH).
    // A structured storage (Windows Installer package) carries its PKCS#7 in
    // the root stream "\x05DigitalSignature" (the same SIP WinVerifyTrust uses).
    auto parsed = authenticode::parse_signed_data(image);
    u32 content_type = kContentPkcs7Signed;
    if (parsed.is_ok()) {
        if ((expected_content & kContentFlagPkcs7Signed) == 0) return no_match();
    } else {
      if (object_type != kObjectFile ||
          (expected_content & kContentFlagPkcs7SignedEmbed) == 0) {
        if ((expected_content &
             (kContentFlagPkcs7Signed | kContentFlagPkcs7SignedEmbed)) == 0) {
          crypt32::report_unimplemented("crypt32!CryptQueryObject",
                                        "non-SignedData content");
          set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
          return 0;
        }
        return no_match();
      }
      content_type = kContentPkcs7SignedEmbed;
      std::vector<u8> pkcs7;
      if (authenticode::is_compound_file_image(image)) {
        auto located = authenticode::locate_storage_signature(image);
        if (located.is_err())
          return no_match();
        pkcs7 = std::move(located.value().pkcs7);
      } else if (authenticode::is_cab_image(image)) {
        auto located = authenticode::locate_cab_signature(image);
        if (located.is_err())
          return no_match();
        pkcs7 = std::move(located.value().pkcs7);
      } else {
        auto located = authenticode::locate_pe_signature(image);
        if (located.is_err())
          return no_match();
        pkcs7 = std::move(located.value().pkcs7);
      }
      parsed = authenticode::parse_signed_data(pkcs7);
      if (parsed.is_err()) {
        ipc::ipc_log("CryptQueryObject path='%s' -> FALSE (%s)", path.c_str(),
                     authenticode::parse_error_string(parsed.error()));
        return no_match();
      }
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    const u32 store_handle = store_out ? m_next_store_handle++ : 0;
    if (store_out)
      fill_message_store_locked(store_handle, parsed.value().certificates);
    const u32 message_handle = message_out ? m_next_message_handle++ : 0;
    if (message_out) {
      QueryMessage message;
      message.certificates = std::move(parsed.value().certificates);
      message.signers = std::move(parsed.value().signers);
      message.content_type = parsed.value().content_type;
      message.content = std::move(parsed.value().content);
      message.content_value = std::move(parsed.value().content_value);
      m_query_messages.emplace(message_handle, std::move(message));
    }

    if (encoding_out) (void)m.write_u32(encoding_out, 0x00010001u);
    if (content_out) (void)m.write_u32(content_out, content_type);
    if (format_out) (void)m.write_u32(format_out, kFormatBinary);
    if (store_out) (void)m.write_ptr(store_out, store_handle);
    if (message_out) (void)m.write_ptr(message_out, message_handle);
    set_last_error(error_codes::ERROR_SUCCESS);
    return 1;
}

} // namespace vitreo::winapi::crypt32
