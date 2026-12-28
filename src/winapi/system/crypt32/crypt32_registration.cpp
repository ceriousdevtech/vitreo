// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypt32_registration.cpp
/// @brief Export table for crypt32's certificate-store and encoding surface.
///
/// Composition only: maps export names to handlers and records each one's
/// stdcall byte count.
///
/// The handlers it names live in a nested `crypt32` namespace -- see the internal
/// header -- because their spellings are shared vocabulary across the DLLs in
/// this family.
///
/// Split out of crypt32.cpp, which was 3,014 lines.
///
/// The export inventory this produces is verified byte-for-byte by
/// tools/architecture/check_export_inventory.sh.
///
/// VITREO_LARGE_FILE_OK: declarative ABI table -- one entry per export. Plan
/// section 4.1 exempts these because length here tracks how many exports
/// Vitreo implements, not how much logic one file carries.

#include "crypt32.hpp"
#include "vitreo/filetime.hpp"
#include "crypt_msg_control_contract.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "x509_parse.hpp"
#include "winapi/system/crypt32/pfx_is_pfx_blob.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "ipc/ipc_gate.hpp"
#include <algorithm>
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
#include <Security/Security.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonRandom.h>

namespace vitreo::winapi::inline crypt32 {

// =============================================================================
// Export Table Factory
// =============================================================================

u32 win_verify_trust_traced(Crypt32Manager& mgr, Marshaler& m) {
    // WINTRUST_DATA: dwUnionChoice, then pFile -> pcwszFilePath.
    const GuestAddr wd = m.arg_ptr(2);
    const bool is64 = m.cpu_is_64bit();
    std::string path;
    u32 state_action = 0, revocation = 0, prov_flags = 0;
    if (wd != 0) {
        const GuestAddr file = static_cast<GuestAddr>(
            m.read_ptr(wd + (is64 ? 40u : 24u)).value_or(0));
        if (m.read_u32(wd + (is64 ? 32u : 20u)).value_or(0) == 1 && file != 0) {
            const GuestAddr name = static_cast<GuestAddr>(
                m.read_ptr(file + (is64 ? 8u : 4u)).value_or(0));
            if (name != 0) path = m.read_wide_string(name).value_or("?");
        }
        state_action = m.read_u32(wd + (is64 ? 48u : 28u)).value_or(0);
        revocation = m.read_u32(wd + (is64 ? 28u : 16u)).value_or(0);
        prov_flags = m.read_u32(wd + (is64 ? 72u : 40u)).value_or(0);
    }
    // cbStruct, the action GUID's first word, and the Windows 8
    // pSignatureSettings block (caller-owned; its outputs are written back).
    u32 cb = 0, action = 0, ui = 0, ui_context = 0;
    u32 ss[5] = {0, 0, 0, 0, 0};
    GuestAddr settings = 0;
    if (wd != 0) {
        cb = m.read_u32(wd).value_or(0);
        ui = m.read_u32(wd + (is64 ? 24u : 12u)).value_or(0);
        ui_context = m.read_u32(wd + (is64 ? 76u : 44u)).value_or(0);
        if (cb >= (is64 ? 88u : 52u))
            settings = static_cast<GuestAddr>(
                m.read_ptr(wd + (is64 ? 80u : 48u)).value_or(0));
    }
    if (m.arg_ptr(1) != 0) action = m.read_u32(m.arg_ptr(1)).value_or(0);
    const u32 result = mgr.win_verify_trust(m);
    // WINTRUST_FILE_INFO.hFile is the caller's open handle, or NULL to have
    // the provider open the file itself. In that case the provider's handle
    // is gone by the time the call returns and the field reads
    // INVALID_HANDLE_VALUE -- whatever the verdict, also for a file that does
    // not exist, for WTD_STATEACTION_IGNORE and _VERIFY alike; a later
    // _CLOSE leaves it as it is. A caller's own handle is never replaced.
    // (tools/oracle_probe/wintrust_file_handle_probe, x64 and x86.)
    if (wd != 0 && state_action != 2 /* WTD_STATEACTION_CLOSE */ &&
        m.read_u32(wd + (is64 ? 32u : 20u)).value_or(0) == 1 /* WTD_CHOICE_FILE */) {
        const GuestAddr file = static_cast<GuestAddr>(
            m.read_ptr(wd + (is64 ? 40u : 24u)).value_or(0));
        const GuestAddr handle_field = file + (is64 ? 16u : 8u);
        if (file != 0 && m.read_ptr(handle_field).value_or(1) == 0) {
            if (is64) (void)m.write_u64(handle_field, ~0ull);
            else (void)m.write_u32(handle_field, ~0u);
        }
    }
    if (settings != 0)
        for (u32 i = 0; i < 5; ++i) ss[i] = m.read_u32(settings + i * 4).value_or(0);
    VITREO_TRACE("[wintrust] WinVerifyTrust(\"%s\", state action=%u, revocation=%u, "
                 "prov flags=0x%x) -> 0x%08x gle=0x%x cb=%u action=%08x ui=%u "
                 "uictx=%u settings=0x%llx {cb=%u index=%u flags=0x%x secondary=%u "
                 "verified=%u}\n",
                 path.c_str(), state_action, revocation, prov_flags, result,
                 get_last_error(), cb, action, ui, ui_context,
                 static_cast<unsigned long long>(settings), ss[0], ss[1], ss[2],
                 ss[3], ss[4]);
    return result;
}

namespace {

// Learn (CertOpenSystemStoreA): opens a system store by name ("MY",
// "ROOT", "CA"). It is CertOpenStore with the system-store provider,
// so it routes to the same manager rather than being a separate store
// implementation; the first parameter is a legacy HCRYPTPROV that
// Windows itself ignores.
void crypt32_CertOpenSystemStoreA(Marshaler& m, Crypt32Manager& mgr) { m.set_return(mgr.cert_open_system_store_a(m)); }

void crypt32_CertOpenStore(Marshaler& m, Crypt32Manager& mgr) {
            // NULL store provider -> ERROR_FILE_NOT_FOUND on real Windows.
            if (m.arg(0) == 0) {
                set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
                m.set_return(0);
                return;
            }
            impl_CertOpenStore(m, mgr);
        }

// PCCERT_CHAIN_CONTEXT CertDuplicateCertificateChain(PCCERT_CHAIN_CONTEXT)
void crypt32_CertDuplicateCertificateChain(Marshaler& m, Crypt32Manager& mgr) { m.set_return(mgr.cert_duplicate_certificate_chain(m)); }

// PCCERT_CONTEXT CertGetIssuerCertificateFromStore(HCERTSTORE,
//   PCCERT_CONTEXT pSubject, PCCERT_CONTEXT pPrevIssuer, DWORD* pdwFlags)
void crypt32_CertGetIssuerCertificateFromStore(Marshaler& m, Crypt32Manager& mgr) {
            m.set_return(mgr.cert_get_issuer_certificate_from_store(m));
        }

// BOOL CertVerifySubjectCertificateContext(PCCERT_CONTEXT pSubject,
//   PCCERT_CONTEXT pIssuer, DWORD* pdwFlags)
void crypt32_CertVerifySubjectCertificateContext(Marshaler& m, Crypt32Manager& mgr) {
            m.set_return(mgr.cert_verify_subject_certificate_context(m));
        }

// HCRYPTOIDFUNCSET CryptInitOIDFunctionSet(LPCSTR pszFuncName, DWORD)
void crypt32_CryptInitOIDFunctionSet(Marshaler& m, Crypt32Manager& mgr) { m.set_return(mgr.crypt_init_oid_function_set(m)); }

// BOOL CryptGetOIDFunctionAddress(HCRYPTOIDFUNCSET, DWORD, LPCSTR, DWORD,
//                                 void**, HCRYPTOIDFUNCADDR*)
void crypt32_CryptGetOIDFunctionAddress(Marshaler& m, Crypt32Manager& mgr) {
            m.set_return(mgr.crypt_get_oid_function_address(m));
        }

// BOOL CertSetCertificateContextProperty(
//     PCCERT_CONTEXT, DWORD dwPropId, DWORD dwFlags, const void* pvData)
void crypt32_CertSetCertificateContextProperty(Marshaler& m, Crypt32Manager& mgr) {
            m.set_return(mgr.cert_set_certificate_context_property(m));
        }

// BOOL CertSetEnhancedKeyUsage(PCCERT_CONTEXT, PCERT_ENHKEY_USAGE)
void crypt32_CertSetEnhancedKeyUsage(Marshaler& m, Crypt32Manager& mgr) {
            m.set_return(mgr.cert_set_enhanced_key_usage(m));
        }

// BOOL CryptHashCertificate2(LPCWSTR pwszCNGHashAlgid, DWORD dwFlags,
//     void* pvReserved, const BYTE* pbEncoded, DWORD cbEncoded,
//     BYTE* pbComputedHash, DWORD* pcbComputedHash) -- 7 args, 28 bytes.
void crypt32_CryptHashCertificate(Marshaler& m, Crypt32Manager& mgr) { m.set_return(mgr.crypt_hash_certificate(m)); }
void crypt32_CertSerializeCertificateStoreElement(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.cert_serialize_certificate_store_element(m));
}
void crypt32_CertAddSerializedElementToStore(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.cert_add_serialized_element_to_store(m));
}
void crypt32_CryptHashCertificate2(Marshaler& m, Crypt32Manager& mgr) { m.set_return(mgr.crypt_hash_certificate2(m)); }

