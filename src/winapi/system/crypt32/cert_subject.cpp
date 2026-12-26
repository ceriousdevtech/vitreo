// SPDX-License-Identifier: LGPL-2.1-only

/// @file cert_subject.cpp
/// @brief CertCompareCertificate, CertGetSubjectCertificateFromStore and the
/// CRL / CTL context frees.
///
/// Contract: Learn (wincrypt.h) for each function; the rules marked
/// "measured" come from tools/oracle_probe/wine_staples_crypt_probe.c
/// (tests/oracle_data/wine_staples_crypt_probe{32,64}.expected, ccc_ / cgs_ /
/// crl_ / ctl_ rows, x86 = x64).

#include "crypt32.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "winapi/system/crypt32/guest_block.hpp"
#include "x509_parse.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <limits>

namespace vitreo::winapi::inline crypt32 {

namespace {

constexpr u32 kCryptENotFound = 0x80092004u;

/// A CRYPT_INTEGER_BLOB / CERT_NAME_BLOB {cbData; pbData} read from the guest.
[[nodiscard]] std::vector<u8> read_blob(Marshaler& m, GuestAddr blob) {
    const u32 size = m.read_u32(blob).value_or(0);
    const GuestAddr data = static_cast<GuestAddr>(m.read_ptr(blob + (m.cpu_is_64bit() ? 8u : 4u)).value_or(0));
    std::vector<u8> out(size);
    if (size != 0 && (data == 0 || m.memory().read_bytes(data, out.data(), size).is_err())) out.clear();
    return out;
}

/// A little-endian CERT_INFO serial number without its high-order zero bytes
/// (measured: {01} and {01 00} are the same serial, {01 ff} is not).
[[nodiscard]] std::vector<u8> trimmed_serial(std::vector<u8> serial_le) {
    while (!serial_le.empty() && serial_le.back() == 0) serial_le.pop_back();
    return serial_le;
}

} // namespace

// BOOL CertCompareCertificate(DWORD dwCertEncodingType, PCERT_INFO pCertId1,
//     PCERT_INFO pCertId2) -- stdcall 12.
// Learn: TRUE when the issuer names and serial numbers of the two match.
// Measured: nothing else is compared (a different signature still
// matches), the encoding type is not looked at (0 and PKCS_7 alone work),
// and the last error is never touched.
u32 Crypt32Manager::cert_compare_certificate(Marshaler& m) {
    (void)m.arg32(0);
    const GuestAddr a = m.arg_ptr(1);
    const GuestAddr b = m.arg_ptr(2);
    const crypt32::CertLayout l(m.cpu_is_64bit());
    if (a == 0 || b == 0) return 0;
    if (read_blob(m, a + l.issuer) != read_blob(m, b + l.issuer)) return 0;
    return trimmed_serial(read_blob(m, a + l.serial)) == trimmed_serial(read_blob(m, b + l.serial)) ? 1u : 0u;
}

// PCCERT_CONTEXT CertGetSubjectCertificateFromStore(HCERTSTORE,
//     DWORD dwCertEncodingType, PCERT_INFO pCertId) -- stdcall 12.
// Learn: the first certificate of the store whose issuer and serial number
// match pCertId's (only those two fields are used); free it with
// CertFreeCertificateContext; CRYPT_E_NOT_FOUND when there is none.
// Measured: the certificate encoding type must be X509_ASN_ENCODING (0 or
// PKCS_7_ASN_ENCODING alone find nothing); a hit leaves the last error and
// its context's hCertStore is the store searched -- through a collection,
// the collection, with CRYPT_E_NOT_FOUND left behind by the members
// searched before the one that holds it.
GuestAddr Crypt32Manager::cert_get_subject_certificate_from_store(Marshaler& m) {
    const u32 store_handle = static_cast<u32>(m.arg(0));
    const u32 encoding = m.arg32(1);
    const GuestAddr info = m.arg_ptr(2);
    const crypt32::CertLayout l(m.cpu_is_64bit());
    if (info == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    const std::vector<u8> issuer = read_blob(m, info + l.issuer);
    const std::vector<u8> serial = trimmed_serial(read_blob(m, info + l.serial));

    struct Candidate {
        std::vector<u8> der;
        std::string record;
        u32 store{0};
        usize index{0};
        std::shared_ptr<CertProperties> props;
        bool member_boundary{false};   ///< first entry of a collection member
    };
    std::vector<Candidate> candidates;
    bool collection_search = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto system_name = m_system_store_names.find(store_handle);
        auto memory_store = m_store_certs.find(store_handle);
        auto collection = m_collection_stores.find(store_handle);
        if (system_name == m_system_store_names.end() && memory_store == m_store_certs.end() &&
            collection == m_collection_stores.end()) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            return 0;
        }
        auto props_of = [&](u32 store, const std::vector<u8>& der) -> std::shared_ptr<CertProperties> {
            auto s = m_element_properties.find(store);
            if (s == m_element_properties.end()) return nullptr;
            auto e = s->second.find(der);
            return e == s->second.end() ? nullptr : e->second;
        };
        // Contexts found through a collection belong to the collection
        // (measured: cgs_collection hCertStore is the collection), indexed in
        // its enumeration order as CertFindCertificateInStore indexes them.
        usize flat_index = 0;
        auto add_store = [&](u32 handle, const std::string& system) {
            const u32 owner = collection_search ? store_handle : handle;
            const usize before = candidates.size();
            if (!system.empty()) {
                if (!load_system_store_locked(system)) return;
                usize index = 0;
                for (const auto& c : m_system_store_certs[system]) {
                    candidates.push_back({c.der_data, c.record_name, owner,
                                          collection_search ? flat_index++ : index++,
                                          props_of(handle, c.der_data)});
                }
            } else if (auto sm = m_store_certs.find(handle); sm != m_store_certs.end()) {
                usize index = 0;
                for (const auto& c : sm->second) {
                    candidates.push_back({c, {}, owner, collection_search ? flat_index++ : index++,
                                          props_of(handle, c)});
                }
            }
            if (collection_search) {
                // An empty member still costs a CRYPT_E_NOT_FOUND.
                if (candidates.size() == before) candidates.push_back({{}, {}, handle, 0, nullptr, true});
                else candidates[before].member_boundary = true;
            }
        };
        if (collection != m_collection_stores.end()) {
            collection_search = true;
            for (const auto& sibling : collection->second) {
                auto sibling_system = m_system_store_names.find(sibling.store_handle);
                add_store(sibling.store_handle,
                          sibling_system != m_system_store_names.end() ? sibling_system->second
                                                                       : sibling.system_store_name);
            }
        } else if (system_name != m_system_store_names.end()) {
            add_store(store_handle, system_name->second);
        } else {
            add_store(store_handle, {});
        }
    }
    const bool x509 = (encoding & 0xFFFFu) == 0x1u;   // X509_ASN_ENCODING
    bool searched_member = false;
    for (const auto& c : candidates) {
        if (c.member_boundary) {
            if (searched_member) set_last_error(kCryptENotFound);
            searched_member = true;
        }
        if (!x509 || c.der.empty()) continue;
        const auto parsed = x509::parse_certificate(c.der);
        if (!parsed || parsed->issuer_der != issuer) continue;
        std::vector<u8> le(parsed->serial.rbegin(), parsed->serial.rend());
        if (trimmed_serial(std::move(le)) != serial) continue;
        const GuestAddr context = create_cert_context_from_der(m, c.der, c.store, 0x00000001u, c.record,
                                                               c.index);
        if (context == 0) {
            set_last_error(error_codes::ERROR_INVALID_DATA);
            return 0;
        }
        if (c.props) {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto created = m_cert_contexts.find(context);
            if (created != m_cert_contexts.end()) created->second.props = c.props;
        }
        return context;
    }
    set_last_error(kCryptENotFound);
    return 0;
}

} // namespace vitreo::winapi::crypt32
