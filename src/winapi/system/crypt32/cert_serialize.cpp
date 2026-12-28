// SPDX-License-Identifier: LGPL-2.1-only
/// @file cert_serialize.cpp
/// @brief CRYPT32.dll CertSerializeCertificateStoreElement and
///        CertAddSerializedElementToStore.
///
/// A serialized element is a run of records {DWORD id; DWORD encoding type;
/// DWORD size; data}: the context's properties in ascending id order, then the
/// certificate itself as id 32 (CERT_CERT_PROP_ID, wincrypt.h). Measured by
/// tools/oracle_probe/crypt_cert_functions_probe.c ("ser_*", "unser*").

#include "winapi/system/crypt32/crypt32.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <memory>
#include <mutex>
#include <vector>

namespace vitreo::winapi::inline crypt32 {
namespace {

constexpr u32 kKeyProvInfoProp = 2;   // CERT_KEY_PROV_INFO_PROP_ID
constexpr u32 kCertProp = 32;         // CERT_CERT_PROP_ID
constexpr u32 kCrlProp = 33;          // CERT_CRL_PROP_ID
constexpr u32 kCtlProp = 34;          // CERT_CTL_PROP_ID
constexpr u32 kStoreCertificateContext = 1;           // CERT_STORE_CERTIFICATE_CONTEXT
constexpr u32 kStoreCertificateContextFlag = 1u << 1; // CERT_STORE_CERTIFICATE_CONTEXT_FLAG

void put_record(std::vector<u8>& out, u32 id, const std::vector<u8>& data) {
    for (const u32 word : {id, 1u, static_cast<u32>(data.size())}) {
        for (u32 shift = 0; shift < 32; shift += 8) out.push_back(static_cast<u8>(word >> shift));
    }
    out.insert(out.end(), data.begin(), data.end());
}

} // namespace

// BOOL CertSerializeCertificateStoreElement(PCCERT_CONTEXT pCertContext,
//     DWORD dwFlags, BYTE* pbElement, DWORD* pcbElement)
// Success leaves the last error alone; a short buffer is ERROR_MORE_DATA with
// the needed size.
u32 Crypt32Manager::cert_serialize_certificate_store_element(Marshaler& m) {
    const GuestAddr context = m.arg_ptr(0);
    const GuestAddr element = m.arg_ptr(2);
    const GuestAddr size_ptr = m.arg_ptr(3);
    std::vector<u8> out;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto entry = m_cert_contexts.find(context);
        if (entry == m_cert_contexts.end() || size_ptr == 0) {
            set_last_error(err::kEInvalidArg);
            return 0;
        }
        const CertProperties& properties = *entry->second.props;
        if (properties.key_prov_info || properties.key_context_spec) {
            report_unimplemented("CertSerializeCertificateStoreElement", "CERT_KEY_PROV_INFO_PROP_ID");
            set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            return 0;
        }
        for (const auto& [id, data] : properties.blobs) put_record(out, id, data);
        put_record(out, kCertProp, entry->second.der_data);
    }
    const u32 capacity = m.read_u32(size_ptr).value_or(0);
    (void)m.write_u32(size_ptr, static_cast<u32>(out.size()));
    if (element == 0) return 1;
    if (capacity < out.size()) {
        set_last_error(error_codes::ERROR_MORE_DATA);
        return 0;
    }
    if (m.memory().write_bytes(element, out.data(), out.size()).is_err()) {
        raise_access_violation(m, element, true);
        return 0;
    }
    return 1;
}

// BOOL CertAddSerializedElementToStore(HCERTSTORE hCertStore,
//     const BYTE* pbElement, DWORD cbElement, DWORD dwAddDisposition,
//     DWORD dwFlags, DWORD dwContextTypeFlags, DWORD* pdwContextType,
//     const void** ppvContext)
// A failure zeroes both outputs. An element whose kind dwContextTypeFlags does
// not name is E_INVALIDARG; the dispositions and the NULL store are those of
// CertAddCertificateContextToStore.
u32 Crypt32Manager::cert_add_serialized_element_to_store(Marshaler& m) {
    const u32 store_handle = static_cast<u32>(m.arg(0));
    const GuestAddr element = m.arg_ptr(1);
    const u32 size = m.arg32(2);
    const u32 disposition = m.arg32(3);
    const u32 context_types = m.arg32(5);
    const GuestAddr type_ptr = m.arg_ptr(6);
    const GuestAddr out_ptr = m.arg_ptr(7);
    if (type_ptr != 0) (void)m.write_u32(type_ptr, 0);
    if (out_ptr != 0) (void)m.write_ptr(out_ptr, 0);
    auto fail = [](u32 error) {
        set_last_error(error);
        return 0u;
    };
    std::vector<u8> bytes(size);
    if (size != 0 && m.memory().read_bytes(element, bytes.data(), size).is_err()) {
        raise_access_violation(m, element, false);
        return 0;
    }
    auto properties = std::make_shared<CertProperties>();
    std::vector<u8> der;
    for (usize at = 0; der.empty();) {
        if (bytes.size() - at < 12) return fail(err::kEndOfMedia);
        const auto word = [&](usize offset) {
            return u32{bytes[at + offset]} | (u32{bytes[at + offset + 1]} << 8) |
                   (u32{bytes[at + offset + 2]} << 16) | (u32{bytes[at + offset + 3]} << 24);
        };
        const u32 id = word(0);
        const usize length = word(8);
        at += 12;
        if (bytes.size() - at < length) return fail(err::kEndOfMedia);
        const auto first = bytes.begin() + static_cast<std::ptrdiff_t>(at);
        std::vector<u8> data(first, first + static_cast<std::ptrdiff_t>(length));
        at += length;
        if (id == kCrlProp || id == kCtlProp || id == kKeyProvInfoProp) {
            report_unimplemented("CertAddSerializedElementToStore",
                                 id == kCrlProp ? "a CRL element" : id == kCtlProp ? "a CTL element"
                                                                                  : "CERT_KEY_PROV_INFO_PROP_ID");
            return fail(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        }
        if (id == kCertProp) {
            if (length == 0) return fail(x509::kCryptEAsn1Eod);
            der = std::move(data);
        } else {
            properties->blobs[id] = std::move(data);
        }
    }
    if ((context_types & kStoreCertificateContextFlag) == 0) return fail(err::kEInvalidArg);
    if (store_add_certificate(m, store_handle, der, disposition, std::move(properties), out_ptr) == 0) return 0;
    if (type_ptr != 0) (void)m.write_u32(type_ptr, kStoreCertificateContext);
    return 1;
}

} // namespace vitreo::winapi::crypt32