// BOOL CertStrToNameA(DWORD dwCertEncodingType, LPCSTR pszX500,
//     DWORD dwStrType, void* pvReserved, BYTE* pbEncoded,
//     DWORD* pcbEncoded, LPCSTR* ppszError) -- 7 args, 28 bytes.
void crypt32_CertStrToNameA(Marshaler& m) {
            report_unimplemented("crypt32!CertStrToNameA", "X.500 string encoding");
            const GuestAddr error_out = m.arg_ptr(6);
            if (error_out != 0) (void)m.write_ptr(error_out, 0);
            set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            m.set_return(0);
        }

// PCCERT_CONTEXT CertCreateSelfSignCertificate(
//     HCRYPTPROV_OR_NCRYPT_KEY_HANDLE, PCERT_NAME_BLOB, DWORD,
//     PCRYPT_KEY_PROV_INFO, PCRYPT_ALGORITHM_IDENTIFIER, PSYSTEMTIME,
//     PSYSTEMTIME, PCERT_EXTENSIONS) -- 8 args, 32 bytes. Needs key
//     generation and signing through a CSP / CNG key.
void crypt32_CertCreateSelfSignCertificate(Marshaler& m) {
            report_unimplemented("crypt32!CertCreateSelfSignCertificate", "key generation and signing");
            set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            m.set_return(0);
        }

