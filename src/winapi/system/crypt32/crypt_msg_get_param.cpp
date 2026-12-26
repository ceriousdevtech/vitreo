// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypt_msg_get_param.cpp
/// @brief CRYPT32.dll CryptMsgGetParam and CryptMsgClose over a decoded signed message.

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

// BOOL CryptMsgGetParam(HCRYPTMSG hCryptMsg, DWORD dwParamType,
//     DWORD dwIndex, void* pvData, DWORD* pcbData)
// Over the signed message CryptQueryObject / WinVerifyTrust decoded.
// Measured (crypt_msg_probe): size query and ERROR_MORE_DATA as usual; a
// successful SIGNER_INFO / SIGNER_CERT_INFO leaves last error 0; a signer
// index out of range is CRYPT_E_INVALID_INDEX, a certificate index out of
// range fails without touching the last error; an unknown parameter is
// CRYPT_E_INVALID_MSG_TYPE.
u32 Crypt32Manager::crypt_msg_get_param(Marshaler& m) {
    constexpr u32 kCryptEInvalidMsgType = 0x80091004u;
    constexpr u32 kCryptEInvalidIndex = 0x80091008u;
    constexpr u32 kCryptEAttributesMissing = 0x8009100Fu;
    const u32 message_handle = static_cast<u32>(m.arg(0));
    const u32 param_type = m.arg32(1);
    const u32 index = m.arg32(2);
    const GuestAddr data = m.arg_ptr(3);
    const GuestAddr size_out = m.arg_ptr(4);
    const bool is64 = m.cpu_is_64bit();
    const u32 ps = is64 ? 8u : 4u;

    crypt32::GuestBlock block(is64);
    std::optional<u32> error_after;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto message = m_query_messages.find(message_handle);
        if (message == m_query_messages.end() || size_out == 0) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            return 0;
        }
        const QueryMessage& q = message->second;
        auto dword = [&](u32 value) { block.put_u32(block.reserve(4, 1), value); };
        // A CryptMsgOpenToDecode message before its final update reports
        // type 0 and nothing else; a data message its type and content only
        // (measured: wine_staples_crypt_probe msg_fresh_ / msg_data_ rows,
        // last error untouched on success). A streamed message's content
        // went to the callback: CMSG_CONTENT_PARAM is E_INVALIDARG.
        if (q.decoder && (!q.decoded || q.type == 1)) {
            if (param_type == 1) {
                dword(q.decoded ? q.type : 0u);
            } else if (param_type == 2 && q.decoded) {
                if (q.streaming) { set_last_error(crypt32::err::kEInvalidArg); return 0; }
                block.add_bytes(q.content_value, 1);
            } else {
                set_last_error(kCryptEInvalidMsgType);
                return 0;
            }
            goto copy_out;
        }
        if (param_type == 2 && q.streaming) {
            set_last_error(crypt32::err::kEInvalidArg);
            return 0;
        }
        auto signer = [&]() -> const authenticode::SignerInfo* {
            return index < q.signers.size() ? &q.signers[index] : nullptr;
        };
        switch (param_type) {
        case 1: dword(q.type); break;                              // CMSG_SIGNED
        case 2: block.add_bytes(q.content, 1); break;              // CMSG_CONTENT_PARAM
        case 4: block.add_cstring(q.content_type, 1); break;       // inner content type
        case 5: dword(static_cast<u32>(q.signers.size())); break;
        case 6: {
            const auto* s = signer();
            if (s == nullptr) { set_last_error(kCryptEInvalidIndex); return 0; }
            (void)crypt32::put_cmsg_signer_info(block, *s);
            error_after = 0;
            break;
        }
        case 7: {                                                  // CERT_INFO: Issuer + SerialNumber
            const auto* s = signer();
            if (s == nullptr) { set_last_error(kCryptEInvalidIndex); return 0; }
            const crypt32::CertLayout l(is64);
            const u32 info = block.reserve(l.info_size);
            // Each blob 8-aligned and the block a multiple of 8 (measured:
            // wine_staples_crypt_probe msg_signed_p7, 0x118 x64 / 0xb8 x86).
            block.put_blob(info + l.issuer, s->issuer, 8);
            const std::vector<u8> serial(s->serial.rbegin(), s->serial.rend());
            block.put_blob(info + l.serial, serial, 8);
            (void)block.reserve(0, 8);
            error_after = 0;
            break;
        }
        case 8: {                                                  // CRYPT_ALGORITHM_IDENTIFIER
            const auto* s = signer();
            if (s == nullptr) { set_last_error(kCryptEInvalidIndex); return 0; }
            const u32 alg = block.reserve(3 * ps);
            block.put_ptr(alg, block.add_cstring(s->digest_oid));
            if (!(s->digest_parameters.size() == 2 && s->digest_parameters[0] == 0x05)) {
                block.put_blob(alg + ps, s->digest_parameters);
            }
            break;
        }
        case 9:
        case 10: {                                                 // CRYPT_ATTRIBUTES
            const auto* s = signer();
            if (s == nullptr) { set_last_error(kCryptEInvalidIndex); return 0; }
            const auto& list = param_type == 9 ? s->signed_attribute_list : s->unsigned_attribute_list;
            if (list.empty()) { set_last_error(kCryptEAttributesMissing); return 0; }
            const u32 attrs = block.reserve(2 * ps);
            block.put_u32(attrs, static_cast<u32>(list.size()));
            const u32 array = block.reserve(static_cast<u32>(list.size()) * 3 * ps);
            block.put_ptr(attrs + ps, array);
            for (usize i = 0; i < list.size(); ++i) {
                const u32 a = array + static_cast<u32>(i) * 3 * ps;
                block.put_ptr(a, block.add_cstring(list[i].oid));
                block.put_u32(a + ps, static_cast<u32>(list[i].values.size()));
                const u32 values = block.reserve(static_cast<u32>(list[i].values.size()) * 2 * ps);
                block.put_ptr(a + 2 * ps, values);
                for (usize v = 0; v < list[i].values.size(); ++v) {
                    block.put_blob(values + static_cast<u32>(v) * 2 * ps, list[i].values[v]);
                }
            }
            break;
        }
        case 11: dword(static_cast<u32>(q.certificates.size())); break;
        case 12:
            if (index >= q.certificates.size()) return 0;          // last error untouched
            block.add_bytes(q.certificates[index].der, 1);
            break;
        case 13: dword(static_cast<u32>(q.crls.size())); break;   // CMSG_CRL_COUNT_PARAM
        case 14:                                                   // CMSG_CRL_PARAM
            if (index >= q.crls.size()) return 0;
            block.add_bytes(q.crls[index], 1);
            break;
        case 3:  // CMSG_BARE_CONTENT_PARAM: an encoded message's only (msg_signed_p3)
            set_last_error(kCryptEInvalidMsgType);
            return 0;
        case 20: case 21: case 22: case 30: case 31: case 32:
        case 38: case 39:
            crypt32::report_unimplemented("crypt32!CryptMsgGetParam",
                                          "this signed-message parameter type");
            set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            return 0;
        default:
            set_last_error(kCryptEInvalidMsgType);
            return 0;
        }
    }
copy_out:
    const u32 needed = block.size();
    const u32 capacity = m.read_u32(size_out).value_or(0);
    (void)m.write_u32(size_out, needed);
    if (data == 0) return 1;
    if (capacity < needed) {
        set_last_error(error_codes::ERROR_MORE_DATA);
        return 0;
    }
    const auto image = block.resolve(data);
    if (m.memory().write_bytes(data, reinterpret_cast<const Byte*>(image.data()),
                               image.size()).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        return 0;
    }
    if (error_after) set_last_error(*error_after);
    return 1;
}

u32 Crypt32Manager::crypt_msg_close(Marshaler& m) {
    const u32 message_handle = static_cast<u32>(m.arg(0));
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_query_messages.erase(message_handle) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return 0;
    }
    return 1;
}

} // namespace vitreo::winapi::crypt32
