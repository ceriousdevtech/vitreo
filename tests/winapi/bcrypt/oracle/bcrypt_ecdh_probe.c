/* bcrypt ECC contract probe: ECDH/ECDSA providers, key pairs, ECC blobs,
 * secret agreement, every BCryptDeriveKey KDF, ECDSA sign/verify.
 *
 * Every output line is "label status cbResult hexbytes" and deterministic:
 * all derived outputs use FIXED imported key pairs from
 * bcrypt_ecdh_vectors.h (inputs only). Random keys print only sizes, magics
 * and statuses. Build:
 *   x86_64-w64-mingw32-gcc -O1 -o bcrypt_ecdh_probe64.exe bcrypt_ecdh_probe.c -lbcrypt
 *   i686-w64-mingw32-gcc   -O1 -o bcrypt_ecdh_probe32.exe bcrypt_ecdh_probe.c -lbcrypt
 * Expected: bcrypt_ecdh_probe.expected (x64), bcrypt_ecdh_probe.x86.expected.
 */
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <stdlib.h>
#include "bcrypt_ecdh_vectors.h"

/* Windows SDK 10.0.26100.0 shared/bcrypt.h values, for older mingw headers. */
#ifndef BCRYPT_KDF_RAW_SECRET
#define BCRYPT_KDF_RAW_SECRET L"TRUNCATE"
#endif
#ifndef BCRYPT_KDF_HKDF
#define BCRYPT_KDF_HKDF L"HKDF"
#endif
#ifndef KDF_HKDF_INFO
#define KDF_HKDF_INFO 0x14
#endif
#ifndef KDF_TLS_PRF_PROTOCOL
#define KDF_TLS_PRF_PROTOCOL 0x7
#endif
#define P_ECDH_ALG ((BCRYPT_ALG_HANDLE)(ULONG_PTR)0x291)
#define P_ECDH_P256_ALG ((BCRYPT_ALG_HANDLE)(ULONG_PTR)0x2a1)
#define P_ECDSA_ALG ((BCRYPT_ALG_HANDLE)(ULONG_PTR)0xf1)
#define P_ECDSA_P256_ALG ((BCRYPT_ALG_HANDLE)(ULONG_PTR)0x2e1)
#define W_HKDF_HASH L"HkdfHashAlgorithm"
#define W_HKDF_SALT L"HkdfSaltAndFinalize"
#define W_HKDF_PRK L"HkdfPrkAndFinalize"
#define W_CURVE L"ECCCurveName"
#define W_CURVE_LIST L"ECCCurveNameList"
#define W_FULLPUB L"ECCFULLPUBLICBLOB"
#define W_FULLPRIV L"ECCFULLPRIVATEBLOB"
#define M_ECDH_PUB_GENERIC 0x504B4345u
#define M_ECDH_PRIV_GENERIC 0x564B4345u
#define M_ECDSA_PUB_GENERIC 0x50444345u
#define M_ECDSA_PRIV_GENERIC 0x56444345u

typedef struct { ULONG count; LPWSTR *names; } CurveNames;

static void hex(const unsigned char *p, ULONG n) {
    ULONG i;
    if (!p || !n) { printf("-"); return; }
    for (i = 0; i < n; ++i) printf("%02x", p[i]);
}

static void line(const char *label, NTSTATUS st, ULONG cb, const unsigned char *p, ULONG n) {
    printf("%s %08lx %lu ", label, (unsigned long)st, (unsigned long)cb);
    hex(p, n);
    printf("\n");
}

typedef struct {
    const char *name;
    const wchar_t *ecdh, *ecdsa, *curve;
    ULONG bits, n;
    const unsigned char *ad, *ax, *ay, *bd, *bx, *by, *order;
    ULONG dh_pub, dh_priv, ds_pub, ds_priv;
} Curve;

static const Curve kCurves[3] = {
    {"P256", L"ECDH_P256", L"ECDSA_P256", L"nistP256", 256, 32, kP256_A_D, kP256_A_X, kP256_A_Y,
     kP256_B_D, kP256_B_X, kP256_B_Y, kP256_ORDER, 0x314B4345, 0x324B4345, 0x31534345, 0x32534345},
    {"P384", L"ECDH_P384", L"ECDSA_P384", L"nistP384", 384, 48, kP384_A_D, kP384_A_X, kP384_A_Y,
     kP384_B_D, kP384_B_X, kP384_B_Y, kP384_ORDER, 0x334B4345, 0x344B4345, 0x33534345, 0x34534345},
    {"P521", L"ECDH_P521", L"ECDSA_P521", L"nistP521", 521, 66, kP521_A_D, kP521_A_X, kP521_A_Y,
     kP521_B_D, kP521_B_X, kP521_B_Y, kP521_ORDER, 0x354B4345, 0x364B4345, 0x35534345, 0x36534345},
};

/* Builds BCRYPT_ECCKEY_BLOB || X || Y [|| d]; returns its size. */
static ULONG blob(unsigned char *out, ULONG magic, ULONG n, const unsigned char *x,
                  const unsigned char *y, const unsigned char *d) {
    BCRYPT_ECCKEY_BLOB h;
    h.dwMagic = magic;
    h.cbKey = n;
    memcpy(out, &h, sizeof(h));
    memcpy(out + 8, x, n);
    memcpy(out + 8 + n, y, n);
    if (d) memcpy(out + 8 + 2 * n, d, n);
    return 8 + (d ? 3 : 2) * n;
}

static NTSTATUS import_key(BCRYPT_ALG_HANDLE alg, LPCWSTR type, const unsigned char *b, ULONG cb,
                           BCRYPT_KEY_HANDLE *key) {
    *key = NULL;
    return BCryptImportKeyPair(alg, NULL, type, key, (PUCHAR)b, cb, 0);
}

static void prop(const char *label, BCRYPT_HANDLE h, LPCWSTR name) {
    static unsigned char out[4096];
    char l[128];
    ULONG cb = 0xdead;
    NTSTATUS st = BCryptGetProperty(h, name, NULL, 0, &cb, 0);
    snprintf(l, sizeof(l), "%s.size", label);
    line(l, st, cb, NULL, 0);
    memset(out, 0xcc, sizeof(out));
    cb = 0xdead;
    st = BCryptGetProperty(h, name, out, sizeof(out), &cb, 0);
    if (st == 0 && wcscmp(name, W_CURVE_LIST) == 0) {
        CurveNames *names = (CurveNames *)out;
        ULONG i;
        printf("%s %08lx %lu count=%lu", label, (unsigned long)st, (unsigned long)cb,
               (unsigned long)names->count);
        for (i = 0; i < names->count; ++i) printf(" %ls", names->names[i]);
        printf("\n");
        return;
    }
    if (!wcscmp(name, L"ProviderHandle")) {
        line(label, st, cb, NULL, 0);
        return;
    }
    line(label, st, cb, st == 0 ? out : NULL, st == 0 && cb < sizeof(out) ? cb : 0);
    if (st == 0 && cb > 1) {
        cb = 0xdead;
        st = BCryptGetProperty(h, name, out, 1, &cb, 0);
        snprintf(l, sizeof(l), "%s.short", label);
        line(l, st, cb, NULL, 0);
    }
}

static const wchar_t *kProps[] = {
    L"ObjectLength", L"KeyLengths", L"AlgorithmName", L"ECCCurveName", L"BlockLength",
    L"HashDigestLength", L"KeyLength", L"KeyStrength", L"ChainingMode", L"ECCParameters",
    L"SignatureLength", L"PaddingSchemes", L"DHParameters", L"MessageBlockLength",
    L"BlockSizeList", L"EffectiveKeyLength", L"HashBlockLength", L"KeyObjectLength",
    L"ProviderHandle", L"PublicKeyLength", L"ECCCurveNameList", L"MultiObjectLength",
};

static void props(const char *prefix, BCRYPT_HANDLE h) {
    unsigned i;
    char l[128];
    for (i = 0; i < sizeof(kProps) / sizeof(kProps[0]); ++i) {
        char nm[64];
        snprintf(nm, sizeof(nm), "%ls", kProps[i]);
        snprintf(l, sizeof(l), "%s.%s", prefix, nm);
        prop(l, h, kProps[i]);
    }
}

static void export_key(const char *label, BCRYPT_KEY_HANDLE k, LPCWSTR type, ULONG cbOut,
                       int nullOut, int full) {
    unsigned char out[1024];
    ULONG cb = 0xdead;
    NTSTATUS st;
    memset(out, 0xcc, sizeof(out));
    st = BCryptExportKey(k, NULL, type, nullOut ? NULL : out, cbOut, &cb, 0);
    /* full: print the bytes (fixed keys); otherwise the 8-byte header only. */
    line(label, st, cb, nullOut || st ? NULL : out, nullOut || st ? 0 : (full ? cb : 8));
}

/* When set, every kdf() call runs on a fresh secret agreed from these keys,
 * so one failing call cannot affect the next line. */
static BCRYPT_KEY_HANDLE g_priv, g_pub;

static void kdf(const char *label, BCRYPT_SECRET_HANDLE s, LPCWSTR name, BCryptBuffer *bufs,
                ULONG count, ULONG cbOut, int nullOut, ULONG flags) {
    BCryptBufferDesc d;
    static unsigned char out[9000];
    ULONG cb = 0xdead;
    NTSTATUS st;
    BCRYPT_SECRET_HANDLE fresh = NULL;
    if (g_priv && BCryptSecretAgreement(g_priv, g_pub, &fresh, 0) == 0) s = fresh;
    d.ulVersion = BCRYPTBUFFER_VERSION;
    d.cBuffers = count;
    d.pBuffers = bufs;
    memset(out, 0xcc, sizeof(out));
    st = BCryptDeriveKey(s, name, bufs ? &d : NULL, nullOut ? NULL : out, cbOut, &cb, flags);
    line(label, st, cb, nullOut ? NULL : out, nullOut ? 0 : (cbOut < 300 ? cbOut : 300));
    if (fresh) BCryptDestroySecret(fresh);
}

#define B(t, p, n) {(ULONG)(n), (ULONG)(t), (PVOID)(p)}
#define WB(t, w) B(t, w, (wcslen(w) + 1) * sizeof(wchar_t))

static unsigned char seed64[64], pre1[] = {0x04, 0x05}, pre2[] = {0x20, 0x21, 0x22, 0x23};
static unsigned char app1[] = {0x01}, app2[] = {0x10, 0x11, 0x12}, hkey[] = "hmac key bytes";
static unsigned char algid[] = "AES-256", partyu[] = "Alice", partyv[] = "Bob";
static unsigned char supppub[] = {0, 0, 1, 0}, supppriv[] = "private";
static char tlslabel[] = "master secret";