void crypt32_CertControlStore(Marshaler& m, Crypt32Manager& mgr){ m.set_return(mgr.cert_control_store(m)); }

void crypt32_CertFindChainInStore(Marshaler& m){
            for (u32 i = 0; i < 6; ++i) (void)m.arg(i);
            set_last_error(0x80092004u);
            m.set_return(0);
        }

void crypt32_CertGetCertificateContextProperty(Marshaler& m, Crypt32Manager& mgr){
            m.set_return(mgr.cert_get_certificate_context_property(m));
        }

void crypt32_CertGetEnhancedKeyUsage(Marshaler& m, Crypt32Manager& mgr){
            m.set_return(mgr.cert_get_enhanced_key_usage(m));
        }

void crypt32_CertGetNameStringA(Marshaler& m, Crypt32Manager& mgr){
            m.set_return(mgr.cert_get_name_string(m, false));
        }

void crypt32_CertGetNameStringW(Marshaler& m, Crypt32Manager& mgr){
            m.set_return(mgr.cert_get_name_string(m, true));
        }

void crypt32_CertNameToStrA(Marshaler& m, Crypt32Manager& mgr){
            m.set_return(mgr.cert_name_to_str_a(m));
        }

void crypt32_CertNameToStrW(Marshaler& m, Crypt32Manager& mgr){
            m.set_return(mgr.cert_name_to_str_w(m));
        }

// VOID CryptMemFree(void *pv) -- Microsoft Learn: frees CryptMemAlloc /
// CRYPT_DECODE_ALLOC_FLAG buffers (LocalAlloc family). Missing-export stubs
// returned 0xFFFFFFFF and left callers with a live leak/UAF risk.
void crypt32_CryptMemFree(Marshaler& m, Crypt32Manager& mgr){
            const GuestAddr ptr = m.arg_ptr(0);
            if (ptr != 0) mgr.free_guest(ptr);
        }

