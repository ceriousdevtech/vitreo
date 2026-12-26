/* In-process replay shim (see windows.h): the bcrypt.h surface the probe
 * uses. Constants are copied from the SDK by the generator; declarations
 * follow Microsoft Learn. Each function is implemented in
 * test_bcrypt_ecc.cpp over BcryptManager and guest memory. */
#pragma once
#include "bcrypt_sdk_constants.h"

typedef PVOID BCRYPT_HANDLE;
typedef PVOID BCRYPT_ALG_HANDLE;
typedef PVOID BCRYPT_KEY_HANDLE;
typedef PVOID BCRYPT_SECRET_HANDLE;
typedef PVOID BCRYPT_HASH_HANDLE;

typedef struct _BCryptBuffer {
    ULONG cbBuffer;
    ULONG BufferType;
    PVOID pvBuffer;
} BCryptBuffer;

typedef struct _BCryptBufferDesc {
    ULONG ulVersion;
    ULONG cBuffers;
    BCryptBuffer* pBuffers;
} BCryptBufferDesc;

typedef struct _BCRYPT_ECCKEY_BLOB {
    ULONG dwMagic;
    ULONG cbKey;
} BCRYPT_ECCKEY_BLOB;

#define BCryptOpenAlgorithmProvider replay_BCryptOpenAlgorithmProvider
#define BCryptCloseAlgorithmProvider replay_BCryptCloseAlgorithmProvider
#define BCryptGetProperty replay_BCryptGetProperty
#define BCryptSetProperty replay_BCryptSetProperty
#define BCryptGenerateKeyPair replay_BCryptGenerateKeyPair
#define BCryptFinalizeKeyPair replay_BCryptFinalizeKeyPair
#define BCryptExportKey replay_BCryptExportKey
#define BCryptImportKeyPair replay_BCryptImportKeyPair
#define BCryptImportKey replay_BCryptImportKey
#define BCryptGenerateSymmetricKey replay_BCryptGenerateSymmetricKey
#define BCryptSecretAgreement replay_BCryptSecretAgreement
#define BCryptDestroySecret replay_BCryptDestroySecret
#define BCryptDestroyKey replay_BCryptDestroyKey
#define BCryptDeriveKey replay_BCryptDeriveKey
#define BCryptSignHash replay_BCryptSignHash
#define BCryptVerifySignature replay_BCryptVerifySignature
#define BCryptEncrypt replay_BCryptEncrypt
#define BCryptDecrypt replay_BCryptDecrypt
#define BCryptCreateHash replay_BCryptCreateHash
#define BCryptDestroyHash replay_BCryptDestroyHash

#ifdef __cplusplus
extern "C" {
#endif
NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE* phAlgorithm, LPCWSTR pszAlgId,
                                     LPCWSTR pszImplementation, ULONG dwFlags);
NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE hAlgorithm, ULONG dwFlags);
NTSTATUS BCryptGetProperty(BCRYPT_HANDLE hObject, LPCWSTR pszProperty, PUCHAR pbOutput,
                           ULONG cbOutput, ULONG* pcbResult, ULONG dwFlags);
NTSTATUS BCryptSetProperty(BCRYPT_HANDLE hObject, LPCWSTR pszProperty, PUCHAR pbInput,
                           ULONG cbInput, ULONG dwFlags);
NTSTATUS BCryptGenerateKeyPair(BCRYPT_ALG_HANDLE hAlgorithm, BCRYPT_KEY_HANDLE* phKey,
                               ULONG dwLength, ULONG dwFlags);
NTSTATUS BCryptFinalizeKeyPair(BCRYPT_KEY_HANDLE hKey, ULONG dwFlags);
NTSTATUS BCryptExportKey(BCRYPT_KEY_HANDLE hKey, BCRYPT_KEY_HANDLE hExportKey,
                         LPCWSTR pszBlobType, PUCHAR pbOutput, ULONG cbOutput,
                         ULONG* pcbResult, ULONG dwFlags);
NTSTATUS BCryptImportKeyPair(BCRYPT_ALG_HANDLE hAlgorithm, BCRYPT_KEY_HANDLE hImportKey,
                             LPCWSTR pszBlobType, BCRYPT_KEY_HANDLE* phKey, PUCHAR pbInput,
                             ULONG cbInput, ULONG dwFlags);
NTSTATUS BCryptImportKey(BCRYPT_ALG_HANDLE hAlgorithm, BCRYPT_KEY_HANDLE hImportKey,
                         LPCWSTR pszBlobType, BCRYPT_KEY_HANDLE* phKey, PUCHAR pbKeyObject,
                         ULONG cbKeyObject, PUCHAR pbInput, ULONG cbInput, ULONG dwFlags);
NTSTATUS BCryptGenerateSymmetricKey(BCRYPT_ALG_HANDLE hAlgorithm, BCRYPT_KEY_HANDLE* phKey,
                                    PUCHAR pbKeyObject, ULONG cbKeyObject, PUCHAR pbSecret,
                                    ULONG cbSecret, ULONG dwFlags);
NTSTATUS BCryptSecretAgreement(BCRYPT_KEY_HANDLE hPrivKey, BCRYPT_KEY_HANDLE hPubKey,
                               BCRYPT_SECRET_HANDLE* phAgreedSecret, ULONG dwFlags);
NTSTATUS BCryptDestroySecret(BCRYPT_SECRET_HANDLE hSecret);
NTSTATUS BCryptDestroyKey(BCRYPT_KEY_HANDLE hKey);
NTSTATUS BCryptDeriveKey(BCRYPT_SECRET_HANDLE hSharedSecret, LPCWSTR pwszKDF,
                         BCryptBufferDesc* pParameterList, PUCHAR pbDerivedKey,
                         ULONG cbDerivedKey, ULONG* pcbResult, ULONG dwFlags);
NTSTATUS BCryptSignHash(BCRYPT_KEY_HANDLE hKey, VOID* pPaddingInfo, PUCHAR pbInput,
                        ULONG cbInput, PUCHAR pbOutput, ULONG cbOutput, ULONG* pcbResult,
                        ULONG dwFlags);
NTSTATUS BCryptVerifySignature(BCRYPT_KEY_HANDLE hKey, VOID* pPaddingInfo, PUCHAR pbHash,
                               ULONG cbHash, PUCHAR pbSignature, ULONG cbSignature,
                               ULONG dwFlags);
NTSTATUS BCryptEncrypt(BCRYPT_KEY_HANDLE hKey, PUCHAR pbInput, ULONG cbInput, VOID* pPaddingInfo,
                       PUCHAR pbIV, ULONG cbIV, PUCHAR pbOutput, ULONG cbOutput, ULONG* pcbResult,
                       ULONG dwFlags);
NTSTATUS BCryptDecrypt(BCRYPT_KEY_HANDLE hKey, PUCHAR pbInput, ULONG cbInput, VOID* pPaddingInfo,
                       PUCHAR pbIV, ULONG cbIV, PUCHAR pbOutput, ULONG cbOutput, ULONG* pcbResult,
                       ULONG dwFlags);
NTSTATUS BCryptCreateHash(BCRYPT_ALG_HANDLE hAlgorithm, BCRYPT_HASH_HANDLE* phHash, PUCHAR pbHashObject,
                          ULONG cbHashObject, PUCHAR pbSecret, ULONG cbSecret, ULONG dwFlags);
NTSTATUS BCryptDestroyHash(BCRYPT_HASH_HANDLE hHash);
#ifdef __cplusplus
}
#endif