static void kdf_matrix(const char *c, BCRYPT_SECRET_HANDLE s, int full) {
    char l[96];
    DWORD p_ssl3 = 0x300, p_tls10 = 0x301, p_tls11 = 0x302, p_tls12 = 0x303, p_dtls = 0xfeff, p_ssl2 = 2,
          p_bad = 0x304;
#define L(x) (snprintf(l, sizeof(l), "%s.%s", c, x), l)
    kdf(L("raw"), s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 66, 0, 0);
    {
        BCryptBuffer b[] = {WB(KDF_HASH_ALGORITHM, L"SHA256")};
        kdf(L("hash.sha256"), s, BCRYPT_KDF_HASH, b, 1, 32, 0, 0);
    }
    {
        BCryptBuffer b[] = {B(KDF_ALGORITHMID, algid, 7), B(KDF_PARTYUINFO, partyu, 5),
                            B(KDF_PARTYVINFO, partyv, 3)};
        kdf(L("concat.32"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 32, 0, 0);
        kdf(L("concat.100"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 100, 0, 0);
    }
    {
        BCryptBuffer b[] = {B(KDF_TLS_PRF_LABEL, tlslabel, 13), B(KDF_TLS_PRF_SEED, seed64, 64),
                            B(KDF_TLS_PRF_PROTOCOL, &p_tls12, 4)};
        kdf(L("tls12"), s, BCRYPT_KDF_TLS_PRF, b, 3, 48, 0, 0);
    }
    if (!full) return;

    kdf(L("raw.size"), s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 0, 1, 0);
    kdf(L("raw.short"), s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 5, 0, 0);
    kdf(L("raw.flag"), s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 32, 0, 1);
    kdf(L("hash.default"), s, BCRYPT_KDF_HASH, NULL, 0, 32, 0, 0);
    kdf(L("hash.size"), s, BCRYPT_KDF_HASH, NULL, 0, 0, 1, 0);
    kdf(L("hash.short"), s, BCRYPT_KDF_HASH, NULL, 0, 7, 0, 0);
    kdf(L("hash.flag"), s, BCRYPT_KDF_HASH, NULL, 0, 32, 0, 1);
    kdf(L("hash.flag2"), s, BCRYPT_KDF_HASH, NULL, 0, 32, 0, 2);
    {
        const wchar_t *hashes[] = {L"SHA1", L"SHA384", L"SHA512", L"MD5", L"MD4", L"MD2",
                                   L"SHA3-256", L"SHA3-384", L"SHA3-512", L"AES", L"sha256", L"FOO",
                                   L"AES-CMAC", L"ECDH_P256"};
        unsigned i;
        for (i = 0; i < sizeof(hashes) / sizeof(hashes[0]); ++i) {
            BCryptBuffer b[] = {WB(KDF_HASH_ALGORITHM, hashes[i])};
            char nm[48];
            snprintf(nm, sizeof(nm), "hash.%ls", hashes[i]);
            kdf(L(nm), s, BCRYPT_KDF_HASH, b, 1, 64, 0, 0);
        }
    }
    {
        BCryptBuffer b[] = {B(KDF_SECRET_APPEND, app1, 1), B(KDF_SECRET_PREPEND, pre1, 2),
                            B(KDF_SECRET_APPEND, app2, 3), B(KDF_SECRET_PREPEND, pre2, 4),
                            WB(KDF_HASH_ALGORITHM, L"SHA256")};
        kdf(L("hash.prepapp"), s, BCRYPT_KDF_HASH, b, 5, 32, 0, 0);
        kdf(L("hmac.prepapp"), s, BCRYPT_KDF_HMAC, b, 5, 32, 0, 0);
    }
    {
        BCryptBuffer b[] = {WB(KDF_HASH_ALGORITHM, L"SHA256"), WB(KDF_HASH_ALGORITHM, L"SHA1")};
        kdf(L("hash.twoalg"), s, BCRYPT_KDF_HASH, b, 2, 32, 0, 0);
    }
    {
        BCryptBuffer b[] = {B(KDF_SECRET_PREPEND, NULL, 0), B(KDF_SECRET_APPEND, app1, 0)};
        kdf(L("hash.emptybufs"), s, BCRYPT_KDF_HASH, b, 2, 20, 0, 0);
    }
    {
        BCryptBuffer b[] = {B(KDF_HMAC_KEY, hkey, 14)};
        kdf(L("hash.hmackey"), s, BCRYPT_KDF_HASH, b, 1, 20, 0, 0);
        kdf(L("hmac.key"), s, BCRYPT_KDF_HMAC, b, 1, 20, 0, 0);
        kdf(L("hmac.key.flag"), s, BCRYPT_KDF_HMAC, b, 1, 20, 0, KDF_USE_SECRET_AS_HMAC_KEY_FLAG);
    }
    {
        BCryptBuffer b[] = {B(KDF_TLS_PRF_LABEL, tlslabel, 13)};
        kdf(L("hash.tlslabel"), s, BCRYPT_KDF_HASH, b, 1, 20, 0, 0);
    }
    {
        BCryptBuffer b[] = {B(0x99, app1, 1)};
        kdf(L("hash.unknownbuf"), s, BCRYPT_KDF_HASH, b, 1, 20, 0, 0);
    }
    {
        BCryptBuffer b[] = {WB(KDF_HASH_ALGORITHM, L"SHA256")};
        BCryptBufferDesc d = {1, 1, b};
        unsigned char out[32];
        ULONG cb = 0xdead;
        NTSTATUS st;
        BCRYPT_SECRET_HANDLE s0 = s;
        if (g_priv) BCryptSecretAgreement(g_priv, g_pub, &s, 0);
        st = BCryptDeriveKey(s, BCRYPT_KDF_HASH, &d, out, 32, &cb, 0);
        line(L("hash.version1"), st, cb, NULL, 0);
        d.ulVersion = 0;
        d.cBuffers = 0;
        d.pBuffers = NULL;
        cb = 0xdead;
        st = BCryptDeriveKey(s, BCRYPT_KDF_HASH, &d, out, 20, &cb, 0);
        line(L("hash.zerobufs"), st, cb, st ? NULL : out, st ? 0 : 20);
        cb = 0xdead;
        st = BCryptDeriveKey(s, BCRYPT_KDF_HASH, NULL, out, 20, NULL, 0);
        line(L("hash.nullpcb"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptDeriveKey(s, NULL, NULL, out, 20, &cb, 0);
        line(L("kdf.null"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptDeriveKey(s, L"FOO", NULL, out, 20, &cb, 0);
        line(L("kdf.foo"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptDeriveKey(s, L"hash", NULL, out, 20, &cb, 0);
        line(L("kdf.lowercase"), st, cb, st ? NULL : out, st ? 0 : 20);
        cb = 0xdead;
        st = BCryptDeriveKey(s, BCRYPT_KDF_HASH, NULL, out, 0, &cb, 0);
        line(L("hash.zerolen"), st, cb, NULL, 0);
        if (s != s0) BCryptDestroySecret(s);
        s = s0;
    }
    kdf(L("hmac.default"), s, BCRYPT_KDF_HMAC, NULL, 0, 20, 0, 0);
    kdf(L("hmac.flag"), s, BCRYPT_KDF_HMAC, NULL, 0, 20, 0, KDF_USE_SECRET_AS_HMAC_KEY_FLAG);
    kdf(L("hmac.size"), s, BCRYPT_KDF_HMAC, NULL, 0, 0, 1, 0);
    {
        BCryptBuffer b[] = {WB(KDF_HASH_ALGORITHM, L"SHA512"), B(KDF_HMAC_KEY, hkey, 14),
                            B(KDF_SECRET_PREPEND, pre1, 2)};
        kdf(L("hmac.sha512"), s, BCRYPT_KDF_HMAC, b, 3, 64, 0, 0);
        kdf(L("hmac.sha512.big"), s, BCRYPT_KDF_HMAC, b, 3, 80, 0, 0);
    }
    {
        BCryptBuffer b[] = {WB(KDF_HASH_ALGORITHM, L"SHA256"), B(KDF_SECRET_APPEND, app2, 3)};
        kdf(L("hmac.flag.sha256"), s, BCRYPT_KDF_HMAC, b, 2, 32, 0, KDF_USE_SECRET_AS_HMAC_KEY_FLAG);
    }
    {
        BCryptBuffer b[] = {B(KDF_HMAC_KEY, NULL, 0)};
        kdf(L("hmac.emptykey"), s, BCRYPT_KDF_HMAC, b, 1, 20, 0, 0);
    }
    /* TLS PRF */
    {
        struct { const char *n; DWORD *p; } protos[] = {{"none", NULL}, {"ssl2", &p_ssl2}, {"ssl3", &p_ssl3},
            {"tls10", &p_tls10}, {"tls11", &p_tls11}, {"tls12", &p_tls12}, {"dtls", &p_dtls}, {"bad", &p_bad}};
        unsigned i;
        for (i = 0; i < sizeof(protos) / sizeof(protos[0]); ++i) {
            BCryptBuffer b[] = {B(KDF_TLS_PRF_LABEL, tlslabel, 13), B(KDF_TLS_PRF_SEED, seed64, 64),
                                B(KDF_TLS_PRF_PROTOCOL, protos[i].p, 4)};
            char nm[48];
            snprintf(nm, sizeof(nm), "tls.%s", protos[i].n);
            kdf(L(nm), s, BCRYPT_KDF_TLS_PRF, b, protos[i].p ? 3 : 2, 48, 0, 0);
        }
    }
    {
        BCryptBuffer b[] = {B(KDF_TLS_PRF_LABEL, tlslabel, 13), B(KDF_TLS_PRF_SEED, seed64, 64),
                            B(KDF_TLS_PRF_PROTOCOL, &p_tls12, 4), WB(KDF_HASH_ALGORITHM, L"SHA384")};
        kdf(L("tls12.sha384"), s, BCRYPT_KDF_TLS_PRF, b, 4, 48, 0, 0);
        b[3].pvBuffer = (PVOID)L"SHA512";
        kdf(L("tls12.sha512"), s, BCRYPT_KDF_TLS_PRF, b, 4, 48, 0, 0);
        b[3].pvBuffer = (PVOID)L"SHA1";
        kdf(L("tls12.sha1"), s, BCRYPT_KDF_TLS_PRF, b, 4, 48, 0, 0);
        b[2].pvBuffer = &p_tls10;
        b[3].pvBuffer = (PVOID)L"SHA384";
        kdf(L("tls10.sha384"), s, BCRYPT_KDF_TLS_PRF, b, 4, 48, 0, 0);
        b[2].pvBuffer = &p_tls12;
        kdf(L("tls12.len32"), s, BCRYPT_KDF_TLS_PRF, b, 3, 32, 0, 0);
        kdf(L("tls12.len64"), s, BCRYPT_KDF_TLS_PRF, b, 3, 64, 0, 0);
        kdf(L("tls12.size"), s, BCRYPT_KDF_TLS_PRF, b, 3, 0, 1, 0);
        kdf(L("tls12.flag"), s, BCRYPT_KDF_TLS_PRF, b, 3, 48, 0, 1);
        b[1].cbBuffer = 32;
        kdf(L("tls12.seed32"), s, BCRYPT_KDF_TLS_PRF, b, 3, 48, 0, 0);
        b[1].cbBuffer = 64;
        b[2].cbBuffer = 2;
        kdf(L("tls12.proto2"), s, BCRYPT_KDF_TLS_PRF, b, 3, 48, 0, 0);
        b[2].cbBuffer = 4;
        kdf(L("tls.nolabel"), s, BCRYPT_KDF_TLS_PRF, b + 1, 2, 48, 0, 0);
        kdf(L("tls.noseed"), s, BCRYPT_KDF_TLS_PRF, b, 1, 48, 0, 0);
        kdf(L("tls.null"), s, BCRYPT_KDF_TLS_PRF, NULL, 0, 48, 0, 0);
    }
    {
        BCryptBuffer b[] = {B(KDF_TLS_PRF_LABEL, tlslabel, 0), B(KDF_TLS_PRF_SEED, seed64, 64),
                            B(KDF_TLS_PRF_PROTOCOL, &p_tls12, 4)};
        kdf(L("tls12.emptylabel"), s, BCRYPT_KDF_TLS_PRF, b, 3, 48, 0, 0);
    }
    /* SP800-56A concat */
    {
        BCryptBuffer b[] = {B(KDF_ALGORITHMID, algid, 7), B(KDF_PARTYUINFO, partyu, 5),
                            B(KDF_PARTYVINFO, partyv, 3), B(KDF_SUPPPUBINFO, supppub, 4),
                            B(KDF_SUPPPRIVINFO, supppriv, 7), WB(KDF_HASH_ALGORITHM, L"SHA1")};
        kdf(L("concat.supp"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 5, 32, 0, 0);
        kdf(L("concat.size"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 0, 1, 0);
        kdf(L("concat.16"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 16, 0, 0);
        kdf(L("concat.hash"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 6, 32, 0, 0);
        kdf(L("concat.flag"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 32, 0, 1);
        kdf(L("concat.noalgid"), s, BCRYPT_KDF_SP80056A_CONCAT, b + 1, 2, 32, 0, 0);
        kdf(L("concat.nov"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 2, 32, 0, 0);
        kdf(L("concat.null"), s, BCRYPT_KDF_SP80056A_CONCAT, NULL, 0, 32, 0, 0);
        kdf(L("concat.zero"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 0, 0, 0);
    }
    {
        BCryptBuffer b[] = {B(KDF_ALGORITHMID, algid, 0), B(KDF_PARTYUINFO, partyu, 0),
                            B(KDF_PARTYVINFO, partyv, 0)};
        kdf(L("concat.empty"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 32, 0, 0);
    }
    {
        BCryptBuffer b[] = {B(KDF_ALGORITHMID, algid, 7), B(KDF_PARTYUINFO, partyu, 5),
                            B(KDF_PARTYVINFO, partyv, 3), B(KDF_ALGORITHMID, partyu, 5)};
        kdf(L("concat.dup"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 4, 32, 0, 0);
    }
    {
        BCryptBuffer b[] = {B(KDF_HKDF_INFO, partyu, 5)};
        kdf(L("hkdf.unfinalized"), s, BCRYPT_KDF_HKDF, b, 1, 32, 0, 0);
    }
#undef L
}

static void hkdf_cases(const char *c, BCRYPT_KEY_HANDLE priv, BCRYPT_KEY_HANDLE pub) {
    BCRYPT_SECRET_HANDLE s = NULL;
    char l[96];
    unsigned char salt[] = "salty";
    unsigned char out[8];
    ULONG cb;
    NTSTATUS st;
    BCryptBuffer info[] = {B(KDF_HKDF_INFO, partyu, 5)};
#define L(x) (snprintf(l, sizeof(l), "%s.%s", c, x), l)
    /* SHA256 + salt */
    BCryptSecretAgreement(priv, pub, &s, 0);
    st = BCryptSetProperty(s, W_HKDF_SALT, salt, 5, 0);
    line(L("hkdf.salt.nohash"), st, 0, NULL, 0);
    st = BCryptSetProperty(s, W_HKDF_HASH, (PUCHAR)L"FOO", 8, 0);
    line(L("hkdf.hash.foo"), st, 0, NULL, 0);
    st = BCryptSetProperty(s, W_HKDF_HASH, (PUCHAR)L"AES", 8, 0);
    line(L("hkdf.hash.aes"), st, 0, NULL, 0);
    st = BCryptSetProperty(s, W_HKDF_HASH, (PUCHAR)L"SHA256", 14, 0);
    line(L("hkdf.hash.sha256"), st, 0, NULL, 0);
    cb = 0xdead;
    st = BCryptGetProperty(s, W_HKDF_HASH, out, sizeof(out), &cb, 0);
    line(L("hkdf.gethash"), st, cb, NULL, 0);
    kdf(L("hkdf.beforefinal"), s, BCRYPT_KDF_HKDF, info, 1, 32, 0, 0);
    st = BCryptSetProperty(s, W_HKDF_HASH, (PUCHAR)L"SHA384", 14, 0);
    line(L("hkdf.hash.again"), st, 0, NULL, 0);
    st = BCryptSetProperty(s, W_HKDF_HASH, (PUCHAR)L"SHA256", 14, 0);
    line(L("hkdf.hash.back"), st, 0, NULL, 0);
    st = BCryptSetProperty(s, W_HKDF_SALT, salt, 5, 0);
    line(L("hkdf.salt"), st, 0, NULL, 0);
    st = BCryptSetProperty(s, W_HKDF_SALT, salt, 5, 0);
    line(L("hkdf.salt.again"), st, 0, NULL, 0);
    st = BCryptSetProperty(s, W_HKDF_HASH, (PUCHAR)L"SHA256", 14, 0);
    line(L("hkdf.hash.afterfinal"), st, 0, NULL, 0);
    kdf(L("hkdf.42"), s, BCRYPT_KDF_HKDF, info, 1, 42, 0, 0);
    kdf(L("hkdf.noinfo"), s, BCRYPT_KDF_HKDF, NULL, 0, 42, 0, 0);
    kdf(L("hkdf.size"), s, BCRYPT_KDF_HKDF, info, 1, 0, 1, 0);
    kdf(L("hkdf.zero"), s, BCRYPT_KDF_HKDF, info, 1, 0, 0, 0);
    kdf(L("hkdf.big"), s, BCRYPT_KDF_HKDF, info, 1, 8161, 0, 0);
    kdf(L("hkdf.flag"), s, BCRYPT_KDF_HKDF, info, 1, 32, 0, 1);
    {
        BCryptBuffer two[] = {B(KDF_HKDF_INFO, partyu, 5), B(KDF_HKDF_INFO, partyv, 3)};
        BCryptBuffer other[] = {B(KDF_SECRET_PREPEND, pre1, 2)};
        kdf(L("hkdf.twoinfo"), s, BCRYPT_KDF_HKDF, two, 2, 32, 0, 0);
        kdf(L("hkdf.otherbuf"), s, BCRYPT_KDF_HKDF, other, 1, 32, 0, 0);
    }
    kdf(L("hkdf.final.hash"), s, BCRYPT_KDF_HASH, NULL, 0, 20, 0, 0);
    kdf(L("hkdf.final.raw"), s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 32, 0, 0);
    BCryptDestroySecret(s);
    /* SHA512 + PRK_AND_FINALIZE (no input) */
    s = NULL;
    BCryptSecretAgreement(priv, pub, &s, 0);
    BCryptSetProperty(s, W_HKDF_HASH, (PUCHAR)L"SHA512", 14, 0);
    st = BCryptSetProperty(s, W_HKDF_PRK, salt, 5, 0);
    line(L("hkdf.prk.input"), st, 0, NULL, 0);
    st = BCryptSetProperty(s, W_HKDF_PRK, NULL, 0, 0);
    line(L("hkdf.prk"), st, 0, NULL, 0);
    kdf(L("hkdf.prk.40"), s, BCRYPT_KDF_HKDF, info, 1, 40, 0, 0);
    BCryptDestroySecret(s);
    /* SHA1 + empty salt */
    s = NULL;
    BCryptSecretAgreement(priv, pub, &s, 0);
    BCryptSetProperty(s, W_HKDF_HASH, (PUCHAR)L"SHA1", 10, 0);
    st = BCryptSetProperty(s, W_HKDF_SALT, NULL, 0, 0);
    line(L("hkdf.nosalt"), st, 0, NULL, 0);
    kdf(L("hkdf.sha1.30"), s, BCRYPT_KDF_HKDF, info, 1, 30, 0, 0);
    BCryptDestroySecret(s);
#undef L
}

static void curve_section(const Curve *cv, int full) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE privA = NULL, pubB = NULL, privB = NULL, pubA = NULL;
    BCRYPT_SECRET_HANDLE s1 = NULL, s2 = NULL;
    unsigned char bl[256];
    ULONG n;
    char l[96];
    NTSTATUS st;
#define L(x) (snprintf(l, sizeof(l), "%s.%s", cv->name, x), l)
    st = BCryptOpenAlgorithmProvider(&alg, cv->ecdh, NULL, 0);
    line(L("open"), st, 0, NULL, 0);
    n = blob(bl, cv->dh_priv, cv->n, cv->ax, cv->ay, cv->ad);
    line(L("import.privA"), import_key(alg, BCRYPT_ECCPRIVATE_BLOB, bl, n, &privA), 0, NULL, 0);
    n = blob(bl, cv->dh_pub, cv->n, cv->bx, cv->by, NULL);
    line(L("import.pubB"), import_key(alg, BCRYPT_ECCPUBLIC_BLOB, bl, n, &pubB), 0, NULL, 0);
    n = blob(bl, cv->dh_priv, cv->n, cv->bx, cv->by, cv->bd);
    line(L("import.privB"), import_key(alg, BCRYPT_ECCPRIVATE_BLOB, bl, n, &privB), 0, NULL, 0);
    n = blob(bl, cv->dh_pub, cv->n, cv->ax, cv->ay, NULL);
    line(L("import.pubA"), import_key(alg, BCRYPT_ECCPUBLIC_BLOB, bl, n, &pubA), 0, NULL, 0);
    export_key(L("export.privA.pub"), privA, BCRYPT_ECCPUBLIC_BLOB, sizeof(bl), 0, 1);
    export_key(L("export.privA.priv"), privA, BCRYPT_ECCPRIVATE_BLOB, sizeof(bl), 0, 1);
    export_key(L("export.pubB.pub"), pubB, BCRYPT_ECCPUBLIC_BLOB, sizeof(bl), 0, 1);
    st = BCryptSecretAgreement(privA, pubB, &s1, 0);
    line(L("agree.AB"), st, 0, NULL, 0);
    st = BCryptSecretAgreement(privB, pubA, &s2, 0);
    line(L("agree.BA"), st, 0, NULL, 0);
    g_priv = privA;
    g_pub = pubB;
    kdf_matrix(cv->name, s1, full);
    g_priv = g_pub = NULL;
    if (full) {
        /* One secret handle used for several derivations in a row. */
        BCryptBuffer b[] = {B(KDF_ALGORITHMID, algid, 7), B(KDF_PARTYUINFO, partyu, 5),
                            B(KDF_PARTYVINFO, partyv, 3)};
        BCRYPT_SECRET_HANDLE r = NULL;
        BCryptSecretAgreement(privA, pubB, &r, 0);
        kdf(L("reuse.raw1"), r, BCRYPT_KDF_RAW_SECRET, NULL, 0, 32, 0, 0);
        kdf(L("reuse.raw2"), r, BCRYPT_KDF_RAW_SECRET, NULL, 0, 32, 0, 0);
        kdf(L("reuse.hash"), r, BCRYPT_KDF_HASH, NULL, 0, 20, 0, 0);
        kdf(L("reuse.concat100"), r, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 100, 0, 0);
        kdf(L("reuse.raw3"), r, BCRYPT_KDF_RAW_SECRET, NULL, 0, 32, 0, 0);
        kdf(L("reuse.hash2"), r, BCRYPT_KDF_HASH, NULL, 0, 20, 0, 0);
        BCryptDestroySecret(r);
    }
    kdf(L("BA.raw"), s2, BCRYPT_KDF_RAW_SECRET, NULL, 0, 66, 0, 0);
    hkdf_cases(cv->name, privA, pubB);
    if (!full) {
        prop(L("privkey.KeyStrength"), privA, L"KeyStrength");
        prop(L("privkey.KeyLength"), privA, L"KeyLength");
        prop(L("alg.ECCParameters"), alg, L"ECCParameters");
        prop(L("alg.KeyLengths"), alg, L"KeyLengths");
        {
            BCryptBuffer b[] = {B(KDF_ALGORITHMID, algid, 7), B(KDF_PARTYUINFO, partyu, 5),
                                B(KDF_PARTYVINFO, partyv, 3)};
            kdf(L("concat.size"), s2, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 0, 1, 0);
        }
        kdf(L("hash.size"), s2, BCRYPT_KDF_HASH, NULL, 0, 0, 1, 0);
        kdf(L("raw.size"), s2, BCRYPT_KDF_RAW_SECRET, NULL, 0, 0, 1, 0);
        kdf(L("raw.short"), s2, BCRYPT_KDF_RAW_SECRET, NULL, 0, 5, 0, 0);
        export_key(L("export.privA.fullpriv"), privA, W_FULLPRIV, 1024, 0, 1);
    }
    if (full) {
        BCRYPT_SECRET_HANDLE s = NULL;
        unsigned char out[32];
        ULONG cb;
        props(L("secret"), s1);
        props(L("privkey"), privA);
        props(L("pubkey"), pubB);
        st = BCryptSecretAgreement(privA, privB, &s, 0);
        line(L("agree.privpriv"), st, 0, NULL, 0);
        if (!st) { kdf(L("agree.privpriv.raw"), s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 32, 0, 0); BCryptDestroySecret(s); }
        s = NULL;
        st = BCryptSecretAgreement(privA, privA, &s, 0);
        line(L("agree.self"), st, 0, NULL, 0);
        if (!st) { kdf(L("agree.self.raw"), s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 32, 0, 0); BCryptDestroySecret(s); }
        s = NULL;
        st = BCryptSecretAgreement(privA, pubB, &s, 1);
        line(L("agree.flag"), st, 0, NULL, 0);
        if (!st) BCryptDestroySecret(s);
        st = BCryptSecretAgreement(privA, pubB, NULL, 0);
        line(L("agree.nullout"), st, 0, NULL, 0);
        s = NULL;
        st = BCryptSecretAgreement(alg, pubB, &s, 0);
        line(L("agree.alg"), st, 0, NULL, 0);
        s = NULL;
        st = BCryptSecretAgreement(privA, s1, &s, 0);
        line(L("agree.secret"), st, 0, NULL, 0);
        s = NULL;
        st = BCryptSecretAgreement(NULL, pubB, &s, 0);
        line(L("agree.null"), st, 0, NULL, 0);
        cb = 0xdead;
        st = BCryptDeriveKey(privA, BCRYPT_KDF_RAW_SECRET, NULL, out, 32, &cb, 0);
        line(L("derive.keyhandle"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptDeriveKey(alg, BCRYPT_KDF_RAW_SECRET, NULL, out, 32, &cb, 0);
        line(L("derive.alghandle"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptDeriveKey(NULL, BCRYPT_KDF_RAW_SECRET, NULL, out, 32, &cb, 0);
        line(L("derive.null"), st, cb, NULL, 0);
        line(L("destroysecret.key"), BCryptDestroySecret(privA), 0, NULL, 0);
        line(L("destroysecret.alg"), BCryptDestroySecret(alg), 0, NULL, 0);
        line(L("destroysecret.null"), BCryptDestroySecret(NULL), 0, NULL, 0);
        line(L("destroykey.secret"), BCryptDestroyKey(s1), 0, NULL, 0);
        line(L("destroykey.alg"), BCryptDestroyKey(alg), 0, NULL, 0);
        line(L("destroykey.null"), BCryptDestroyKey(NULL), 0, NULL, 0);
        cb = 0xdead;
        st = BCryptGetProperty(s1, L"KeyLength", out, 4, &cb, 0);
        line(L("secret.keylength"), st, cb, NULL, 0);
        st = BCryptSetProperty(s1, L"KeyLength", out, 4, 0);
        line(L("secret.setkeylength"), st, 0, NULL, 0);
    }
    line(L("destroysecret.s1"), BCryptDestroySecret(s1), 0, NULL, 0);
    line(L("destroysecret.s2"), BCryptDestroySecret(s2), 0, NULL, 0);
    BCryptDestroyKey(privA);
    BCryptDestroyKey(pubB);
    BCryptDestroyKey(privB);
    BCryptDestroyKey(pubA);
    line(L("close"), BCryptCloseAlgorithmProvider(alg, 0), 0, NULL, 0);
#undef L
}

static void open_section(void) {
    const wchar_t *names[] = {L"ECDH_P256", L"ECDH_P384", L"ECDH_P521", L"ECDH", L"ECDSA_P256",
                              L"ECDSA_P384", L"ECDSA_P521", L"ECDSA", L"ecdh_p256", L"Ecdsa",
                              L"ECDH_P192", L"ECDH_P224"};
    unsigned i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        BCRYPT_ALG_HANDLE h = NULL;
        char l[64];
        NTSTATUS st = BCryptOpenAlgorithmProvider(&h, names[i], NULL, 0);
        snprintf(l, sizeof(l), "open.%ls", names[i]);
        line(l, st, 0, NULL, 0);
        if (!st) {
            snprintf(l, sizeof(l), "props.%ls", names[i]);
            props(l, h);
            if (i == 3 || i == 7) {
                snprintf(l, sizeof(l), "props.%ls.ECCCurveNameList", names[i]);
                prop(l, h, W_CURVE_LIST);
            }
            BCryptCloseAlgorithmProvider(h, 0);
        }
        h = NULL;
        st = BCryptOpenAlgorithmProvider(&h, names[i], NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG);
        snprintf(l, sizeof(l), "open.hmac.%ls", names[i]);
        line(l, st, 0, NULL, 0);
        if (!st) BCryptCloseAlgorithmProvider(h, 0);
    }
    props("props.pseudo.ECDH_P256", P_ECDH_P256_ALG);
    props("props.pseudo.ECDH", P_ECDH_ALG);
    props("props.pseudo.ECDSA_P256", P_ECDSA_P256_ALG);
    line("close.pseudo", BCryptCloseAlgorithmProvider(P_ECDH_P256_ALG, 0), 0, NULL, 0);
}

static void keypair_section(void) {
    BCRYPT_ALG_HANDLE p256 = NULL, gen = NULL;
    BCRYPT_KEY_HANDLE k = NULL, k2 = NULL;
    BCRYPT_SECRET_HANDLE s = NULL;
    unsigned char out[256];
    ULONG lens[] = {0, 255, 256, 257, 384, 521, 512};
    ULONG cb;
    unsigned i;
    char l[96];
    NTSTATUS st;
    BCryptOpenAlgorithmProvider(&p256, L"ECDH_P256", NULL, 0);
    for (i = 0; i < sizeof(lens) / sizeof(lens[0]); ++i) {
        k = NULL;
        st = BCryptGenerateKeyPair(p256, &k, lens[i], 0);
        snprintf(l, sizeof(l), "gen.p256.len%lu", (unsigned long)lens[i]);
        line(l, st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
    }
    k = NULL;
    line("gen.p256.flag", BCryptGenerateKeyPair(p256, &k, 256, 1), 0, NULL, 0);
    if (k) BCryptDestroyKey(k);
    line("gen.p256.nullout", BCryptGenerateKeyPair(p256, NULL, 256, 0), 0, NULL, 0);
    line("gen.null", BCryptGenerateKeyPair(NULL, &k, 256, 0), 0, NULL, 0);
    k = NULL;
    st = BCryptGenerateKeyPair(p256, &k, 256, 0);
    line("gen.p256", st, 0, NULL, 0);
    k2 = NULL;
    BCryptGenerateKeyPair(p256, &k2, 256, 0);
    BCryptFinalizeKeyPair(k2, 0);
    export_key("prefinal.export.pub", k, BCRYPT_ECCPUBLIC_BLOB, sizeof(out), 0, 0);
    export_key("prefinal.export.size", k, BCRYPT_ECCPUBLIC_BLOB, 0, 1, 0);
    cb = 0xdead;
    st = BCryptGetProperty(k, L"KeyLength", out, 4, &cb, 0);
    line("prefinal.keylength", st, cb, st ? NULL : out, st ? 0 : 4);
    cb = 0xdead;
    st = BCryptGetProperty(k, L"AlgorithmName", out, sizeof(out), &cb, 0);
    line("prefinal.algname", st, cb, NULL, 0);
    st = BCryptSetProperty(k, W_CURVE, (PUCHAR)L"nistP384", 18, 0);
    line("prefinal.setcurve", st, 0, NULL, 0);
    line("final.flag", BCryptFinalizeKeyPair(k, 1), 0, NULL, 0);
    line("final", BCryptFinalizeKeyPair(k, 0), 0, NULL, 0);
    line("final.again", BCryptFinalizeKeyPair(k, 0), 0, NULL, 0);
    line("final.alg", BCryptFinalizeKeyPair(p256, 0), 0, NULL, 0);
    line("final.null", BCryptFinalizeKeyPair(NULL, 0), 0, NULL, 0);
    export_key("gen.export.pub", k, BCRYPT_ECCPUBLIC_BLOB, sizeof(out), 0, 0);
    export_key("gen.export.priv", k, BCRYPT_ECCPRIVATE_BLOB, sizeof(out), 0, 0);
    export_key("gen.export.pub.size", k, BCRYPT_ECCPUBLIC_BLOB, 0, 1, 0);
    export_key("gen.export.priv.size", k, BCRYPT_ECCPRIVATE_BLOB, 0, 1, 0);
    export_key("gen.export.pub.short", k, BCRYPT_ECCPUBLIC_BLOB, 71, 0, 0);
    export_key("gen.export.pub.exact", k, BCRYPT_ECCPUBLIC_BLOB, 72, 0, 0);
    export_key("gen.export.PUBLICBLOB", k, BCRYPT_PUBLIC_KEY_BLOB, sizeof(out), 0, 0);
    export_key("gen.export.PRIVATEBLOB", k, BCRYPT_PRIVATE_KEY_BLOB, sizeof(out), 0, 0);
    export_key("gen.export.FULLPUB", k, W_FULLPUB, sizeof(out), 0, 0);
    export_key("gen.export.FULLPRIV", k, W_FULLPRIV, sizeof(out), 0, 0);
    export_key("gen.export.FULLPUB.size", k, W_FULLPUB, 0, 1, 0);
    export_key("gen.export.foo", k, L"FOO", sizeof(out), 0, 0);
    export_key("gen.export.rsapub", k, BCRYPT_RSAPUBLIC_BLOB, sizeof(out), 0, 0);
    export_key("gen.export.opaque", k, BCRYPT_OPAQUE_KEY_BLOB, sizeof(out), 0, 0);
    export_key("gen.export.keydata", k, BCRYPT_KEY_DATA_BLOB, sizeof(out), 0, 0);
    cb = 0xdead;
    line("gen.export.nulltype", BCryptExportKey(k, NULL, NULL, out, sizeof(out), &cb, 0), cb, NULL, 0);
    line("gen.export.nullpcb", BCryptExportKey(k, NULL, BCRYPT_ECCPUBLIC_BLOB, out, sizeof(out), NULL, 0), 0, NULL, 0);
    cb = 0xdead;
    line("gen.export.flag", BCryptExportKey(k, NULL, BCRYPT_ECCPUBLIC_BLOB, out, sizeof(out), &cb, 1), cb, NULL, 0);
    cb = 0xdead;
    line("gen.export.wrapkey", BCryptExportKey(k, k2, BCRYPT_ECCPUBLIC_BLOB, out, sizeof(out), &cb, 0), cb, NULL, 0);
    cb = 0xdead;
    line("gen.export.alg", BCryptExportKey(p256, NULL, BCRYPT_ECCPUBLIC_BLOB, out, sizeof(out), &cb, 0), cb, NULL, 0);
    cb = 0xdead;
    line("gen.export.null", BCryptExportKey(NULL, NULL, BCRYPT_ECCPUBLIC_BLOB, out, sizeof(out), &cb, 0), cb, NULL, 0);
    props("gen.key", k);
    s = NULL;
    st = BCryptSecretAgreement(k, k2, &s, 0);
    line("gen.agree", st, 0, NULL, 0);
    if (!st) {
        unsigned char a[32], b[32];
        BCRYPT_SECRET_HANDLE s2 = NULL;
        BCryptSecretAgreement(k2, k, &s2, 0);
        BCryptDeriveKey(s, BCRYPT_KDF_RAW_SECRET, NULL, a, 32, &cb, 0);
        BCryptDeriveKey(s2, BCRYPT_KDF_RAW_SECRET, NULL, b, 32, &cb, 0);
        line("gen.agree.match", memcmp(a, b, 32) != 0, cb, NULL, 0);
        BCryptDestroySecret(s);
        BCryptDestroySecret(s2);
    }
    /* Public-only key cannot export private. */
    {
        BCRYPT_KEY_HANDLE pub = NULL;
        unsigned char b[256];
        ULONG n = blob(b, 0x314B4345, 32, kP256_A_X, kP256_A_Y, NULL);
        import_key(p256, BCRYPT_ECCPUBLIC_BLOB, b, n, &pub);
        export_key("pubonly.export.priv", pub, BCRYPT_ECCPRIVATE_BLOB, sizeof(out), 0, 0);
        export_key("pubonly.export.priv.size", pub, BCRYPT_ECCPRIVATE_BLOB, 0, 1, 0);
        export_key("pubonly.export.PRIVATEBLOB", pub, BCRYPT_PRIVATE_KEY_BLOB, sizeof(out), 0, 0);
        export_key("pubonly.export.PUBLICBLOB", pub, BCRYPT_PUBLIC_KEY_BLOB, sizeof(out), 0, 1);
        line("pubonly.final", BCryptFinalizeKeyPair(pub, 0), 0, NULL, 0);
        BCryptDestroyKey(pub);
    }
    BCryptDestroyKey(k);
    BCryptDestroyKey(k2);

    /* Generic ECDH: curve via ECCCurveName. */
    BCryptOpenAlgorithmProvider(&gen, L"ECDH", NULL, 0);
    k = NULL;
    st = BCryptGenerateKeyPair(gen, &k, 256, 0);
    line("generic.gen.nocurve", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    {
        const wchar_t *curves[] = {L"bogus", L"", L"nistp256", L"NISTP384", L"nistP521", L"secP256r1",
                                   L"x962P256v1", L"secP384r1", L"secP521r1", L"nistP192", L"nistP224",
                                   L"curve25519", L"brainpoolP256r1", L"secP256k1", L"numsP256t1"};
        for (i = 0; i < sizeof(curves) / sizeof(curves[0]); ++i) {
            char nm[64];
            BCRYPT_ALG_HANDLE g = NULL;
            BCryptOpenAlgorithmProvider(&g, L"ECDH", NULL, 0);
            st = BCryptSetProperty(g, W_CURVE, (PUCHAR)curves[i],
                                   (ULONG)((wcslen(curves[i]) + 1) * sizeof(wchar_t)), 0);
            snprintf(nm, sizeof(nm), "generic.setcurve.%ls", curves[i]);
            line(nm, st, 0, NULL, 0);
            if (!st) {
                snprintf(nm, sizeof(nm), "generic.setcurve.%ls.curve", curves[i]);
                prop(nm, g, W_CURVE);
                snprintf(nm, sizeof(nm), "generic.setcurve.%ls.keylengths", curves[i]);
                prop(nm, g, L"KeyLengths");
                k = NULL;
                st = BCryptGenerateKeyPair(g, &k, 0, 0);
                snprintf(nm, sizeof(nm), "generic.setcurve.%ls.gen", curves[i]);
                line(nm, st, 0, NULL, 0);
                if (!st) {
                    BCryptFinalizeKeyPair(k, 0);
                    snprintf(nm, sizeof(nm), "generic.setcurve.%ls.export", curves[i]);
                    export_key(nm, k, BCRYPT_ECCPUBLIC_BLOB, sizeof(out), 0, 0);
                    snprintf(nm, sizeof(nm), "generic.setcurve.%ls.exportpriv", curves[i]);
                    export_key(nm, k, BCRYPT_ECCPRIVATE_BLOB, sizeof(out), 0, 0);
                    snprintf(nm, sizeof(nm), "generic.setcurve.%ls.keycurve", curves[i]);
                    prop(nm, k, W_CURVE);
                    BCryptDestroyKey(k);
                }
                st = BCryptSetProperty(g, W_CURVE, (PUCHAR)L"nistP256", 18, 0);
                snprintf(nm, sizeof(nm), "generic.setcurve.%ls.again", curves[i]);
                line(nm, st, 0, NULL, 0);
            }
            BCryptCloseAlgorithmProvider(g, 0);
        }
    }
    {
        BCRYPT_ALG_HANDLE g = NULL;
        BCryptOpenAlgorithmProvider(&g, L"ECDH", NULL, 0);
        st = BCryptSetProperty(g, W_CURVE, (PUCHAR)L"nistP256", 4, 0);
        line("generic.setcurve.shortcb", st, 0, NULL, 0);
        st = BCryptSetProperty(g, W_CURVE, (PUCHAR)L"nistP256xx", 18, 0);
        line("generic.setcurve.nonul", st, 0, NULL, 0);
        st = BCryptSetProperty(g, W_CURVE, (PUCHAR)L"nistP256", 0, 0);
        line("generic.setcurve.zerocb", st, 0, NULL, 0);
        st = BCryptSetProperty(g, W_CURVE, (PUCHAR)L"nistP256", 18, 1);
        line("generic.setcurve.flag", st, 0, NULL, 0);
        st = BCryptSetProperty(g, W_CURVE, (PUCHAR)L"nistP256", 200, 0);
        line("generic.setcurve.bigcb", st, 0, NULL, 0);
        BCryptCloseAlgorithmProvider(g, 0);
        g = NULL;
        BCryptOpenAlgorithmProvider(&g, L"ECDH", NULL, 0);
        {
            unsigned char params[512];
            ULONG pcb = 0;
            BCryptGetProperty(P_ECDH_P256_ALG, L"ECCParameters", params, sizeof(params), &pcb, 0);
            st = BCryptSetProperty(g, L"ECCParameters", params, pcb, 0);
            line("generic.setparams", st, 0, NULL, 0);
            prop("generic.setparams.curve", g, W_CURVE);
            prop("generic.setparams.params", g, L"ECCParameters");
            k = NULL;
            st = BCryptGenerateKeyPair(g, &k, 0, 0);
            line("generic.setparams.gen", st, 0, NULL, 0);
            if (!st) {
                BCryptFinalizeKeyPair(k, 0);
                export_key("generic.setparams.export", k, BCRYPT_ECCPUBLIC_BLOB, sizeof(out), 0, 0);
                BCryptDestroyKey(k);
            }
        }
        BCryptCloseAlgorithmProvider(g, 0);
    }
    st = BCryptSetProperty(gen, W_CURVE, (PUCHAR)L"nistP384", 18, 0);
    line("generic.setcurve.p384", st, 0, NULL, 0);
    prop("generic.curve", gen, W_CURVE);
    prop("generic.keylengths", gen, L"KeyLengths");
    prop("generic.objectlength", gen, L"ObjectLength");
    {
        ULONG glens[] = {0, 256, 384, 521};
        for (i = 0; i < 4; ++i) {
            k = NULL;
            st = BCryptGenerateKeyPair(gen, &k, glens[i], 0);
            snprintf(l, sizeof(l), "generic.gen.len%lu", (unsigned long)glens[i]);
            line(l, st, 0, NULL, 0);
            if (!st) {
                snprintf(l, sizeof(l), "generic.gen.len%lu.final", (unsigned long)glens[i]);
                line(l, BCryptFinalizeKeyPair(k, 0), 0, NULL, 0);
                snprintf(l, sizeof(l), "generic.gen.len%lu.export", (unsigned long)glens[i]);
                export_key(l, k, BCRYPT_ECCPUBLIC_BLOB, sizeof(out), 0, 0);
                snprintf(l, sizeof(l), "generic.gen.len%lu.exportpriv", (unsigned long)glens[i]);
                export_key(l, k, BCRYPT_ECCPRIVATE_BLOB, sizeof(out), 0, 0);
                if (i == 0) {
                    props("generic.key", k);
                }
                BCryptDestroyKey(k);
            }
        }
    }
    /* Import blobs into the generic provider (curve nistP384 set). */
    {
        BCRYPT_KEY_HANDLE ik = NULL;
        unsigned char b[256];
        ULONG n = blob(b, M_ECDH_PUB_GENERIC, 48, kP384_A_X, kP384_A_Y, NULL);
        line("generic.import.genericmagic", import_key(gen, BCRYPT_ECCPUBLIC_BLOB, b, n, &ik), 0, NULL, 0);
        if (ik) { export_key("generic.import.genericmagic.export", ik, BCRYPT_ECCPUBLIC_BLOB, sizeof(out), 0, 0); BCryptDestroyKey(ik); }
        ik = NULL;
        n = blob(b, 0x334B4345, 48, kP384_A_X, kP384_A_Y, NULL);
        line("generic.import.p384magic", import_key(gen, BCRYPT_ECCPUBLIC_BLOB, b, n, &ik), 0, NULL, 0);
        if (ik) { export_key("generic.import.p384magic.export", ik, BCRYPT_ECCPUBLIC_BLOB, sizeof(out), 0, 0); BCryptDestroyKey(ik); }
        ik = NULL;
        n = blob(b, 0x314B4345, 32, kP256_A_X, kP256_A_Y, NULL);
        line("generic.import.p256magic", import_key(gen, BCRYPT_ECCPUBLIC_BLOB, b, n, &ik), 0, NULL, 0);
        if (ik) BCryptDestroyKey(ik);
        ik = NULL;
        n = blob(b, M_ECDH_PRIV_GENERIC, 48, kP384_A_X, kP384_A_Y, kP384_A_D);
        line("generic.import.genericpriv", import_key(gen, BCRYPT_ECCPRIVATE_BLOB, b, n, &ik), 0, NULL, 0);
        if (ik) BCryptDestroyKey(ik);
        ik = NULL;
        n = blob(b, M_ECDH_PUB_GENERIC, 32, kP256_A_X, kP256_A_Y, NULL);
        line("p256.import.genericmagic", import_key(p256, BCRYPT_ECCPUBLIC_BLOB, b, n, &ik), 0, NULL, 0);
        if (ik) { export_key("p256.import.genericmagic.export", ik, BCRYPT_ECCPUBLIC_BLOB, sizeof(out), 0, 0); BCryptDestroyKey(ik); }
    }
    BCryptCloseAlgorithmProvider(gen, 0);
    gen = NULL;
    BCryptOpenAlgorithmProvider(&gen, L"ECDH", NULL, 0);
    {
        BCRYPT_KEY_HANDLE ik = NULL;
        unsigned char b[256];
        ULONG n = blob(b, 0x314B4345, 32, kP256_A_X, kP256_A_Y, NULL);
        line("generic.nocurve.import.p256magic", import_key(gen, BCRYPT_ECCPUBLIC_BLOB, b, n, &ik), 0, NULL, 0);
        if (ik) { prop("generic.nocurve.import.curve", ik, W_CURVE); BCryptDestroyKey(ik); }
        ik = NULL;
        n = blob(b, M_ECDH_PUB_GENERIC, 32, kP256_A_X, kP256_A_Y, NULL);
        line("generic.nocurve.import.genericmagic", import_key(gen, BCRYPT_ECCPUBLIC_BLOB, b, n, &ik), 0, NULL, 0);
        if (ik) BCryptDestroyKey(ik);
    }
    BCryptCloseAlgorithmProvider(gen, 0);
    st = BCryptSetProperty(p256, W_CURVE, (PUCHAR)L"nistP256", 18, 0);
    line("p256.setcurve", st, 0, NULL, 0);
    k = NULL;
    st = BCryptGenerateKeyPair(P_ECDH_P256_ALG, &k, 256, 0);
    line("pseudo.gen", st, 0, NULL, 0);
    if (!st) { line("pseudo.final", BCryptFinalizeKeyPair(k, 0), 0, NULL, 0); BCryptDestroyKey(k); }
    k = NULL;
    st = BCryptGenerateKeyPair(P_ECDH_ALG, &k, 256, 0);
    line("pseudo.generic.gen", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    BCryptCloseAlgorithmProvider(p256, 0);
}

static void import_errors(void) {
    BCRYPT_ALG_HANDLE p256 = NULL, p384 = NULL, ds = NULL;
    BCRYPT_KEY_HANDLE k;
    unsigned char b[512], y[66], d[66];
    ULONG n;
    NTSTATUS st;
    BCryptOpenAlgorithmProvider(&p256, L"ECDH_P256", NULL, 0);
    BCryptOpenAlgorithmProvider(&p384, L"ECDH_P384", NULL, 0);
    BCryptOpenAlgorithmProvider(&ds, L"ECDSA_P256", NULL, 0);
#define TRY(label, alg, type, len) do { k = NULL; st = import_key(alg, type, b, len, &k); \
        line(label, st, 0, NULL, 0); if (!st && k) BCryptDestroyKey(k); } while (0)
    n = blob(b, 0x324B4345, 32, kP256_A_X, kP256_A_Y, NULL);
    TRY("imp.pub.privmagic", p256, BCRYPT_ECCPUBLIC_BLOB, n);
    n = blob(b, 0x314B4345, 32, kP256_A_X, kP256_A_Y, kP256_A_D);
    TRY("imp.priv.pubmagic", p256, BCRYPT_ECCPRIVATE_BLOB, n);
    n = blob(b, 0x31534345, 32, kP256_A_X, kP256_A_Y, NULL);
    TRY("imp.pub.ecdsamagic", p256, BCRYPT_ECCPUBLIC_BLOB, n);
    n = blob(b, 0x314B4345, 32, kP256_A_X, kP256_A_Y, NULL);
    TRY("imp.pub.intoecdsa", ds, BCRYPT_ECCPUBLIC_BLOB, n);
    TRY("imp.pub.intop384", p384, BCRYPT_ECCPUBLIC_BLOB, n);
    n = blob(b, 0x334B4345, 48, kP384_A_X, kP384_A_Y, NULL);
    TRY("imp.pub.p384magic.intop256", p256, BCRYPT_ECCPUBLIC_BLOB, n);
    n = blob(b, 0x314B4345, 32, kP256_A_X, kP256_A_Y, NULL);
    ((BCRYPT_ECCKEY_BLOB *)b)->cbKey = 31;
    TRY("imp.pub.cbkey31", p256, BCRYPT_ECCPUBLIC_BLOB, n);
    TRY("imp.pub.cbkey31.len70", p256, BCRYPT_ECCPUBLIC_BLOB, 70);
    ((BCRYPT_ECCKEY_BLOB *)b)->cbKey = 33;
    TRY("imp.pub.cbkey33.len74", p256, BCRYPT_ECCPUBLIC_BLOB, 74);
    ((BCRYPT_ECCKEY_BLOB *)b)->cbKey = 32;
    TRY("imp.pub.short", p256, BCRYPT_ECCPUBLIC_BLOB, n - 1);
    TRY("imp.pub.long", p256, BCRYPT_ECCPUBLIC_BLOB, n + 1);
    TRY("imp.pub.hdronly", p256, BCRYPT_ECCPUBLIC_BLOB, 8);
    TRY("imp.pub.tiny", p256, BCRYPT_ECCPUBLIC_BLOB, 4);
    TRY("imp.pub.zero", p256, BCRYPT_ECCPUBLIC_BLOB, 0);
    TRY("imp.pub.PUBLICBLOB", p256, BCRYPT_PUBLIC_KEY_BLOB, n);
    TRY("imp.pub.asprivtype", p256, BCRYPT_ECCPRIVATE_BLOB, n);
    TRY("imp.pub.FULLPUB", p256, W_FULLPUB, n);
    TRY("imp.pub.foo", p256, L"FOO", n);
    k = NULL;
    st = BCryptImportKeyPair(p256, NULL, NULL, &k, b, n, 0);
    line("imp.pub.nulltype", st, 0, NULL, 0);
    st = BCryptImportKeyPair(p256, NULL, BCRYPT_ECCPUBLIC_BLOB, NULL, b, n, 0);
    line("imp.pub.nullout", st, 0, NULL, 0);
    k = NULL;
    st = BCryptImportKeyPair(p256, NULL, BCRYPT_ECCPUBLIC_BLOB, &k, NULL, n, 0);
    line("imp.pub.nullinput", st, 0, NULL, 0);
    k = NULL;
    st = BCryptImportKeyPair(p256, NULL, BCRYPT_ECCPUBLIC_BLOB, &k, b, n, 1);
    line("imp.pub.flag1", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    k = NULL;
    st = BCryptImportKeyPair(p256, NULL, BCRYPT_ECCPUBLIC_BLOB, &k, b, n, BCRYPT_NO_KEY_VALIDATION);
    line("imp.pub.novalidation", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    {
        BCRYPT_KEY_HANDLE other = NULL;
        import_key(p256, BCRYPT_ECCPUBLIC_BLOB, b, n, &other);
        k = NULL;
        st = BCryptImportKeyPair(p256, other, BCRYPT_ECCPUBLIC_BLOB, &k, b, n, 0);
        line("imp.pub.importkey", st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
        BCryptDestroyKey(other);
    }
    k = NULL;
    st = BCryptImportKeyPair(NULL, NULL, BCRYPT_ECCPUBLIC_BLOB, &k, b, n, 0);
    line("imp.pub.nullalg", st, 0, NULL, 0);
    k = NULL;
    st = BCryptImportKeyPair(P_ECDH_P256_ALG, NULL, BCRYPT_ECCPUBLIC_BLOB, &k, b, n, 0);
    line("imp.pub.pseudo", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    /* Off-curve point. */
    memcpy(y, kP256_A_Y, 32);
    y[31] ^= 1;
    n = blob(b, 0x314B4345, 32, kP256_A_X, y, NULL);
    TRY("imp.pub.offcurve", p256, BCRYPT_ECCPUBLIC_BLOB, n);
    k = NULL;
    st = BCryptImportKeyPair(p256, NULL, BCRYPT_ECCPUBLIC_BLOB, &k, b, n, BCRYPT_NO_KEY_VALIDATION);
    line("imp.pub.offcurve.novalidation", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    memset(y, 0, 32);
    n = blob(b, 0x314B4345, 32, y, y, NULL);
    TRY("imp.pub.zeropoint", p256, BCRYPT_ECCPUBLIC_BLOB, n);
    memset(y, 0xff, 32);
    n = blob(b, 0x314B4345, 32, y, kP256_A_Y, NULL);
    TRY("imp.pub.xtoolarge", p256, BCRYPT_ECCPUBLIC_BLOB, n);
    /* Private-key validation. */
    n = blob(b, 0x324B4345, 32, kP256_A_X, kP256_A_Y, kP256_B_D);
    TRY("imp.priv.mismatch", p256, BCRYPT_ECCPRIVATE_BLOB, n);
    k = NULL;
    st = BCryptImportKeyPair(p256, NULL, BCRYPT_ECCPRIVATE_BLOB, &k, b, n, BCRYPT_NO_KEY_VALIDATION);
    line("imp.priv.mismatch.novalidation", st, 0, NULL, 0);
    if (!st) {
        export_key("imp.priv.mismatch.novalidation.export", k, BCRYPT_ECCPRIVATE_BLOB, sizeof(b), 0, 1);
        BCryptDestroyKey(k);
    }
    memset(y, 0, 32);
    n = blob(b, 0x324B4345, 32, y, y, kP256_A_D);
    TRY("imp.priv.zeroxy", p256, BCRYPT_ECCPRIVATE_BLOB, n);
    if (!st) {
        k = NULL;
        import_key(p256, BCRYPT_ECCPRIVATE_BLOB, b, n, &k);
        export_key("imp.priv.zeroxy.export", k, BCRYPT_ECCPUBLIC_BLOB, sizeof(b), 0, 1);
        BCryptDestroyKey(k);
    }
    memset(d, 0, 32);
    n = blob(b, 0x324B4345, 32, kP256_A_X, kP256_A_Y, d);
    TRY("imp.priv.dzero", p256, BCRYPT_ECCPRIVATE_BLOB, n);
    n = blob(b, 0x324B4345, 32, kP256_A_X, kP256_A_Y, kP256_ORDER);
    TRY("imp.priv.dorder", p256, BCRYPT_ECCPRIVATE_BLOB, n);
    n = blob(b, 0x324B4345, 32, kP256_A_X, kP256_A_Y, kP256_A_D);
    TRY("imp.priv.short", p256, BCRYPT_ECCPRIVATE_BLOB, n - 1);
    TRY("imp.priv.long", p256, BCRYPT_ECCPRIVATE_BLOB, n + 1);
    TRY("imp.priv.aspubtype", p256, BCRYPT_ECCPUBLIC_BLOB, n);
    TRY("imp.priv.PRIVATEBLOB", p256, BCRYPT_PRIVATE_KEY_BLOB, n);
    TRY("imp.priv.PUBLICBLOB", p256, BCRYPT_PUBLIC_KEY_BLOB, n);
    TRY("imp.priv.FULLPRIV", p256, W_FULLPRIV, n);
    n = blob(b, 0x324B4345, 32, kP256_A_X, kP256_A_Y, kP256_A_D);
    TRY("imp.priv.ok", p256, BCRYPT_ECCPRIVATE_BLOB, n);
    {
        /* Private blob of a P-521 key (d top bits). */
        unsigned char big[66];
        memset(big, 0xff, 66);
        n = blob(b, 0x364B4345, 66, kP521_A_X, kP521_A_Y, big);
        TRY("imp.p521.dbig", P_ECDH_P256_ALG, BCRYPT_ECCPRIVATE_BLOB, n);
    }
    /* Symmetric import APIs on ECC providers. */
    {
        unsigned char secret[32] = {0};
        k = NULL;
        st = BCryptGenerateSymmetricKey(p256, &k, NULL, 0, secret, 32, 0);
        line("ecdh.gensymmetric", st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
        k = NULL;
        n = blob(b, 0x314B4345, 32, kP256_A_X, kP256_A_Y, NULL);
        st = BCryptImportKey(p256, NULL, BCRYPT_ECCPUBLIC_BLOB, &k, NULL, 0, b, n, 0);
        line("ecdh.importkey", st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
    }
#undef TRY
    BCryptCloseAlgorithmProvider(p256, 0);
    BCryptCloseAlgorithmProvider(p384, 0);
    BCryptCloseAlgorithmProvider(ds, 0);
}

static void ecdsa_section(const Curve *cv, const unsigned char *s256, const unsigned char *s384,
                          const unsigned char *s512, int full) {
    BCRYPT_ALG_HANDLE alg = NULL, dh = NULL;
    BCRYPT_KEY_HANDLE priv = NULL, pub = NULL, dhpriv = NULL, gen = NULL;
    unsigned char bl[256], sig[300], bad[300];
    ULONG n, cb, siglen = 2 * cv->n;
    char l[96];
    NTSTATUS st;
#define L(x) (snprintf(l, sizeof(l), "ecdsa.%s.%s", cv->name, x), l)
    st = BCryptOpenAlgorithmProvider(&alg, cv->ecdsa, NULL, 0);
    line(L("open"), st, 0, NULL, 0);
    BCryptOpenAlgorithmProvider(&dh, cv->ecdh, NULL, 0);
    n = blob(bl, cv->ds_priv, cv->n, cv->ax, cv->ay, cv->ad);
    line(L("import.priv"), import_key(alg, BCRYPT_ECCPRIVATE_BLOB, bl, n, &priv), 0, NULL, 0);
    n = blob(bl, cv->ds_pub, cv->n, cv->ax, cv->ay, NULL);
    line(L("import.pub"), import_key(alg, BCRYPT_ECCPUBLIC_BLOB, bl, n, &pub), 0, NULL, 0);
    export_key(L("export.priv"), priv, BCRYPT_ECCPRIVATE_BLOB, sizeof(bl), 0, 1);
    export_key(L("export.pub"), pub, BCRYPT_ECCPUBLIC_BLOB, sizeof(bl), 0, 1);
    line(L("verify.h256"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_256, 32, (PUCHAR)s256, siglen, 0), 0, NULL, 0);
    line(L("verify.h384"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_384, 48, (PUCHAR)s384, siglen, 0), 0, NULL, 0);
    line(L("verify.h512"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_512, 64, (PUCHAR)s512, siglen, 0), 0, NULL, 0);
    line(L("verify.privkey"), BCryptVerifySignature(priv, NULL, (PUCHAR)kDIGEST_256, 32, (PUCHAR)s256, siglen, 0), 0, NULL, 0);
    memcpy(bad, s256, siglen);
    bad[siglen - 1] ^= 1;
    line(L("verify.tampered"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_256, 32, bad, siglen, 0), 0, NULL, 0);
    line(L("verify.wronghash"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_384, 32, (PUCHAR)s256, siglen, 0), 0, NULL, 0);
    cb = 0xdead;
    st = BCryptSignHash(priv, NULL, (PUCHAR)kDIGEST_256, 32, NULL, 0, &cb, 0);
    line(L("sign.size"), st, cb, NULL, 0);
    cb = 0xdead;
    st = BCryptSignHash(priv, NULL, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, 0);
    line(L("sign.h256"), st, cb, NULL, 0);
    line(L("sign.h256.verify"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_256, 32, sig, cb, 0), 0, NULL, 0);
    cb = 0xdead;
    st = BCryptSignHash(priv, NULL, (PUCHAR)kDIGEST_512, 64, sig, sizeof(sig), &cb, 0);
    line(L("sign.h512"), st, cb, NULL, 0);
    line(L("sign.h512.verify"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_512, 64, sig, cb, 0), 0, NULL, 0);
    if (full) {
        unsigned char longhash[100];
        memset(longhash, 0x5a, sizeof(longhash));
        line(L("verify.short"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_256, 32, (PUCHAR)s256, siglen - 1, 0), 0, NULL, 0);
        line(L("verify.long"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_256, 32, (PUCHAR)s256, siglen + 1, 0), 0, NULL, 0);
        line(L("verify.flag"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_256, 32, (PUCHAR)s256, siglen, 1), 0, NULL, 0);
        line(L("verify.flagpss"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_256, 32, (PUCHAR)s256, siglen, BCRYPT_PAD_PKCS1), 0, NULL, 0);
        line(L("verify.padinfo"), BCryptVerifySignature(pub, bad, (PUCHAR)kDIGEST_256, 32, (PUCHAR)s256, siglen, 0), 0, NULL, 0);
        line(L("verify.nullhash"), BCryptVerifySignature(pub, NULL, NULL, 0, (PUCHAR)s256, siglen, 0), 0, NULL, 0);
        line(L("verify.nullsig"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_256, 32, NULL, 0, 0), 0, NULL, 0);
        line(L("verify.zerosig"), BCryptVerifySignature(pub, NULL, (PUCHAR)kDIGEST_256, 32, (memset(bad, 0, siglen), bad), siglen, 0), 0, NULL, 0);
        line(L("verify.alg"), BCryptVerifySignature(alg, NULL, (PUCHAR)kDIGEST_256, 32, (PUCHAR)s256, siglen, 0), 0, NULL, 0);
        line(L("verify.null"), BCryptVerifySignature(NULL, NULL, (PUCHAR)kDIGEST_256, 32, (PUCHAR)s256, siglen, 0), 0, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(priv, NULL, (PUCHAR)kDIGEST_256, 32, sig, siglen - 1, &cb, 0);
        line(L("sign.short"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(priv, NULL, (PUCHAR)kDIGEST_256, 32, sig, siglen, &cb, 0);
        line(L("sign.exact"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(priv, NULL, longhash, 100, sig, sizeof(sig), &cb, 0);
        line(L("sign.hash100"), st, cb, NULL, 0);
        if (!st) line(L("sign.hash100.verify"), BCryptVerifySignature(pub, NULL, longhash, 100, sig, cb, 0), 0, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(priv, NULL, longhash, 1, sig, sizeof(sig), &cb, 0);
        line(L("sign.hash1"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(priv, NULL, longhash, 0, sig, sizeof(sig), &cb, 0);
        line(L("sign.hash0"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(priv, NULL, NULL, 32, sig, sizeof(sig), &cb, 0);
        line(L("sign.nullhash"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(priv, bad, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, 0);
        line(L("sign.padinfo"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(priv, NULL, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, 1);
        line(L("sign.flag"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(priv, NULL, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), NULL, 0);
        line(L("sign.nullpcb"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(pub, NULL, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, 0);
        line(L("sign.pubkey"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(alg, NULL, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, 0);
        line(L("sign.alg"), st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(NULL, NULL, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, 0);
        line(L("sign.null"), st, cb, NULL, 0);
        n = blob(bl, cv->dh_priv, cv->n, cv->ax, cv->ay, cv->ad);
        import_key(dh, BCRYPT_ECCPRIVATE_BLOB, bl, n, &dhpriv);
        cb = 0xdead;
        st = BCryptSignHash(dhpriv, NULL, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, 0);
        line(L("sign.ecdhkey"), st, cb, NULL, 0);
        line(L("verify.ecdhkey"), BCryptVerifySignature(dhpriv, NULL, (PUCHAR)kDIGEST_256, 32, (PUCHAR)s256, siglen, 0), 0, NULL, 0);
        {
            BCRYPT_SECRET_HANDLE s = NULL;
            st = BCryptSecretAgreement(priv, pub, &s, 0);
            line(L("agree"), st, 0, NULL, 0);
            if (!st) BCryptDestroySecret(s);
            s = NULL;
            st = BCryptSecretAgreement(dhpriv, pub, &s, 0);
            line(L("agree.mixed"), st, 0, NULL, 0);
            if (!st) BCryptDestroySecret(s);
        }
        n = blob(bl, cv->dh_pub, cv->n, cv->ax, cv->ay, NULL);
        {
            BCRYPT_KEY_HANDLE x = NULL;
            line(L("import.ecdhmagic"), import_key(alg, BCRYPT_ECCPUBLIC_BLOB, bl, n, &x), 0, NULL, 0);
            if (x) BCryptDestroyKey(x);
        }
        props(L("key"), priv);
        st = BCryptGenerateKeyPair(alg, &gen, cv->bits, 0);
        line(L("gen"), st, 0, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(gen, NULL, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, 0);
        line(L("gen.sign.prefinal"), st, cb, NULL, 0);
        line(L("gen.final"), BCryptFinalizeKeyPair(gen, 0), 0, NULL, 0);
        cb = 0xdead;
        st = BCryptSignHash(gen, NULL, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, 0);
        line(L("gen.sign"), st, cb, NULL, 0);
        line(L("gen.verify"), BCryptVerifySignature(gen, NULL, (PUCHAR)kDIGEST_256, 32, sig, cb, 0), 0, NULL, 0);
        export_key(L("gen.export.pub"), gen, BCRYPT_ECCPUBLIC_BLOB, sizeof(bl), 0, 0);
        export_key(L("gen.export.priv"), gen, BCRYPT_ECCPRIVATE_BLOB, sizeof(bl), 0, 0);
        BCryptDestroyKey(gen);
        BCryptDestroyKey(dhpriv);
    }
    BCryptDestroyKey(priv);
    BCryptDestroyKey(pub);
    BCryptCloseAlgorithmProvider(alg, 0);
    BCryptCloseAlgorithmProvider(dh, 0);
#undef L
}

static void ecdsa_generic(void) {
    BCRYPT_ALG_HANDLE g = NULL;
    BCRYPT_KEY_HANDLE k = NULL;
    unsigned char bl[256], sig[200];
    ULONG n, cb;
    NTSTATUS st;
    BCryptOpenAlgorithmProvider(&g, L"ECDSA", NULL, 0);
    st = BCryptGenerateKeyPair(g, &k, 256, 0);
    line("ecdsa.generic.gen.nocurve", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    st = BCryptSetProperty(g, W_CURVE, (PUCHAR)L"nistP256", 18, 0);
    line("ecdsa.generic.setcurve", st, 0, NULL, 0);
    n = blob(bl, M_ECDSA_PUB_GENERIC, 32, kP256_A_X, kP256_A_Y, NULL);
    k = NULL;
    line("ecdsa.generic.import.genericmagic", import_key(g, BCRYPT_ECCPUBLIC_BLOB, bl, n, &k), 0, NULL, 0);
    if (k) {
        line("ecdsa.generic.verify", BCryptVerifySignature(k, NULL, (PUCHAR)kDIGEST_256, 32, (PUCHAR)kP256_SIG_H256, 64, 0), 0, NULL, 0);
        export_key("ecdsa.generic.export", k, BCRYPT_ECCPUBLIC_BLOB, sizeof(bl), 0, 0);
        BCryptDestroyKey(k);
    }
    n = blob(bl, M_ECDSA_PRIV_GENERIC, 32, kP256_A_X, kP256_A_Y, kP256_A_D);
    k = NULL;
    line("ecdsa.generic.import.genericpriv", import_key(g, BCRYPT_ECCPRIVATE_BLOB, bl, n, &k), 0, NULL, 0);
    if (k) {
        cb = 0xdead;
        st = BCryptSignHash(k, NULL, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, 0);
        line("ecdsa.generic.sign", st, cb, NULL, 0);
        export_key("ecdsa.generic.exportpriv", k, BCRYPT_ECCPRIVATE_BLOB, sizeof(bl), 0, 0);
        BCryptDestroyKey(k);
    }
    k = NULL;
    st = BCryptGenerateKeyPair(g, &k, 0, 0);
    line("ecdsa.generic.gen", st, 0, NULL, 0);
    if (!st) {
        BCryptFinalizeKeyPair(k, 0);
        export_key("ecdsa.generic.gen.export", k, BCRYPT_ECCPUBLIC_BLOB, sizeof(bl), 0, 0);
        BCryptDestroyKey(k);
    }
    BCryptCloseAlgorithmProvider(g, 0);
}

static void extra_section(void) {
    BCRYPT_ALG_HANDLE dh = NULL, ds = NULL, gen = NULL, p384 = NULL;
    BCRYPT_KEY_HANDLE priv = NULL, pub = NULL, dpriv = NULL, dpub = NULL, k = NULL;
    unsigned char bl[1024], full[1024], sig[200];
    ULONG n, fn, cb, i;
    char l[96];
    NTSTATUS st;
    DWORD protos[] = {0, 1, 0x200, 0x2ff, 0x301, 0x303, 0x304, 0x1000, 0xfefd, 0xfeff, 0xffff, 0x10000, 0x10303};
    ULONG flags[] = {1, 2, 4, 8, 0x10, 0x20, 0x40, 0x100, 0x10000, 0x80000000u};
    BCryptOpenAlgorithmProvider(&dh, L"ECDH_P256", NULL, 0);
    BCryptOpenAlgorithmProvider(&ds, L"ECDSA_P256", NULL, 0);
    BCryptOpenAlgorithmProvider(&p384, L"ECDH_P384", NULL, 0);
    n = blob(bl, 0x324B4345, 32, kP256_A_X, kP256_A_Y, kP256_A_D);
    import_key(dh, BCRYPT_ECCPRIVATE_BLOB, bl, n, &priv);
    n = blob(bl, 0x314B4345, 32, kP256_B_X, kP256_B_Y, NULL);
    import_key(dh, BCRYPT_ECCPUBLIC_BLOB, bl, n, &pub);
    n = blob(bl, 0x32534345, 32, kP256_A_X, kP256_A_Y, kP256_A_D);
    import_key(ds, BCRYPT_ECCPRIVATE_BLOB, bl, n, &dpriv);
    n = blob(bl, 0x31534345, 32, kP256_A_X, kP256_A_Y, NULL);
    import_key(ds, BCRYPT_ECCPUBLIC_BLOB, bl, n, &dpub);

    /* TLS protocol values. */
    g_priv = priv;
    g_pub = pub;
    for (i = 0; i < sizeof(protos) / sizeof(protos[0]); ++i) {
        BCryptBuffer b[] = {B(KDF_TLS_PRF_LABEL, tlslabel, 13), B(KDF_TLS_PRF_SEED, seed64, 64),
                            B(KDF_TLS_PRF_PROTOCOL, &protos[i], 4)};
        snprintf(l, sizeof(l), "x.tls.proto.%lx", (unsigned long)protos[i]);
        kdf(l, NULL, BCRYPT_KDF_TLS_PRF, b, 3, 48, 0, 0);
    }
    {
        DWORD p12 = 0x303;
        BCryptBuffer b[] = {B(KDF_TLS_PRF_LABEL, tlslabel, 13), B(KDF_TLS_PRF_SEED, seed64, 64),
                            B(KDF_TLS_PRF_PROTOCOL, &p12, 4), WB(KDF_HASH_ALGORITHM, L"MD5")};
        kdf("x.tls12.md5", NULL, BCRYPT_KDF_TLS_PRF, b, 4, 48, 0, 0);
        b[3].pvBuffer = (PVOID)L"SHA3-256";
        b[3].cbBuffer = 18;
        kdf("x.tls12.sha3", NULL, BCRYPT_KDF_TLS_PRF, b, 4, 48, 0, 0);
        b[3].pvBuffer = (PVOID)L"MD2";
        kdf("x.tls12.md2", NULL, BCRYPT_KDF_TLS_PRF, b, 4, 48, 0, 0);
        b[3].pvBuffer = (PVOID)L"FOO";
        kdf("x.tls12.foo", NULL, BCRYPT_KDF_TLS_PRF, b, 4, 48, 0, 0);
        b[3].cbBuffer = 0;
        kdf("x.tls12.emptyhash", NULL, BCRYPT_KDF_TLS_PRF, b, 4, 48, 0, 0);
    }
    {
        BCryptBuffer b[] = {WB(KDF_HASH_ALGORITHM, L"MD5"), B(KDF_HMAC_KEY, hkey, 14)};
        kdf("x.hmac.md5", NULL, BCRYPT_KDF_HMAC, b, 2, 16, 0, 0);
        b[0].pvBuffer = (PVOID)L"SHA3-256";
        b[0].cbBuffer = 18;
        kdf("x.hmac.sha3", NULL, BCRYPT_KDF_HMAC, b, 2, 32, 0, 0);
        b[0].pvBuffer = (PVOID)L"SHA3-512";
        kdf("x.hmac.sha3_512", NULL, BCRYPT_KDF_HMAC, b, 2, 64, 0, 0);
        b[0].pvBuffer = (PVOID)L"MD2";
        kdf("x.hmac.md2", NULL, BCRYPT_KDF_HMAC, b, 2, 16, 0, 0);
        b[0].pvBuffer = (PVOID)L"MD4";
        kdf("x.hmac.md4", NULL, BCRYPT_KDF_HMAC, b, 2, 16, 0, 0);
        b[0].pvBuffer = (PVOID)L"SHA384";
        kdf("x.hmac.sha384", NULL, BCRYPT_KDF_HMAC, b, 2, 48, 0, 0);
        b[0].pvBuffer = (PVOID)L"SHA256";
        b[0].cbBuffer = 200;
        kdf("x.hmac.bigcbname", NULL, BCRYPT_KDF_HMAC, b, 2, 32, 0, 0);
        b[0].cbBuffer = 0;
        kdf("x.hmac.emptyhashname", NULL, BCRYPT_KDF_HMAC, b, 2, 20, 0, 0);
    }
    {
        BCryptBuffer b[] = {B(KDF_HASH_ALGORITHM, L"SHA256", 6)};
        kdf("x.hash.nonulname", NULL, BCRYPT_KDF_HASH, b, 1, 32, 0, 0);
        b[0].cbBuffer = 0;
        kdf("x.hash.emptyname", NULL, BCRYPT_KDF_HASH, b, 1, 32, 0, 0);
        b[0].cbBuffer = 2;
        kdf("x.hash.oddname", NULL, BCRYPT_KDF_HASH, b, 1, 32, 0, 0);
    }
    g_priv = g_pub = NULL;

    /* Which KDFs consume the secret handle. */
    {
        struct { const char *n; LPCWSTR kdfname; ULONG cnt; ULONG cbo; } seq[] = {
            {"raw", BCRYPT_KDF_RAW_SECRET, 0, 32}, {"hash", BCRYPT_KDF_HASH, 0, 20},
            {"hmac", BCRYPT_KDF_HMAC, 1, 20}, {"tls", BCRYPT_KDF_TLS_PRF, 2, 48},
            {"concat", BCRYPT_KDF_SP80056A_CONCAT, 3, 32}, {"concatfail", BCRYPT_KDF_SP80056A_CONCAT, 1, 32},
            {"tlsfail", BCRYPT_KDF_TLS_PRF, 2, 47}, {"hashsize", BCRYPT_KDF_HASH, 0, 0},
            {"concatsize", BCRYPT_KDF_SP80056A_CONCAT, 3, 0}};
        for (i = 0; i < sizeof(seq) / sizeof(seq[0]); ++i) {
            BCRYPT_SECRET_HANDLE r = NULL;
            BCryptBuffer hb[] = {B(KDF_HMAC_KEY, hkey, 14)};
            BCryptBuffer tb[] = {B(KDF_TLS_PRF_LABEL, tlslabel, 13), B(KDF_TLS_PRF_SEED, seed64, 64)};
            BCryptBuffer cbf[] = {B(KDF_ALGORITHMID, algid, 7), B(KDF_PARTYUINFO, partyu, 5),
                                  B(KDF_PARTYVINFO, partyv, 3)};
            BCryptBuffer *bufs = seq[i].cnt == 1 && !wcscmp(seq[i].kdfname, BCRYPT_KDF_HMAC) ? hb :
                                 seq[i].cnt == 2 ? tb : seq[i].cnt ? cbf : NULL;
            BCryptSecretAgreement(priv, pub, &r, 0);
            snprintf(l, sizeof(l), "x.consume.%s.first", seq[i].n);
            kdf(l, r, seq[i].kdfname, bufs, seq[i].cnt, seq[i].cbo, seq[i].cbo == 0, 0);
            snprintf(l, sizeof(l), "x.consume.%s.then", seq[i].n);
            kdf(l, r, BCRYPT_KDF_HASH, NULL, 0, 20, 0, 0);
            BCryptDestroySecret(r);
        }
    }

    /* ECDSA flag values. */
    for (i = 0; i < sizeof(flags) / sizeof(flags[0]); ++i) {
        cb = 0xdead;
        st = BCryptSignHash(dpriv, NULL, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, flags[i]);
        snprintf(l, sizeof(l), "x.ecdsa.sign.flag.%lx", (unsigned long)flags[i]);
        line(l, st, cb, NULL, 0);
        st = BCryptVerifySignature(dpub, NULL, (PUCHAR)kDIGEST_256, 32, (PUCHAR)kP256_SIG_H256, 64, flags[i]);
        snprintf(l, sizeof(l), "x.ecdsa.verify.flag.%lx", (unsigned long)flags[i]);
        line(l, st, 0, NULL, 0);
        {
            ULONG dummy[4] = {0};
            st = BCryptVerifySignature(dpub, dummy, (PUCHAR)kDIGEST_256, 32, (PUCHAR)kP256_SIG_H256, 64, flags[i]);
            snprintf(l, sizeof(l), "x.ecdsa.verify.flagpad.%lx", (unsigned long)flags[i]);
            line(l, st, 0, NULL, 0);
            cb = 0xdead;
            st = BCryptSignHash(dpriv, dummy, (PUCHAR)kDIGEST_256, 32, sig, sizeof(sig), &cb, flags[i]);
            snprintf(l, sizeof(l), "x.ecdsa.sign.flagpad.%lx", (unsigned long)flags[i]);
            line(l, st, cb, NULL, 0);
        }
    }
    cb = 0xdead;
    st = BCryptSignHash(dpriv, NULL, (PUCHAR)kDIGEST_256, 32, NULL, 0, &cb, 2);
    line("x.ecdsa.sign.size.flag2", st, cb, NULL, 0);
    cb = 0xdead;
    st = BCryptSignHash(dpriv, NULL, NULL, 0, NULL, 0, &cb, 0);
    line("x.ecdsa.sign.size.nohash", st, cb, NULL, 0);
    cb = 0xdead;
    st = BCryptSignHash(dpub, NULL, (PUCHAR)kDIGEST_256, 32, NULL, 0, &cb, 0);
    line("x.ecdsa.sign.size.pubkey", st, cb, NULL, 0);
    cb = 0xdead;
    st = BCryptSignHash(dpriv, NULL, (PUCHAR)kDIGEST_256, 32, sig, 0, &cb, 0);
    line("x.ecdsa.sign.zerolen", st, cb, NULL, 0);

    /* Full blobs on fixed keys. */
    export_key("x.full.pub", priv, W_FULLPUB, sizeof(bl), 0, 1);
    export_key("x.full.priv", priv, W_FULLPRIV, sizeof(bl), 0, 1);
    export_key("x.full.ecdsa.pub", dpub, W_FULLPUB, sizeof(bl), 0, 1);
    export_key("x.full.ecdsa.privfrompub", dpub, W_FULLPRIV, sizeof(bl), 0, 1);
    export_key("x.full.priv.size", priv, W_FULLPRIV, 0, 1, 0);
    export_key("x.full.priv.short", priv, W_FULLPRIV, 320, 0, 0);
    fn = 0;
    BCryptExportKey(priv, NULL, W_FULLPRIV, full, sizeof(full), &fn, 0);
    k = NULL;
    st = BCryptImportKeyPair(dh, NULL, W_FULLPRIV, &k, full, fn, 0);
    line("x.full.import.priv", st, 0, NULL, 0);
    if (!st) { export_key("x.full.import.priv.export", k, BCRYPT_ECCPRIVATE_BLOB, sizeof(bl), 0, 1); BCryptDestroyKey(k); }
    k = NULL;
    st = BCryptImportKeyPair(dh, NULL, W_FULLPUB, &k, full, fn, 0);
    line("x.full.import.privaspub", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    k = NULL;
    st = BCryptImportKeyPair(dh, NULL, BCRYPT_PRIVATE_KEY_BLOB, &k, full, fn, 0);
    line("x.full.import.privasPRIVATEBLOB", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    k = NULL;
    st = BCryptImportKeyPair(dh, NULL, W_FULLPRIV, &k, full, fn - 1, 0);
    line("x.full.import.short", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    k = NULL;
    st = BCryptImportKeyPair(dh, NULL, W_FULLPRIV, &k, full, fn + 1, 0);
    line("x.full.import.long", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    k = NULL;
    st = BCryptImportKeyPair(ds, NULL, W_FULLPRIV, &k, full, fn, 0);
    line("x.full.import.intoecdsa", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    k = NULL;
    st = BCryptImportKeyPair(p384, NULL, W_FULLPRIV, &k, full, fn, 0);
    line("x.full.import.intop384", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    {
        unsigned char mod[1024];
        memcpy(mod, full, fn);
        mod[32 + 32 - 1] ^= 1; /* last byte of the prime */
        k = NULL;
        st = BCryptImportKeyPair(dh, NULL, W_FULLPRIV, &k, mod, fn, 0);
        line("x.full.import.badprime", st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
        memcpy(mod, full, fn);
        ((ULONG *)mod)[1] = 2; /* dwVersion */
        k = NULL;
        st = BCryptImportKeyPair(dh, NULL, W_FULLPRIV, &k, mod, fn, 0);
        line("x.full.import.badversion", st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
        memcpy(mod, full, fn);
        ((ULONG *)mod)[0] = 0x314B4345; /* public magic */
        k = NULL;
        st = BCryptImportKeyPair(dh, NULL, W_FULLPRIV, &k, mod, fn, 0);
        line("x.full.import.pubmagic", st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
        memcpy(mod, full, fn);
        ((ULONG *)mod)[2] = 2; /* dwCurveType */
        k = NULL;
        st = BCryptImportKeyPair(dh, NULL, W_FULLPRIV, &k, mod, fn, 0);
        line("x.full.import.curvetype2", st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
        memcpy(mod, full, fn);
        ((ULONG *)mod)[3] = 1; /* dwCurveGenerationAlgId */
        k = NULL;
        st = BCryptImportKeyPair(dh, NULL, W_FULLPRIV, &k, mod, fn, 0);
        line("x.full.import.genalg1", st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
    }
    {
        ULONG pn = 0;
        BCryptExportKey(pub, NULL, W_FULLPUB, full, sizeof(full), &pn, 0);
        k = NULL;
        st = BCryptImportKeyPair(dh, NULL, W_FULLPUB, &k, full, pn, 0);
        line("x.full.import.pub", st, 0, NULL, 0);
        if (!st) { export_key("x.full.import.pub.export", k, BCRYPT_ECCPUBLIC_BLOB, sizeof(bl), 0, 1); BCryptDestroyKey(k); }
        BCryptOpenAlgorithmProvider(&gen, L"ECDH", NULL, 0);
        k = NULL;
        st = BCryptImportKeyPair(gen, NULL, W_FULLPUB, &k, full, pn, 0);
        line("x.full.import.generic.nocurve", st, 0, NULL, 0);
        if (!st) {
            prop("x.full.import.generic.nocurve.keycurve", k, W_CURVE);
            export_key("x.full.import.generic.nocurve.export", k, BCRYPT_ECCPUBLIC_BLOB, sizeof(bl), 0, 1);
            BCryptDestroyKey(k);
        }
        prop("x.full.import.generic.nocurve.algcurve", gen, W_CURVE);
        BCryptCloseAlgorithmProvider(gen, 0);
        gen = NULL;
        BCryptOpenAlgorithmProvider(&gen, L"ECDH", NULL, 0);
        BCryptSetProperty(gen, W_CURVE, (PUCHAR)L"nistP384", 18, 0);
        k = NULL;
        st = BCryptImportKeyPair(gen, NULL, W_FULLPUB, &k, full, pn, 0);
        line("x.full.import.generic.p384.p256blob", st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
        BCryptCloseAlgorithmProvider(gen, 0);
    }
    {
        /* A non-NIST curve's full blob into named and generic providers. */
        BCRYPT_ALG_HANDLE bp = NULL, g2 = NULL;
        BCRYPT_KEY_HANDLE bk = NULL;
        ULONG bn = 0;
        BCryptOpenAlgorithmProvider(&bp, L"ECDH", NULL, 0);
        BCryptSetProperty(bp, W_CURVE, (PUCHAR)L"brainpoolP256r1", 32, 0);
        BCryptGenerateKeyPair(bp, &bk, 0, 0);
        BCryptFinalizeKeyPair(bk, 0);
        st = BCryptExportKey(bk, NULL, W_FULLPUB, full, sizeof(full), &bn, 0);
        line("x.full.bp.export", st, bn, full, 32);
        k = NULL;
        st = BCryptImportKeyPair(dh, NULL, W_FULLPUB, &k, full, bn, 0);
        line("x.full.bp.intop256", st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
        BCryptOpenAlgorithmProvider(&g2, L"ECDH", NULL, 0);
        k = NULL;
        st = BCryptImportKeyPair(g2, NULL, W_FULLPUB, &k, full, bn, 0);
        line("x.full.bp.intogeneric", st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
        BCryptDestroyKey(bk);
        BCryptCloseAlgorithmProvider(bp, 0);
        BCryptCloseAlgorithmProvider(g2, 0);
    }
    {
        cb = 0xdead;
        st = BCryptGetProperty(dh, L"AlgorithmName", bl, sizeof(bl), NULL, 0);
        line("x.prop.nullpcb", st, 0, NULL, 0);
        cb = 0xdead;
        st = BCryptGetProperty(dh, L"AlgorithmName", bl, sizeof(bl), &cb, 1);
        line("x.prop.flag", st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptGetProperty(priv, L"KeyLength", bl, sizeof(bl), &cb, 1);
        line("x.keyprop.flag", st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptGetProperty(dpriv, L"SignatureLength", NULL, 0, &cb, 0);
        line("x.keyprop.siglen.size", st, cb, NULL, 0);
        st = BCryptSetProperty(priv, L"KeyLength", bl, 4, 0);
        line("x.key.setprop", st, 0, NULL, 0);
        st = BCryptSetProperty(dh, L"KeyLength", bl, 4, 0);
        line("x.alg.setprop", st, 0, NULL, 0);
    }
    BCryptDestroyKey(priv);
    BCryptDestroyKey(pub);
    BCryptDestroyKey(dpriv);
    BCryptDestroyKey(dpub);
    BCryptCloseAlgorithmProvider(dh, 0);
    BCryptCloseAlgorithmProvider(ds, 0);
    BCryptCloseAlgorithmProvider(p384, 0);
}

/* Cases that fault inside Windows bcrypt.dll; run one per process:
 * bcrypt_ecdh_probe.exe crash <n>. The process exit code shows the fault. */
static int crash_case(int which) {
    BCRYPT_ALG_HANDLE p256 = NULL;
    BCRYPT_KEY_HANDLE k = NULL, k2 = NULL;
    BCRYPT_SECRET_HANDLE s = NULL;
    unsigned char out[128];
    ULONG cb = 0;
    NTSTATUS st = 0;
    BCryptOpenAlgorithmProvider(&p256, L"ECDH_P256", NULL, 0);
    BCryptGenerateKeyPair(p256, &k, 256, 0);
    BCryptGenerateKeyPair(p256, &k2, 256, 0);
    BCryptFinalizeKeyPair(k2, 0);
    switch (which) {
    case 0: st = BCryptSecretAgreement(k, k2, &s, 0); break;   /* unfinalized private */
    case 1: st = BCryptSecretAgreement(k2, k, &s, 0); break;   /* unfinalized public */
    case 2: st = BCryptGenerateKeyPair(NULL, &k, 256, 0); break;
    case 3: st = BCryptExportKey(k, NULL, BCRYPT_ECCPRIVATE_BLOB, out, sizeof(out), &cb, 0); break;
    case 4: st = BCryptDestroyKey(k); break;                    /* destroy unfinalized */
    case 5: st = BCryptSignHash(k, NULL, out, 32, out, sizeof(out), &cb, 0); break;
    case 6:                                                     /* public key first */
    case 7: {                                                   /* public with public */
        BCRYPT_KEY_HANDLE pub = NULL;
        unsigned char b[128];
        ULONG n = blob(b, 0x314B4345, 32, kP256_A_X, kP256_A_Y, NULL);
        import_key(p256, BCRYPT_ECCPUBLIC_BLOB, b, n, &pub);
        st = BCryptSecretAgreement(pub, which == 6 ? k2 : pub, &s, 0);
        break;
    }
    }
    printf("crash%d %08lx\n", which, (unsigned long)st);
    return 0;
}

int main(int argc, char **argv) {
    unsigned i;
    if (argc > 2) return crash_case(atoi(argv[2]));
    setvbuf(stdout, NULL, _IONBF, 0);
    for (i = 0; i < 64; ++i) seed64[i] = (unsigned char)i;
    printf("bits %u\n", (unsigned)(sizeof(void *) * 8));
    open_section();
    keypair_section();
    import_errors();
    curve_section(&kCurves[0], 1);
    curve_section(&kCurves[1], 0);
    curve_section(&kCurves[2], 0);
    ecdsa_section(&kCurves[0], kP256_SIG_H256, kP256_SIG_H384, kP256_SIG_H512, 1);
    ecdsa_section(&kCurves[1], kP384_SIG_H256, kP384_SIG_H384, kP384_SIG_H512, 0);
    ecdsa_section(&kCurves[2], kP521_SIG_H256, kP521_SIG_H384, kP521_SIG_H512, 0);
    ecdsa_generic();
    extra_section();
    printf("done\n");
    return 0;
}