// LONG CertVerifyTimeValidity(LPFILETIME pTimeToVerify, PCERT_INFO pCertInfo)
// Microsoft Learn (wincrypt!CertVerifyTimeValidity): -1 before NotBefore,
// +1 after NotAfter, 0 if the comparison time is inside the validity window.
void crypt32_CertVerifyTimeValidity(Marshaler& m){
            const GuestAddr time_ptr = m.arg_ptr(0);
            const GuestAddr info = m.arg_ptr(1);
            if (info == 0) {
                m.set_return(1);
                return;
            }
            const bool is64 = m.cpu_is_64bit();
            const u32 ptr_size = is64 ? 8u : 4u;
            const u32 blob_size = 4u + (is64 ? 4u : 0u) + ptr_size;
            const u32 serial_off = is64 ? 8u : 4u;
            const u32 issuer_off =
                serial_off + blob_size + ptr_size + blob_size;
            const u32 not_before_off = issuer_off + blob_size;
            const u32 not_after_off = not_before_off + 8u;
            auto read_filetime = [&](GuestAddr addr) -> u64 {
                const u32 lo = m.read_u32(addr).value_or(0);
                const u32 hi = m.read_u32(addr + 4).value_or(0);
                return (static_cast<u64>(hi) << 32) | lo;
            };
            const u64 not_before = read_filetime(info + not_before_off);
            const u64 not_after = read_filetime(info + not_after_off);
            u64 now = 0;
            if (time_ptr != 0) {
                now = read_filetime(time_ptr);
            } else {
                now = filetime_now_system_clock();
            }
            i32 result = 0;
            if (now < not_before) result = -1;
            else if (now > not_after) result = 1;
            m.set_return(static_cast<u32>(result));
        }

// Vitreo holds no private keys (no CSP / CNG key storage behind
// CERT_KEY_PROV_INFO_PROP_ID), so every certificate is key-less:
// CRYPT_E_NO_KEY_PROPERTY with the handle and outputs cleared
// (crypt_misc_probe "acquire" rows).
void crypt32_CryptAcquireCertificatePrivateKey(Marshaler& m, Crypt32Manager& mgr){ m.set_return(mgr.crypt_acquire_certificate_private_key(m)); }

void crypt32_CryptMsgClose(Marshaler& m, Crypt32Manager& mgr){ m.set_return(mgr.crypt_msg_close(m)); }

void crypt32_CryptMsgGetParam(Marshaler& m, Crypt32Manager& mgr){ m.set_return(mgr.crypt_msg_get_param(m)); }

void crypt32_CryptMsgControl(Marshaler& m, Crypt32Manager& mgr) {
            const u32 result = mgr.crypt_msg_control(m);
            VITREO_TRACE("[crypt32] CryptMsgControl(control=%u, flags=0x%x) -> %u gle=0x%x\n",
                         m.arg32(2), m.arg32(1), result, get_last_error());
            m.set_return(result);
        }

// BOOL CryptMsgGetAndVerifySigner(HCRYPTMSG, DWORD, HCERTSTORE*, DWORD,
//     PCCERT_CONTEXT*, DWORD*)
void crypt32_CryptMsgGetAndVerifySigner(Marshaler& m, Crypt32Manager& mgr){ m.set_return(mgr.crypt_msg_get_and_verify_signer(m)); }

// BOOL CryptHashPublicKeyInfo(HCRYPTPROV_LEGACY, ALG_ID, DWORD, DWORD,
//     PCERT_PUBLIC_KEY_INFO, BYTE*, DWORD*)
void crypt32_CryptHashPublicKeyInfo(Marshaler& m, Crypt32Manager& mgr){ m.set_return(mgr.crypt_hash_public_key_info(m)); }

// BOOL CryptDecodeObject(DWORD, LPCSTR, const BYTE*, DWORD, DWORD, void*, DWORD*)
void crypt32_CryptDecodeObject(Marshaler& m, Crypt32Manager& mgr){ m.set_return(mgr.crypt_decode_object(m)); }

void crypt32_CryptProtectMemory(Marshaler& m, Crypt32Manager& mgr){ m.set_return(mgr.crypt_protect_memory(m, true)); }

void crypt32_CryptUnprotectMemory(Marshaler& m, Crypt32Manager& mgr){ m.set_return(mgr.crypt_protect_memory(m, false)); }

void crypt32_CryptQueryObject(Marshaler& m, Crypt32Manager& mgr){
            const u32 object_type = static_cast<u32>(m.arg(0));
            const GuestAddr object = m.arg_ptr(1);
            const u32 result = mgr.crypt_query_object(m);
            VITREO_TRACE("[crypt32] CryptQueryObject(type=%u, \"%s\", content=0x%x, format=0x%x) -> %u gle=0x%x\n",
                         object_type,
                         object_type == 1 && object != 0
                             ? m.read_wide_string(object).value_or("?").c_str() : "",
                         m.arg32(2), m.arg32(3), result, get_last_error());
            m.set_return(result);
        }

void crypt32_CryptVerifyCertificateSignatureEx(Marshaler& m, Crypt32Manager& mgr){
            m.set_return(mgr.crypt_verify_certificate_signature_ex(m));
        }

void crypt32_WinVerifyTrust(Marshaler& m, Crypt32Manager& mgr){ m.set_return(win_verify_trust_traced(mgr, m)); }

void crypt32_WTHelperGetProvCertFromChain(Marshaler& m, Crypt32Manager& mgr){
            m.set_return(mgr.wt_helper_get_prov_cert_from_chain(m));
        }

void crypt32_WTHelperGetProvSignerFromChain(Marshaler& m, Crypt32Manager& mgr){
            m.set_return(mgr.wt_helper_get_prov_signer_from_chain(m));
        }

void crypt32_WTHelperProvDataFromStateData(Marshaler& m, Crypt32Manager& mgr){
            m.set_return(mgr.wt_helper_prov_data_from_state_data(m));
        }

void crypt32_CryptCATAdminAcquireContext(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.cat_admin_acquire_context(m, false));
}

void crypt32_CryptCATAdminCalcHashFromFileHandle(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.cat_admin_calc_hash_from_file_handle(m, false));
}

void crypt32_CryptCATAdminAcquireContext2(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.cat_admin_acquire_context(m, true));
}

void crypt32_CryptCATAdminCalcHashFromFileHandle2(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.cat_admin_calc_hash_from_file_handle(m, true));
}

void crypt32_CryptCATAdminEnumCatalogFromHash(Marshaler& m){
            for (u32 i = 0; i < 5; ++i) (void)m.arg(i);
            m.set_return(0);
        }

void crypt32_CryptCATAdminReleaseCatalogContext(Marshaler& m){ (void)m.arg(0); (void)m.arg(1); (void)m.arg(2); m.set_return(1); }

void crypt32_CryptCATAdminReleaseContext(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.cat_admin_release_context(m));
}

void crypt32_CryptCATCatalogInfoFromContext(Marshaler& m){
            (void)m.arg(0); (void)m.arg(1); (void)m.arg(2);
            set_last_error(1168u);
            m.set_return(0);
        }

// BOOL CertCompareCertificate(DWORD, PCERT_INFO, PCERT_INFO) (cert_subject.cpp)
void crypt32_CertCompareCertificate(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.cert_compare_certificate(m));
}

// PCCERT_CONTEXT CertGetSubjectCertificateFromStore(HCERTSTORE, DWORD, PCERT_INFO)
void crypt32_CertGetSubjectCertificateFromStore(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.cert_get_subject_certificate_from_store(m));
}

// BOOL CertFreeCRLContext(PCCRL_CONTEXT) / CertFreeCTLContext(PCCTL_CONTEXT).
// Learn: both always return TRUE. No store of this model holds CRLs or CTLs
// (CertEnumCRLsInStore), so no such context is ever handed out; measured
// with NULL: TRUE, last error untouched.
void crypt32_CertFreeCRLContext(Marshaler& m) {
    (void)m.arg_ptr(0);
    m.set_return(1);
}
void crypt32_CertFreeCTLContext(Marshaler& m) {
    (void)m.arg_ptr(0);
    m.set_return(1);
}

void crypt32_CryptEncodeObject(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.crypt_encode_object(m));
}

void crypt32_CryptImportPublicKeyInfo(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.crypt_import_public_key_info(m));
}

void crypt32_CryptImportPublicKeyInfoEx2(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.crypt_import_public_key_info_ex2(m));
}

void crypt32_CryptMsgOpenToDecode(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.crypt_msg_open_to_decode(m));
}

void crypt32_CryptMsgUpdate(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.crypt_msg_update(m));
}

void crypt32_CryptFindOIDInfo(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.crypt_find_oid_info(m));
}

void crypt32_CryptEnumOIDInfo(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.crypt_enum_oid_info(m));
}

// Rows in registration order: a thunk's address is its position.
void crypt32_CertEnumCRLsInStore(Marshaler& m, Crypt32Manager& mgr) {
    m.set_return(mgr.cert_enum_crls_in_store(m));
}

constexpr ExportRow<Crypt32Manager> kCrypt32Exports[] = {
    row<Crypt32Manager, impl_CryptProtectData>("CryptProtectData", 1, 28),
    row<Crypt32Manager, impl_CryptUnprotectData>("CryptUnprotectData", 2, 28),
    row<Crypt32Manager, crypt32_CertOpenSystemStoreA>("CertOpenSystemStoreA", 0, 8),
    row<Crypt32Manager, crypt32_CertOpenStore>("CertOpenStore", 3, 20),
    row<Crypt32Manager, impl_CertCloseStore>("CertCloseStore", 4, 8),
    row<Crypt32Manager, impl_CertFindCertificateInStore>("CertFindCertificateInStore", 5, 24),
    row<Crypt32Manager, impl_CertFreeCertificateContext>("CertFreeCertificateContext", 6, 4),
    row<Crypt32Manager, impl_CertDuplicateCertificateContext>("CertDuplicateCertificateContext", 0, 4),
    row<Crypt32Manager, impl_CertGetCertificateChain>("CertGetCertificateChain", 7, 32),
    row<Crypt32Manager, impl_CertFreeCertificateChain>("CertFreeCertificateChain", 8, 4),
    row<Crypt32Manager, crypt32_CertDuplicateCertificateChain>("CertDuplicateCertificateChain", 0, 4),
    // HCERTCHAINENGINE create/free -- 2 args / 1 arg stdcall.
    row<Crypt32Manager, impl_CertCreateCertificateChainEngine>("CertCreateCertificateChainEngine", 0, 8),
    row<Crypt32Manager, impl_CertFreeCertificateChainEngine>("CertFreeCertificateChainEngine", 0, 4),
    // 6 args × 4 = 24 (Microsoft Learn wincrypt!CryptInstallOIDFunctionAddress)
    row<Crypt32Manager, impl_CryptInstallOIDFunctionAddress>("CryptInstallOIDFunctionAddress", 0, 24),
    row<Crypt32Manager, impl_CertVerifyCertificateChainPolicy>("CertVerifyCertificateChainPolicy", 9, 16),
    row<Crypt32Manager, impl_CryptStringToBinaryA>("CryptStringToBinaryA", 10, 28),
    row<Crypt32Manager, impl_CryptStringToBinaryW>("CryptStringToBinaryW", 0, 28),
    row<Crypt32Manager, impl_CryptBinaryToStringA>("CryptBinaryToStringA", 11, 20),
    row<Crypt32Manager, impl_CryptBinaryToStringW>("CryptBinaryToStringW", 0, 20),
    // 8 args × 4 = 32 (Microsoft Learn wincrypt!CryptDecodeObjectEx)
    row<Crypt32Manager, impl_CryptDecodeObjectEx>("CryptDecodeObjectEx", 12, 32),
    // PCERT_EXTENSION CertFindExtension(LPCSTR, DWORD, CERT_EXTENSION[])
    row<Crypt32Manager, impl_CertFindExtension>("CertFindExtension", 0, 12),
    row<Crypt32Manager, impl_CryptEncodeObjectEx>("CryptEncodeObjectEx", 13, 28),
    row<Crypt32Manager, impl_PFXImportCertStore>("PFXImportCertStore", 14, 12),
    // BOOL PFXIsPFXBlob(CRYPT_DATA_BLOB* pPFX)
    row<Crypt32Manager, impl_PFXIsPFXBlob>("PFXIsPFXBlob", 0, 4),
    row<Crypt32Manager, impl_CertAddCertificateContextToStore>("CertAddCertificateContextToStore", 15, 16),
    row<Crypt32Manager, impl_CertCreateCertificateContext>("CertCreateCertificateContext", 16, 12),
    row<Crypt32Manager, impl_CertOpenSystemStoreW>("CertOpenSystemStoreW", 17, 8),
    row<Crypt32Manager, impl_CertEnumCertificatesInStore>("CertEnumCertificatesInStore", 18, 8),
    row<Crypt32Manager, crypt32_CertGetIssuerCertificateFromStore>("CertGetIssuerCertificateFromStore", 0, 16),
    row<Crypt32Manager, crypt32_CertVerifySubjectCertificateContext>("CertVerifySubjectCertificateContext", 0, 12),
    row<Crypt32Manager, impl_CertComparePublicKeyInfo>("CertComparePublicKeyInfo", 0, 12),
    row<Crypt32Manager, crypt32_CryptInitOIDFunctionSet>("CryptInitOIDFunctionSet", 0, 8),
    row<Crypt32Manager, crypt32_CryptGetOIDFunctionAddress>("CryptGetOIDFunctionAddress", 0, 24),
    row<Crypt32Manager, impl_CertDeleteCertificateFromStore>("CertDeleteCertificateFromStore", 19, 4),

    // -------------------------------------------------------------------------
    // Default-fail stubs -- apps that exercise these paths will get a clear
    // ERROR_NOT_SUPPORTED rather than a silent NULL/garbage.
    // -------------------------------------------------------------------------
    row<Crypt32Manager, crypt32_CertSetCertificateContextProperty>("CertSetCertificateContextProperty", 0, 16),
    row<Crypt32Manager, crypt32_CertSetEnhancedKeyUsage>("CertSetEnhancedKeyUsage", 0, 8),
    row<Crypt32Manager, crypt32_CryptHashCertificate2>("CryptHashCertificate2", 0, 28),
    row<Crypt32Manager, crypt32_CryptHashCertificate>("CryptHashCertificate", 0, 28),
    row<Crypt32Manager, impl_CertGetPublicKeyLength>("CertGetPublicKeyLength", 0, 8),
    row<Crypt32Manager, impl_CertRDNValueToStrA>("CertRDNValueToStrA", 0, 16),
    row<Crypt32Manager, impl_CertRDNValueToStrW>("CertRDNValueToStrW", 0, 16),
    row<Crypt32Manager, crypt32_CertSerializeCertificateStoreElement>("CertSerializeCertificateStoreElement", 0, 16),
    row<Crypt32Manager, crypt32_CertAddSerializedElementToStore>("CertAddSerializedElementToStore", 0, 32),
    row<Crypt32Manager, crypt32_CertStrToNameA>("CertStrToNameA", 0, 28),
    row<Crypt32Manager, crypt32_CertCreateSelfSignCertificate>("CertCreateSelfSignCertificate", 0, 32),

    // ------------------------------------------------------------------------
    // Wave 5: crypt32 + wintrust + cat admin stubs
    // ------------------------------------------------------------------------
    row<Crypt32Manager, impl_CertAddEncodedCertificateToStore>("CertAddEncodedCertificateToStore", 0, 24),
    row<Crypt32Manager, impl_CertAddStoreToCollection>("CertAddStoreToCollection", 0, 16),
    row<Crypt32Manager, impl_CertCompareCertificateName>("CertCompareCertificateName", 0, 12),
    row<Crypt32Manager, crypt32_CertControlStore>("CertControlStore", 0, 16),
    row<Crypt32Manager, crypt32_CertFindChainInStore>("CertFindChainInStore", 0, 24),
    row<Crypt32Manager, crypt32_CertGetCertificateContextProperty>("CertGetCertificateContextProperty", 0, 16),
    row<Crypt32Manager, crypt32_CertGetEnhancedKeyUsage>("CertGetEnhancedKeyUsage", 0, 16),
    row<Crypt32Manager, impl_CertGetIntendedKeyUsage>("CertGetIntendedKeyUsage", 0, 16),
    row<Crypt32Manager, crypt32_CertGetNameStringA>("CertGetNameStringA", 0, 24),
    row<Crypt32Manager, crypt32_CertGetNameStringW>("CertGetNameStringW", 0, 24),
    row<Crypt32Manager, crypt32_CertNameToStrA>("CertNameToStrA", 0, 20),
    row<Crypt32Manager, crypt32_CertNameToStrW>("CertNameToStrW", 0, 20),
    row<Crypt32Manager, crypt32_CryptMemFree>("CryptMemFree", 0, 4),
    row<Crypt32Manager, crypt32_CertVerifyTimeValidity>("CertVerifyTimeValidity", 0, 8),
    row<Crypt32Manager, crypt32_CryptAcquireCertificatePrivateKey>("CryptAcquireCertificatePrivateKey", 0, 24),
    row<Crypt32Manager, crypt32_CryptMsgClose>("CryptMsgClose", 0, 4),
    row<Crypt32Manager, crypt32_CryptMsgGetParam>("CryptMsgGetParam", 0, 20),
    // One slot: its ordinal is message_control_ordinal(guest_is_64bit).
    row<Crypt32Manager, crypt32_CryptMsgControl>("CryptMsgControl", message_control_ordinal(true), 16, Bits::X64),
    row<Crypt32Manager, crypt32_CryptMsgControl>("CryptMsgControl", message_control_ordinal(false), 16, Bits::X86),
    row<Crypt32Manager, crypt32_CryptMsgGetAndVerifySigner>("CryptMsgGetAndVerifySigner", 0, 24),
    row<Crypt32Manager, crypt32_CryptHashPublicKeyInfo>("CryptHashPublicKeyInfo", 0, 28),
    row<Crypt32Manager, crypt32_CryptDecodeObject>("CryptDecodeObject", 0, 28),
    row<Crypt32Manager, crypt32_CryptProtectMemory>("CryptProtectMemory", 0, 12),
    row<Crypt32Manager, crypt32_CryptUnprotectMemory>("CryptUnprotectMemory", 0, 12),
    row<Crypt32Manager, crypt32_CryptQueryObject>("CryptQueryObject", 0, 44),
    row<Crypt32Manager, crypt32_CryptVerifyCertificateSignatureEx>("CryptVerifyCertificateSignatureEx", 0, 32),
    row<Crypt32Manager, crypt32_WinVerifyTrust>("WinVerifyTrust", 0, 12),
    row<Crypt32Manager, crypt32_WTHelperGetProvCertFromChain>("WTHelperGetProvCertFromChain", 0, 8),
    row<Crypt32Manager, crypt32_WTHelperGetProvSignerFromChain>("WTHelperGetProvSignerFromChain", 0, 16),
    row<Crypt32Manager, crypt32_WTHelperProvDataFromStateData>("WTHelperProvDataFromStateData", 0, 4),
    row<Crypt32Manager, crypt32_CryptCATAdminAcquireContext>("CryptCATAdminAcquireContext", 0, 12),
    row<Crypt32Manager, crypt32_CryptCATAdminCalcHashFromFileHandle>("CryptCATAdminCalcHashFromFileHandle", 0, 16),
    row<Crypt32Manager, crypt32_CryptCATAdminEnumCatalogFromHash>("CryptCATAdminEnumCatalogFromHash", 0, 20),
    row<Crypt32Manager, crypt32_CryptCATAdminReleaseCatalogContext>("CryptCATAdminReleaseCatalogContext", 0, 12),
    row<Crypt32Manager, crypt32_CryptCATAdminReleaseContext>("CryptCATAdminReleaseContext", 0, 8),
    row<Crypt32Manager, crypt32_CryptCATCatalogInfoFromContext>("CryptCATCatalogInfoFromContext", 0, 12),
    row<Crypt32Manager, crypt32_CertEnumCRLsInStore>("CertEnumCRLsInStore", 0, 8),
    // stdcall byte counts: the SDK's x86 crypt32.lib decorations.
    row<Crypt32Manager, crypt32_CertCompareCertificate>("CertCompareCertificate", 0, 12),
    row<Crypt32Manager, crypt32_CertFreeCRLContext>("CertFreeCRLContext", 0, 4),
    row<Crypt32Manager, crypt32_CertFreeCTLContext>("CertFreeCTLContext", 0, 4),
    row<Crypt32Manager, crypt32_CertGetSubjectCertificateFromStore>("CertGetSubjectCertificateFromStore", 0, 12),
    row<Crypt32Manager, crypt32_CryptEncodeObject>("CryptEncodeObject", 0, 20),
    row<Crypt32Manager, crypt32_CryptImportPublicKeyInfo>("CryptImportPublicKeyInfo", 0, 16),
    row<Crypt32Manager, crypt32_CryptImportPublicKeyInfoEx2>("CryptImportPublicKeyInfoEx2", 0, 20),
    row<Crypt32Manager, crypt32_CryptMsgOpenToDecode>("CryptMsgOpenToDecode", 0, 24),
    row<Crypt32Manager, crypt32_CryptMsgUpdate>("CryptMsgUpdate", 0, 16),
    // The catalog-admin rows above are wintrust.dll exports; these two
    // complete that set the same way (the wintrust table serves guests).
    row<Crypt32Manager, crypt32_CryptCATAdminAcquireContext2>("CryptCATAdminAcquireContext2", 0, 20),
    row<Crypt32Manager, crypt32_CryptCATAdminCalcHashFromFileHandle2>("CryptCATAdminCalcHashFromFileHandle2", 0, 20),
    // wincrypt.h prototypes: three and four DWORD-sized arguments.
    row<Crypt32Manager, crypt32_CryptFindOIDInfo>("CryptFindOIDInfo", 0, 12),
    row<Crypt32Manager, crypt32_CryptEnumOIDInfo>("CryptEnumOIDInfo", 0, 16),
};

}  // namespace

DllExports create_crypt32_thunks(Crypt32Manager& mgr, bool guest_is_64bit) {
    DllExports exports;
    exports.entries.reserve(18);

    append_rows(exports, kCrypt32Exports, mgr, guest_is_64bit);

    return exports;
}

} // namespace vitreo::winapi::crypt32
