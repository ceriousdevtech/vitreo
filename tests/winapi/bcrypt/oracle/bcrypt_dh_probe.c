/* bcrypt Diffie-Hellman contract probe: the DH provider, BCRYPT_DH_PARAMETERS,
 * default and generated groups, DH key blobs, import validation, secret
 * agreement, every BCryptDeriveKey KDF on DH secrets.
 *
 * Every output line is "label status cbResult hexbytes" and deterministic:
 * derived outputs use FIXED imported key pairs from bcrypt_dh_vectors.h
 * (inputs only). Random keys print only sizes, statuses and bit-length
 * classes; groups Windows picks itself are printed only when standard
 * (generator 2). The KDF helpers are copied from bcrypt_ecdh_probe.c. Build:
 *   x86_64-w64-mingw32-gcc -O1 -o bcrypt_dh_probe64.exe bcrypt_dh_probe.c -lbcrypt
 *   i686-w64-mingw32-gcc   -O1 -o bcrypt_dh_probe32.exe bcrypt_dh_probe.c -lbcrypt
 * Expected: bcrypt_dh_probe.expected (x64), bcrypt_dh_probe.x86.expected,
 * bcrypt_dh_probe.crash.expected (`crash <n>`, one case per process).
 */
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <stdlib.h>
#include "bcrypt_dh_vectors.h"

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
#define P_DH_ALG ((BCRYPT_ALG_HANDLE)(ULONG_PTR)0x281)
#define W_HKDF_HASH L"HkdfHashAlgorithm"
#define W_HKDF_SALT L"HkdfSaltAndFinalize"
#define W_HKDF_PRK L"HkdfPrkAndFinalize"
#define W_CURVE_LIST L"ECCCurveNameList"
#define W_DH_PUB L"DHPUBLICBLOB"
#define W_DH_PRIV L"DHPRIVATEBLOB"
#define W_DH_LEGACY_PUB L"CAPIDHPUBLICBLOB"
#define W_DH_LEGACY_PRIV L"CAPIDHPRIVATEBLOB"
#define W_DH_PARAMS L"DHParameters"
#define M_DH_PUB 0x42504844u
#define M_DH_PRIV 0x56504844u
#define M_DH_PARAMS 0x4d504844u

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

/* ------------------------------------------------------------------------- */
/* DH helpers                                                                */
/* ------------------------------------------------------------------------- */

static unsigned char g_buf[3][8192];

static void put32(unsigned char *p, ULONG v) { memcpy(p, &v, 4); }

/* BCRYPT_DH_KEY_BLOB || p || g || y [|| x]; returns its size. */
static ULONG dhblob(unsigned char *out, ULONG magic, ULONG n, const unsigned char *p,
                    const unsigned char *g, const unsigned char *y, const unsigned char *x) {
    put32(out, magic);
    put32(out + 4, n);
    memcpy(out + 8, p, n);
    memcpy(out + 8 + n, g, n);
    memcpy(out + 8 + 2 * n, y, n);
    if (x) memcpy(out + 8 + 3 * n, x, n);
    return 8 + (x ? 4 : 3) * n;
}

/* BCRYPT_DH_PARAMETER_HEADER || p || g; returns its size. */
static ULONG dhparams(unsigned char *out, ULONG n, const unsigned char *p, const unsigned char *g) {
    put32(out, 12 + 2 * n);
    put32(out + 4, M_DH_PARAMS);
    put32(out + 8, n);
    memcpy(out + 12, p, n);
    memcpy(out + 12 + n, g, n);
    return 12 + 2 * n;
}

static int bitlen(const unsigned char *p, ULONG n) {
    ULONG i;
    for (i = 0; i < n; ++i)
        if (p[i]) {
            int b = 8;
            while (!(p[i] & (1 << (b - 1)))) --b;
            return (int)((n - i - 1) * 8 + b);
        }
    return 0;
}

static int is_two(const unsigned char *p, ULONG n) { return bitlen(p, n) == 2 && p[n - 1] == 2; }

/* Exponent size class: the smallest of 160/256/384/512/... holding x. */
static int xclass(int bits) {
    if (bits <= 160) return 160;
    if (bits <= 256) return 256;
    if (bits <= 384) return 384;
    return (bits + 127) / 128 * 128;
}

static NTSTATUS import_dh(BCRYPT_ALG_HANDLE alg, LPCWSTR type, const unsigned char *b, ULONG cb,
                          BCRYPT_KEY_HANDLE *key, ULONG flags) {
    *key = NULL;
    return BCryptImportKeyPair(alg, NULL, type, key, (PUCHAR)b, cb, flags);
}

/* Import a blob, print the status, destroy the key. */
static void imp(const char *label, BCRYPT_ALG_HANDLE alg, LPCWSTR type, const unsigned char *b, ULONG cb,
                ULONG flags) {
    BCRYPT_KEY_HANDLE k = NULL;
    NTSTATUS st = import_dh(alg, type, b, cb, &k, flags);
    line(label, st, 0, NULL, 0);
    if (k) BCryptDestroyKey(k);
}

/* Export: full = print every byte (fixed keys); else the 8-byte header. */
static void export_dh(const char *label, BCRYPT_KEY_HANDLE k, LPCWSTR type, ULONG cbOut, int nullOut,
                      int full) {
    unsigned char *out = g_buf[2];
    ULONG cb = 0xdead;
    NTSTATUS st;
    memset(out, 0xcc, sizeof(g_buf[2]));
    st = BCryptExportKey(k, NULL, type, nullOut ? NULL : out, cbOut, &cb, 0);
    line(label, st, cb, nullOut || st ? NULL : out, nullOut || st ? 0 : (full ? cb : 8));
}

/* A randomly generated key: sizes, |p|, generator 2 or not, exponent class;
 * p and g only when g == 2 (a standard group, deterministic). */
static void describe(const char *label, BCRYPT_KEY_HANDLE k) {
    unsigned char *out = g_buf[2];
    ULONG cb = 0xdead, n;
    NTSTATUS st;
    memset(out, 0, sizeof(g_buf[2]));
    st = BCryptExportKey(k, NULL, W_DH_PRIV, out, sizeof(g_buf[2]), &cb, 0);
    if (st) {
        line(label, st, cb, NULL, 0);
        return;
    }
    n = ((ULONG *)out)[1];
    printf("%s %08lx %lu magic=%08lx cbKey=%lu pbits=%d g2=%d ybits<=p=%d xclass=%d", label, (unsigned long)st,
           (unsigned long)cb, (unsigned long)((ULONG *)out)[0], (unsigned long)n, bitlen(out + 8, n),
           is_two(out + 8 + n, n), bitlen(out + 8 + 2 * n, n) <= bitlen(out + 8, n),
           xclass(bitlen(out + 8 + 3 * n, n)));
    if (is_two(out + 8 + n, n)) {
        printf(" p=");
        hex(out + 8, n);
    }
    printf("\n");
}

static const wchar_t *kKeyProps[] = {
    L"AlgorithmName", L"KeyLength", L"KeyStrength", L"BlockLength", L"KeyLengths",
    L"ObjectLength", L"HashDigestLength", L"SignatureLength", L"PublicKeyLength",
    L"ChainingMode", L"PaddingSchemes", L"ProviderHandle", L"MessageBlockLength",
    L"EffectiveKeyLength", L"KeyObjectLength", L"ECCCurveName",
};

/* Every key property except DHParameters (printed separately). */
static void key_props(const char *prefix, BCRYPT_HANDLE h) {
    unsigned i;
    char l[128];
    for (i = 0; i < sizeof(kKeyProps) / sizeof(kKeyProps[0]); ++i) {
        snprintf(l, sizeof(l), "%s.%ls", prefix, kKeyProps[i]);
        prop(l, h, kKeyProps[i]);
    }
}

/* DHParameters: size, status, and the bytes when deterministic. */
static void dh_params_prop(const char *label, BCRYPT_HANDLE h, int full) {
    unsigned char *out = g_buf[2];
    char l[128];
    ULONG cb = 0xdead;
    NTSTATUS st = BCryptGetProperty(h, W_DH_PARAMS, NULL, 0, &cb, 0);
    snprintf(l, sizeof(l), "%s.size", label);
    line(l, st, cb, NULL, 0);
    memset(out, 0xcc, sizeof(g_buf[2]));
    cb = 0xdead;
    st = BCryptGetProperty(h, W_DH_PARAMS, out, sizeof(g_buf[2]), &cb, 0);
    line(label, st, cb, st == 0 ? out : NULL, st == 0 ? (full ? cb : 12) : 0);
    if (st == 0) {
        ULONG want = cb;
        cb = 0xdead;
        st = BCryptGetProperty(h, W_DH_PARAMS, out, want - 1, &cb, 0);
        snprintf(l, sizeof(l), "%s.short", label);
        line(l, st, cb, NULL, 0);
    }
}

typedef struct {
    const char *name;
    ULONG n;
    const unsigned char *p, *g, *ax, *ay, *bx, *by;
} Group;

static const Group kGroups[3] = {
    {"G512", kG512_BYTES, kG512_P, kG512_G, kG512_A_X, kG512_A_Y, kG512_B_X, kG512_B_Y},
    {"G1024", kG1024_BYTES, kG1024_P, kG1024_G, kG1024_A_X, kG1024_A_Y, kG1024_B_X, kG1024_B_Y},
    {"FF2048", kFF2048_BYTES, kFF2048_P, kFF2048_G, kFF2048_A_X, kFF2048_A_Y, kFF2048_B_X, kFF2048_B_Y},
};

/* ------------------------------------------------------------------------- */
/* Provider                                                                  */
/* ------------------------------------------------------------------------- */

static void open_section(void) {
    BCRYPT_ALG_HANDLE h = NULL, h2 = NULL;
    BCRYPT_KEY_HANDLE k = NULL;
    NTSTATUS st;
    unsigned char *pb = g_buf[0];
    ULONG n;
    ULONG kl = 512;
    st = BCryptOpenAlgorithmProvider(&h2, L"dh", NULL, 0);
    line("open.lower", st, 0, NULL, 0);
    if (!st) BCryptCloseAlgorithmProvider(h2, 0);
    h2 = NULL;
    st = BCryptOpenAlgorithmProvider(&h2, L"DH", NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    line("open.hmac", st, 0, NULL, 0);
    if (!st) BCryptCloseAlgorithmProvider(h2, 0);
    h2 = NULL;
    st = BCryptOpenAlgorithmProvider(&h2, L"DH", L"Microsoft Primitive Provider", 0);
    line("open.impl", st, 0, NULL, 0);
    if (!st) BCryptCloseAlgorithmProvider(h2, 0);
    h2 = NULL;
    st = BCryptOpenAlgorithmProvider(&h2, L"DH", NULL, 1);
    line("open.flag1", st, 0, NULL, 0);
    if (!st) BCryptCloseAlgorithmProvider(h2, 0);
    st = BCryptOpenAlgorithmProvider(&h, L"DH", NULL, 0);
    line("open", st, 0, NULL, 0);
    props("alg", h);
    props("pseudo", P_DH_ALG);
    n = dhparams(pb, kG512_BYTES, kG512_P, kG512_G);
    st = BCryptSetProperty(h, W_DH_PARAMS, pb, n, 0);
    line("alg.set.params", st, 0, NULL, 0);
    st = BCryptSetProperty(h, L"KeyLength", (PUCHAR)&kl, 4, 0);
    line("alg.set.keylength", st, 0, NULL, 0);
    st = BCryptSetProperty(P_DH_ALG, W_DH_PARAMS, pb, n, 0);
    line("pseudo.set.params", st, 0, NULL, 0);
    st = BCryptGenerateSymmetricKey(h, &k, NULL, 0, pb, 16, 0);
    line("alg.gensymmetric", st, 0, NULL, 0);
    k = NULL;
    st = BCryptImportKey(h, NULL, BCRYPT_KEY_DATA_BLOB, &k, NULL, 0, pb, 16, 0);
    line("alg.importkey", st, 0, NULL, 0);
    st = BCryptGenerateKeyPair(P_DH_ALG, &k, 512, 0);
    line("pseudo.gen", st, 0, NULL, 0);
    if (!st) {
        st = BCryptFinalizeKeyPair(k, 0);
        line("pseudo.final", st, 0, NULL, 0);
        describe("pseudo.key", k);
        prop("pseudo.key.ProviderHandle", k, L"ProviderHandle");
        BCryptDestroyKey(k);
    }
    st = BCryptCloseAlgorithmProvider(h, 0);
    line("close", st, 0, NULL, 0);
    st = BCryptCloseAlgorithmProvider(h, 0);
    line("close.again", st, 0, NULL, 0);
}

/* ------------------------------------------------------------------------- */
/* BCryptGenerateKeyPair / DHParameters / BCryptFinalizeKeyPair              */
/* ------------------------------------------------------------------------- */

static void gen_section(void) {
    BCRYPT_ALG_HANDLE h = NULL;
    BCRYPT_KEY_HANDLE k = NULL;
    NTSTATUS st;
    char l[96];
    unsigned i;
    unsigned char *pb = g_buf[0];
    ULONG n;
    static const ULONG lens[] = {0, 64, 448, 504, 511, 512, 513, 520, 568, 576, 1000, 1024, 4032,
                                 4095, 4096, 4097, 4160, 8192, 0xFFFFFFFFu};
    BCryptOpenAlgorithmProvider(&h, L"DH", NULL, 0);
    for (i = 0; i < sizeof(lens) / sizeof(lens[0]); ++i) {
        k = NULL;
        st = BCryptGenerateKeyPair(h, &k, lens[i], 0);
        snprintf(l, sizeof(l), "gen.%lu", (unsigned long)lens[i]);
        line(l, st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
    }
    k = NULL;
    st = BCryptGenerateKeyPair(h, &k, 512, 1);
    line("gen.flag1", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);

    /* An unfinalized 512-bit key. */
    k = NULL;
    BCryptGenerateKeyPair(h, &k, 512, 0);
    key_props("pre", k);
    dh_params_prop("pre.DHParameters", k, 1);
    export_dh("pre.export.pub", k, W_DH_PUB, 8192, 0, 0);
    st = BCryptSetProperty(k, L"KeyLength", (PUCHAR)&n, 4, 0);
    line("pre.set.keylength", st, 0, NULL, 0);
    BCryptDestroyKey(k);

    /* BCryptSetProperty(DHParameters) variants, each on a fresh 512-bit key. */
    {
        struct { const char *n; int mode; } cases[] = {
            {"ok", 0}, {"short", 1}, {"long", 2}, {"badcblength", 3}, {"badmagic", 4}, {"keylen128", 5},
            {"keylen32", 6}, {"g0", 7}, {"g1", 8}, {"gp", 9}, {"gbig", 10}, {"peven", 11}, {"ptop0", 12},
            {"pcomposite", 13}, {"flags", 14}, {"null", 15}, {"zerolen", 16}, {"headeronly", 17},
            {"gpm1", 18}, {"cblength_small", 19}, {"p0", 20}, {"g2", 21}, {"cb8", 22}, {"cb11", 23},
            {"cb13", 24}, {"p3", 25}, {"p256", 26},
        };
        unsigned c;
        for (c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
            ULONG flags = 0, cb;
            PUCHAR in = pb;
            k = NULL;
            BCryptGenerateKeyPair(h, &k, 512, 0);
            n = dhparams(pb, kG512_BYTES, kG512_P, kG512_G);
            cb = n;
            switch (cases[c].mode) {
            case 1: cb = n - 1; break;
            case 2: cb = n + 1; break;
            case 3: put32(pb, n + 4); break;
            case 4: put32(pb + 4, M_DH_PUB); break;
            case 5: put32(pb + 8, 128); break;
            case 6: put32(pb + 8, 32); break;
            case 7: memset(pb + 12 + 64, 0, 64); break;
            case 8: memset(pb + 12 + 64, 0, 64); pb[12 + 127] = 1; break;
            case 9: memcpy(pb + 12 + 64, kG512_P, 64); break;
            case 10: memset(pb + 12 + 64, 0xff, 64); break;
            case 11: pb[12 + 63] &= 0xfe; break;
            case 12: pb[12] = 0; break;
            case 13: pb[12 + 63] ^= 0x02; break;
            case 14: flags = 1; break;
            case 15: in = NULL; break;
            case 16: cb = 0; break;
            case 17: cb = 12; break;
            case 18: memcpy(pb + 12 + 64, kG512_P, 64); pb[12 + 127] -= 1; break;
            case 19: put32(pb, 12); break;
            case 20: memset(pb + 12, 0, 64); break;
            case 21: memset(pb + 12 + 64, 0, 64); pb[12 + 127] = 2; break;
            case 22: cb = 8; break;
            case 23: cb = 11; break;
            case 24: cb = 13; break;
            case 25: memset(pb + 12, 0, 64); pb[12 + 63] = 3; break;
            case 26: memset(pb + 12, 0, 32); break;
            }
            NTSTATUS set;
            set = st = BCryptSetProperty(k, W_DH_PARAMS, in, cb, flags);
            snprintf(l, sizeof(l), "setp.%s", cases[c].n);
            line(l, st, 0, NULL, 0);
            st = BCryptFinalizeKeyPair(k, 0);
            snprintf(l, sizeof(l), "setp.%s.final", cases[c].n);
            line(l, st, 0, NULL, 0);
            if (!st && set) {
                /* refused: Windows generated a random group */
                snprintf(l, sizeof(l), "setp.%s.key", cases[c].n);
                describe(l, k);
            } else if (!st) {
                unsigned char *out = g_buf[1];
                ULONG cbo = 0xdead;
                NTSTATUS st2 = BCryptExportKey(k, NULL, W_DH_PUB, out, 8192, &cbo, 0);
                snprintf(l, sizeof(l), "setp.%s.pg", cases[c].n);
                /* header, p, g: the y half is random */
                line(l, st2, cbo, st2 ? NULL : out, st2 ? 0 : 8 + 2 * ((ULONG *)out)[1]);
                if (cases[c].mode != 0 && st2 == 0) {
                    snprintf(l, sizeof(l), "setp.%s.key", cases[c].n);
                    describe(l, k);
                }
            }
            BCryptDestroyKey(k);
        }
    }

    /* The accepted parameters, end to end on one key. */
    k = NULL;
    BCryptGenerateKeyPair(h, &k, 512, 0);
    n = dhparams(pb, kG512_BYTES, kG512_P, kG512_G);
    st = BCryptSetProperty(k, W_DH_PARAMS, pb, n, 0);
    line("set.ok", st, 0, NULL, 0);
    dh_params_prop("set.DHParameters", k, 1);
    key_props("set", k);
    st = BCryptSetProperty(k, W_DH_PARAMS, pb, n, 0);
    line("set.again", st, 0, NULL, 0);
    {
        unsigned char *p2 = g_buf[1];
        ULONG n2 = dhparams(p2, kG512_BYTES, kG512_P, kG512_P);
        p2[12 + 64] = 0; /* g = p with its top byte cleared: a valid g < p */
        p2[12 + 127] = 5;
        st = BCryptSetProperty(k, W_DH_PARAMS, p2, n2, 0);
        line("set.replace", st, 0, NULL, 0);
        dh_params_prop("set.replace.DHParameters", k, 1);
    }
    st = BCryptFinalizeKeyPair(k, 0);
    line("set.final", st, 0, NULL, 0);
    st = BCryptFinalizeKeyPair(k, 0);
    line("set.final.again", st, 0, NULL, 0);
    dh_params_prop("set.final.DHParameters", k, 1);
    key_props("final", k);
    export_dh("final.pub.size", k, W_DH_PUB, 0, 1, 0);
    export_dh("final.priv.size", k, W_DH_PRIV, 0, 1, 0);
    export_dh("final.pub.short", k, W_DH_PUB, 199, 0, 0);
    export_dh("final.priv.short", k, W_DH_PRIV, 263, 0, 0);
    export_dh("final.pubblob", k, BCRYPT_PUBLIC_KEY_BLOB, 8192, 0, 0);
    export_dh("final.privblob", k, BCRYPT_PRIVATE_KEY_BLOB, 8192, 0, 0);
    export_dh("final.legacypub", k, W_DH_LEGACY_PUB, 8192, 0, 0);
    export_dh("final.legacypriv", k, W_DH_LEGACY_PRIV, 8192, 0, 0);
    export_dh("final.eccpub", k, BCRYPT_ECCPUBLIC_BLOB, 8192, 0, 0);
    export_dh("final.foo", k, L"FOO", 8192, 0, 0);
    describe("final.key", k);
    {
        ULONG cb = 0xdead;
        st = BCryptExportKey(k, NULL, W_DH_PUB, g_buf[1], 8192, &cb, 1);
        line("final.export.flag", st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptExportKey(k, NULL, NULL, g_buf[1], 8192, &cb, 0);
        line("final.export.nulltype", st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptExportKey(k, k, W_DH_PUB, g_buf[1], 8192, &cb, 0);
        line("final.export.exportkey", st, cb, NULL, 0);
    }
    BCryptDestroyKey(k);

    /* 1024-bit key given 512-bit parameters, and the reverse. */
    k = NULL;
    BCryptGenerateKeyPair(h, &k, 1024, 0);
    n = dhparams(pb, kG512_BYTES, kG512_P, kG512_G);
    st = BCryptSetProperty(k, W_DH_PARAMS, pb, n, 0);
    line("set.1024with512", st, 0, NULL, 0);
    BCryptDestroyKey(k);
    k = NULL;
    BCryptGenerateKeyPair(h, &k, 0, 0);
    n = dhparams(pb, kG512_BYTES, kG512_P, kG512_G);
    st = BCryptSetProperty(k, W_DH_PARAMS, pb, n, 0);
    line("set.len0with512", st, 0, NULL, 0);
    BCryptDestroyKey(k);
    k = NULL;
    BCryptGenerateKeyPair(h, &k, 0, 0);
    n = dhparams(pb, kG1024_BYTES, kG1024_P, kG1024_G);
    st = BCryptSetProperty(k, W_DH_PARAMS, pb, n, 0);
    line("set.len0with1024", st, 0, NULL, 0);
    if (!st) {
        st = BCryptFinalizeKeyPair(k, 0);
        line("set.len0with1024.final", st, 0, NULL, 0);
        describe("set.len0with1024.key", k);
    }
    BCryptDestroyKey(k);
    k = NULL;
    BCryptGenerateKeyPair(h, &k, 2048, 0);
    n = dhparams(pb, kFF2048_BYTES, kFF2048_P, kFF2048_G);
    st = BCryptSetProperty(k, W_DH_PARAMS, pb, n, 0);
    line("set.ff2048", st, 0, NULL, 0);
    st = BCryptFinalizeKeyPair(k, 0);
    line("set.ff2048.final", st, 0, NULL, 0);
    describe("set.ff2048.key", k);
    BCryptDestroyKey(k);
    k = NULL;
    BCryptGenerateKeyPair(h, &k, 1024, 0);
    n = dhparams(pb, kG1024_BYTES, kG1024_P, kG1024_G);
    st = BCryptSetProperty(k, W_DH_PARAMS, pb, n, 0);
    line("set.g1024", st, 0, NULL, 0);
    st = BCryptFinalizeKeyPair(k, 0);
    line("set.g1024.final", st, 0, NULL, 0);
    describe("set.g1024.key", k);
    BCryptDestroyKey(k);
    BCryptCloseAlgorithmProvider(h, 0);
}

/* Groups Windows chooses when no DHParameters were set. */
static void default_section(void) {
    BCRYPT_ALG_HANDLE h = NULL;
    static const ULONG lens[] = {0, 512, 576, 1024, 1088, 1536, 1984, 2048, 2112, 2560, 3008, 3072,
                                 3136, 4032, 4096};
    unsigned i;
    char l[96];
    BCryptOpenAlgorithmProvider(&h, L"DH", NULL, 0);
    for (i = 0; i < sizeof(lens) / sizeof(lens[0]); ++i) {
        BCRYPT_KEY_HANDLE k = NULL;
        NTSTATUS st = BCryptGenerateKeyPair(h, &k, lens[i], 0);
        snprintf(l, sizeof(l), "def.%lu.final", (unsigned long)lens[i]);
        if (!st) st = BCryptFinalizeKeyPair(k, 0);
        line(l, st, 0, NULL, 0);
        if (st) continue;
        snprintf(l, sizeof(l), "def.%lu", (unsigned long)lens[i]);
        describe(l, k);
        snprintf(l, sizeof(l), "def.%lu.KeyLength", (unsigned long)lens[i]);
        prop(l, k, L"KeyLength");
        snprintf(l, sizeof(l), "def.%lu.KeyStrength", (unsigned long)lens[i]);
        prop(l, k, L"KeyStrength");
        snprintf(l, sizeof(l), "def.%lu.DHParameters", (unsigned long)lens[i]);
        dh_params_prop(l, k, 0);
        BCryptDestroyKey(k);
    }
    BCryptCloseAlgorithmProvider(h, 0);
}

/* ------------------------------------------------------------------------- */
/* Fixed key pairs: import, export, properties, agreement, every KDF          */
/* ------------------------------------------------------------------------- */

/* CAPIDHPUBLICBLOB / CAPIDHPRIVATEBLOB: export, re-import, variants. */
static void legacy_one(const char *label, BCRYPT_ALG_HANDLE alg, LPCWSTR type, const unsigned char *src,
                       ULONG cb, int off, ULONG value, int width, ULONG newcb) {
    unsigned char *b = g_buf[1];
    BCRYPT_KEY_HANDLE k = NULL;
    NTSTATUS st;
    char l[96];
    memcpy(b, src, cb);
    if (off >= 0) {
        if (width == 1) b[off] = (unsigned char)value;
        else if (width == 2) { b[off] = (unsigned char)value; b[off + 1] = (unsigned char)(value >> 8); }
        else put32(b + off, value);
    }
    st = import_dh(alg, type, b, newcb ? newcb : cb, &k, 0);
    line(label, st, 0, NULL, 0);
    if (!st) {
        snprintf(l, sizeof(l), "%s.export", label);
        export_dh(l, k, wcscmp(type, W_DH_LEGACY_PRIV) == 0 ? W_DH_PRIV : W_DH_PUB, 8192, 0, 1);
        BCryptDestroyKey(k);
    }
}

/* CAPIDHPRIVATEBLOB of a synthetic group: p = all ones, g = 2, y = 2, x = 3. */
static void legacy_size(const char *label, BCRYPT_ALG_HANDLE alg, ULONG bits) {
    unsigned char *t = g_buf[1] + 4096;
    ULONG nb = (bits + 7) / 8, cb = 52 + 4 * nb;
    BCRYPT_KEY_HANDLE k = NULL;
    NTSTATUS st;
    memset(t, 0, cb);
    t[0] = 7;
    t[1] = 3;
    put32(t + 4, 0xaa01);
    put32(t + 8, 0x34484400);
    put32(t + 12, bits);
    put32(t + 24, bits);
    put32(t + 28, 0xffffffffu);
    memset(t + 52, 0xff, nb);
    t[52 + nb] = 2;
    t[52 + 2 * nb] = 2;
    t[52 + 3 * nb] = 3;
    st = import_dh(alg, W_DH_LEGACY_PRIV, t, cb, &k, 0);
    line(label, st, 0, NULL, 0);
    if (!st) {
        char l[96];
        snprintf(l, sizeof(l), "%s.KeyLength", label);
        prop(l, k, L"KeyLength");
        BCryptDestroyKey(k);
    }
}

static void legacy_cases(const char *c, BCRYPT_ALG_HANDLE alg, BCRYPT_KEY_HANDLE priv, BCRYPT_KEY_HANDLE pub) {
    unsigned char *lp = g_buf[0] + 4096, *lq = g_buf[0] + 6144;
    ULONG cbp = 0, cbq = 0;
    char l[96];
#define L(x) (snprintf(l, sizeof(l), "%s.%s", c, x), l)
    export_dh(L("legacy.pub"), priv, W_DH_LEGACY_PUB, 8192, 0, 1);
    export_dh(L("legacy.priv"), priv, W_DH_LEGACY_PRIV, 8192, 0, 1);
    export_dh(L("legacy.pubB"), pub, W_DH_LEGACY_PUB, 8192, 0, 1);
    export_dh(L("legacy.pubB.priv"), pub, W_DH_LEGACY_PRIV, 8192, 0, 0);
    export_dh(L("legacy.pub.size"), priv, W_DH_LEGACY_PUB, 0, 1, 0);
    export_dh(L("legacy.pub.short"), priv, W_DH_LEGACY_PUB, 10, 0, 0);
    BCryptExportKey(priv, NULL, W_DH_LEGACY_PUB, lp, 2048, &cbp, 0);
    BCryptExportKey(priv, NULL, W_DH_LEGACY_PRIV, lq, 2048, &cbq, 0);
    legacy_one(L("legacy.imp.pub"), alg, W_DH_LEGACY_PUB, lp, cbp, -1, 0, 0, 0);
    legacy_one(L("legacy.imp.priv"), alg, W_DH_LEGACY_PRIV, lq, cbq, -1, 0, 0, 0);
    legacy_one(L("legacy.imp.pub.astype_priv"), alg, W_DH_LEGACY_PRIV, lp, cbp, -1, 0, 0, 0);
    legacy_one(L("legacy.imp.priv.astype_pub"), alg, W_DH_LEGACY_PUB, lq, cbq, -1, 0, 0, 0);
    legacy_one(L("legacy.imp.pub.asdh"), alg, W_DH_PUB, lp, cbp, -1, 0, 0, 0);
    legacy_one(L("legacy.imp.pub.btype7"), alg, W_DH_LEGACY_PUB, lp, cbp, 0, 7, 1, 0);
    legacy_one(L("legacy.imp.pub.btype1"), alg, W_DH_LEGACY_PUB, lp, cbp, 0, 1, 1, 0);
    legacy_one(L("legacy.imp.pub.ver2"), alg, W_DH_LEGACY_PUB, lp, cbp, 1, 2, 1, 0);
    legacy_one(L("legacy.imp.pub.ver4"), alg, W_DH_LEGACY_PUB, lp, cbp, 1, 4, 1, 0);
    legacy_one(L("legacy.imp.pub.reserved"), alg, W_DH_LEGACY_PUB, lp, cbp, 2, 1, 2, 0);
    legacy_one(L("legacy.imp.pub.alg_ephem"), alg, W_DH_LEGACY_PUB, lp, cbp, 4, 0xaa02, 4, 0);
    legacy_one(L("legacy.imp.pub.alg_rsa"), alg, W_DH_LEGACY_PUB, lp, cbp, 4, 0xa400, 4, 0);
    legacy_one(L("legacy.imp.pub.alg0"), alg, W_DH_LEGACY_PUB, lp, cbp, 4, 0, 4, 0);
    legacy_one(L("legacy.imp.pub.magic"), alg, W_DH_LEGACY_PUB, lp, cbp, 8, 0x31484400, 4, 0);
    legacy_one(L("legacy.imp.pub.magic_priv"), alg, W_DH_LEGACY_PUB, lp, cbp, 8, 0x34484400, 4, 0);
    legacy_one(L("legacy.imp.pub.bitlenp504"), alg, W_DH_LEGACY_PUB, lp, cbp, 12, 504, 4, 0);
    legacy_one(L("legacy.imp.pub.bitlenp513"), alg, W_DH_LEGACY_PUB, lp, cbp, 12, 513, 4, 0);
    legacy_one(L("legacy.imp.pub.bitlenq8"), alg, W_DH_LEGACY_PUB, lp, cbp, 16, 8, 4, cbp + 1);
    legacy_one(L("legacy.imp.pub.bitlenj8"), alg, W_DH_LEGACY_PUB, lp, cbp, 20, 8, 4, cbp + 1);
    legacy_one(L("legacy.imp.pub.counter0"), alg, W_DH_LEGACY_PUB, lp, cbp, 24, 0, 4, 0);
    legacy_one(L("legacy.imp.pub.seed"), alg, W_DH_LEGACY_PUB, lp, cbp, 28, 0x55, 1, 0);
    legacy_one(L("legacy.imp.pub.short1"), alg, W_DH_LEGACY_PUB, lp, cbp, -1, 0, 0, cbp - 1);
    legacy_one(L("legacy.imp.pub.long1"), alg, W_DH_LEGACY_PUB, lp, cbp, -1, 0, 0, cbp + 1);
    legacy_one(L("legacy.imp.pub.header"), alg, W_DH_LEGACY_PUB, lp, cbp, -1, 0, 0, 8);
    legacy_one(L("legacy.imp.pub.y0"), alg, W_DH_LEGACY_PUB, lp, cbp, 48 + 128, 0, 4, 0);
    legacy_one(L("legacy.imp.priv.magic_pub"), alg, W_DH_LEGACY_PRIV, lq, cbq, 8, 0x33484400, 4, 0);
    legacy_one(L("legacy.imp.priv.bitlenx256"), alg, W_DH_LEGACY_PRIV, lq, cbq, 24, 256, 4, 0);
    legacy_one(L("legacy.imp.priv.bitlenx0"), alg, W_DH_LEGACY_PRIV, lq, cbq, 24, 0, 4, 0);
    legacy_one(L("legacy.imp.priv.short1"), alg, W_DH_LEGACY_PRIV, lq, cbq, -1, 0, 0, cbq - 1);
    legacy_one(L("legacy.imp.priv.long1"), alg, W_DH_LEGACY_PRIV, lq, cbq, -1, 0, 0, cbq + 1);
    {
        static const ULONG sizes[] = {448, 504, 512, 520, 576, 1000, 1024, 2048, 4032, 4096, 4104, 4160};
        unsigned i;
        for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
            char nm[64];
            snprintf(nm, sizeof(nm), "legacy.size%lu", (unsigned long)sizes[i]);
            legacy_size(L(nm), alg, sizes[i]);
        }
    }
    {
        struct { const char *n; int off; ULONG v; int w; int dcb; } pv[] = {
            {"btype6", 0, 6, 1, 0}, {"btype1", 0, 1, 1, 0}, {"ver2", 1, 2, 1, 0}, {"ver4", 1, 4, 1, 0},
            {"reserved", 2, 1, 2, 0}, {"alg_ephem", 4, 0xaa02, 4, 0}, {"alg_rsa", 4, 0xa400, 4, 0},
            {"alg0", 4, 0, 4, 0}, {"magic_dh1", 8, 0x31484400, 4, 0}, {"magic_dh2", 8, 0x32484400, 4, 0},
            {"magic0", 8, 0, 4, 0}, {"bitlenp504", 12, 504, 4, 0}, {"bitlenp520", 12, 520, 4, 0},
            {"bitlenp513", 12, 513, 4, 0}, {"bitlenp0", 12, 0, 4, 0}, {"bitlenq8", 16, 8, 4, 1},
            {"bitlenq160", 16, 160, 4, 20}, {"bitlenj8", 20, 8, 4, 1}, {"bitlenx8", 24, 8, 4, 0},
            {"bitlenx1", 24, 1, 4, 0}, {"bitlenx160", 24, 160, 4, 0}, {"bitlenx513", 24, 513, 4, 0},
            {"bitlenx520", 24, 520, 4, 0}, {"bitlenx4096", 24, 4096, 4, 0}, {"counter0", 28, 0, 4, 0},
            {"counter1", 28, 1, 4, 0}, {"seed", 32, 0x55, 1, 0}, {"y0", 52 + 128, 0, 4, -1},
            {"x0", 52 + 192, 0, 4, -2}, {"peven", 52, 0x02, 1, 0}, {"short_header", -1, 0, 0, -3},
            {"long64", -1, 0, 0, 64},
        };
        unsigned i;
        for (i = 0; i < sizeof(pv) / sizeof(pv[0]); ++i) {
            unsigned char *t = g_buf[0] + 2048;
            ULONG cbt = cbq;
            char nm[64];
            memcpy(t, lq, cbq);
            if (pv[i].dcb == -1) memset(t + 52 + 128, 0, 64);
            else if (pv[i].dcb == -2) memset(t + 52 + 192, 0, 64);
            else if (pv[i].dcb == -3) cbt = 51;
            else if (pv[i].dcb > 0) { memset(t + cbq, 0, pv[i].dcb); cbt = cbq + pv[i].dcb; }
            snprintf(nm, sizeof(nm), "legacy.imp.priv.%s", pv[i].n);
            legacy_one(L(nm), alg, W_DH_LEGACY_PRIV, t, cbt, pv[i].dcb < 0 ? -1 : pv[i].off, pv[i].v, pv[i].w,
                       cbt);
        }
    }
#undef L
}

static void group_section(const Group *gr, int full) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE privA = NULL, pubB = NULL, privB = NULL, pubA = NULL;
    BCRYPT_SECRET_HANDLE s1 = NULL, s2 = NULL;
    unsigned char *bl = g_buf[0];
    ULONG n;
    char l[96];
    NTSTATUS st;
#define L(x) (snprintf(l, sizeof(l), "%s.%s", gr->name, x), l)
    BCryptOpenAlgorithmProvider(&alg, L"DH", NULL, 0);
    n = dhblob(bl, M_DH_PRIV, gr->n, gr->p, gr->g, gr->ay, gr->ax);
    st = import_dh(alg, W_DH_PRIV, bl, n, &privA, 0);
    line(L("imp.privA"), st, 0, NULL, 0);
    n = dhblob(bl, M_DH_PUB, gr->n, gr->p, gr->g, gr->by, NULL);
    st = import_dh(alg, W_DH_PUB, bl, n, &pubB, 0);
    line(L("imp.pubB"), st, 0, NULL, 0);
    n = dhblob(bl, M_DH_PRIV, gr->n, gr->p, gr->g, gr->by, gr->bx);
    st = import_dh(alg, BCRYPT_PRIVATE_KEY_BLOB, bl, n, &privB, 0);
    line(L("imp.privB.generic"), st, 0, NULL, 0);
    n = dhblob(bl, M_DH_PUB, gr->n, gr->p, gr->g, gr->ay, NULL);
    st = import_dh(alg, BCRYPT_PUBLIC_KEY_BLOB, bl, n, &pubA, 0);
    line(L("imp.pubA.generic"), st, 0, NULL, 0);
    export_dh(L("privA.export.priv"), privA, W_DH_PRIV, 8192, 0, 1);
    export_dh(L("privA.export.pub"), privA, W_DH_PUB, 8192, 0, 1);
    export_dh(L("pubB.export.pub"), pubB, W_DH_PUB, 8192, 0, 1);
    export_dh(L("pubB.export.priv"), pubB, W_DH_PRIV, 8192, 0, 0);
    export_dh(L("pubB.export.privblob"), pubB, BCRYPT_PRIVATE_KEY_BLOB, 8192, 0, 0);
    st = BCryptFinalizeKeyPair(privA, 0);
    line(L("privA.finalize"), st, 0, NULL, 0);
    if (full) legacy_cases(gr->name, alg, privA, pubB);
    if (full) {
        key_props(L("privA"), privA);
        key_props(L("pubB"), pubB);
        dh_params_prop(L("pubB.DHParameters"), pubB, 1);
    }
    dh_params_prop(L("privA.DHParameters"), privA, 1);
    prop(L("privA.KeyLength"), privA, L"KeyLength");
    prop(L("privA.KeyStrength"), privA, L"KeyStrength");

    st = BCryptSecretAgreement(privA, pubB, &s1, 0);
    line(L("agree.ab"), st, 0, NULL, 0);
    st = BCryptSecretAgreement(privB, pubA, &s2, 0);
    line(L("agree.ba"), st, 0, NULL, 0);
    kdf(L("ab.rawfull"), s1, BCRYPT_KDF_RAW_SECRET, NULL, 0, gr->n, 0, 0);
    kdf(L("ba.rawfull"), s2, BCRYPT_KDF_RAW_SECRET, NULL, 0, gr->n, 0, 0);
    kdf(L("ab.rawbig"), s1, BCRYPT_KDF_RAW_SECRET, NULL, 0, gr->n + 7, 0, 0);
    kdf(L("ab.hash.default"), s1, BCRYPT_KDF_HASH, NULL, 0, 20, 0, 0);
    {
        BCryptBuffer b[] = {B(KDF_ALGORITHMID, algid, 7), B(KDF_PARTYUINFO, partyu, 5),
                            B(KDF_PARTYVINFO, partyv, 3)};
        kdf(L("ab.concat.size"), s1, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 0, 1, 0);
        kdf(L("ab.concat.64"), s1, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 64, 0, 0);
    }
    if (full) {
        prop(L("secret.ProviderHandle"), s1, L"ProviderHandle");
        prop(L("secret.AlgorithmName"), s1, L"AlgorithmName");
        prop(L("secret.KeyLength"), s1, L"KeyLength");
        prop(L("secret.DHParameters"), s1, W_DH_PARAMS);
        {
            ULONG v = 128;
            st = BCryptSetProperty(s1, L"KeyLength", (PUCHAR)&v, 4, 0);
            line(L("secret.setkeylength"), st, 0, NULL, 0);
        }
    }
    g_priv = privA;
    g_pub = pubB;
    kdf_matrix(gr->name, s1, full);
    g_priv = NULL;
    g_pub = NULL;
    if (full) hkdf_cases(gr->name, privA, pubB);
    st = BCryptDestroySecret(s1);
    line(L("destroysecret"), st, 0, NULL, 0);
    st = BCryptDestroySecret(s1);
    line(L("destroysecret.again"), st, 0, NULL, 0);
    BCryptDestroySecret(s2);
    st = BCryptSecretAgreement(privA, pubB, &s1, 1);
    line(L("agree.flag"), st, 0, NULL, 0);
    if (!st) BCryptDestroySecret(s1);
    s1 = NULL;
    st = BCryptSecretAgreement(privA, privB, &s1, 0);
    line(L("agree.privpriv"), st, 0, NULL, 0);
    if (!st) {
        kdf(L("privpriv.raw"), s1, BCRYPT_KDF_RAW_SECRET, NULL, 0, gr->n, 0, 0);
        BCryptDestroySecret(s1);
    }
    s1 = NULL;
    st = BCryptSecretAgreement(privA, pubA, &s1, 0);
    line(L("agree.self"), st, 0, NULL, 0);
    if (!st) {
        kdf(L("self.raw"), s1, BCRYPT_KDF_RAW_SECRET, NULL, 0, gr->n, 0, 0);
        BCryptDestroySecret(s1);
    }
    BCryptDestroyKey(privA);
    BCryptDestroyKey(pubB);
    BCryptDestroyKey(privB);
    BCryptDestroyKey(pubA);
    BCryptCloseAlgorithmProvider(alg, 0);
#undef L
}

/* A shared secret with a leading zero byte: padding of every encoding. */
static void leading_zero_one(const char *tag, const unsigned char *peer_y);

static void leading_zero_section(void) {
    leading_zero_one("lz", kG512_C_Y);
    leading_zero_one("lzd", kG512_D_Y);
    leading_zero_one("lzb", kG512_B_Y);
}

static void leading_zero_one(const char *tag, const unsigned char *peer_y) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE a = NULL, c = NULL;
    BCRYPT_SECRET_HANDLE s = NULL;
    unsigned char *bl = g_buf[0];
    ULONG n;
    NTSTATUS st;
    DWORD p_tls12 = 0x303, p_tls10 = 0x301;
    BCryptOpenAlgorithmProvider(&alg, L"DH", NULL, 0);
    n = dhblob(bl, M_DH_PRIV, 64, kG512_P, kG512_G, kG512_A_Y, kG512_A_X);
    import_dh(alg, W_DH_PRIV, bl, n, &a, 0);
    char l[64];
    n = dhblob(bl, M_DH_PUB, 64, kG512_P, kG512_G, peer_y, NULL);
    import_dh(alg, W_DH_PUB, bl, n, &c, 0);
#define LZ(x) (snprintf(l, sizeof(l), "%s.%s", tag, x), l)
    st = BCryptSecretAgreement(a, c, &s, 0);
    line(LZ("agree"), st, 0, NULL, 0);
    kdf(LZ("raw"), s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 64, 0, 0);
    kdf(LZ("raw.size"), s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 0, 1, 0);
    kdf(LZ("hash"), s, BCRYPT_KDF_HASH, NULL, 0, 20, 0, 0);
    kdf(LZ("hmac"), s, BCRYPT_KDF_HMAC, NULL, 0, 20, 0, KDF_USE_SECRET_AS_HMAC_KEY_FLAG);
    {
        BCryptBuffer b[] = {B(KDF_ALGORITHMID, algid, 7), B(KDF_PARTYUINFO, partyu, 5),
                            B(KDF_PARTYVINFO, partyv, 3)};
        kdf(LZ("concat"), s, BCRYPT_KDF_SP80056A_CONCAT, b, 3, 40, 0, 0);
    }
    {
        BCryptBuffer b[] = {B(KDF_TLS_PRF_LABEL, tlslabel, 13), B(KDF_TLS_PRF_SEED, seed64, 64),
                            B(KDF_TLS_PRF_PROTOCOL, &p_tls12, 4)};
        kdf(LZ("tls12"), s, BCRYPT_KDF_TLS_PRF, b, 3, 48, 0, 0);
        b[2].pvBuffer = &p_tls10;
        kdf(LZ("tls10"), s, BCRYPT_KDF_TLS_PRF, b, 3, 48, 0, 0);
    }
    BCryptDestroySecret(s);
    s = NULL;
    st = BCryptSecretAgreement(a, c, &s, 0);
    if (!st) {
        BCryptSetProperty(s, W_HKDF_HASH, (PUCHAR)L"SHA256", 14, 0);
        st = BCryptSetProperty(s, W_HKDF_SALT, (PUCHAR)"salty", 5, 0);
        line(LZ("hkdf.salt"), st, 0, NULL, 0);
        kdf(LZ("hkdf"), s, BCRYPT_KDF_HKDF, NULL, 0, 32, 0, 0);
        BCryptDestroySecret(s);
    }
#undef LZ
    BCryptDestroyKey(a);
    BCryptDestroyKey(c);
    BCryptCloseAlgorithmProvider(alg, 0);
}

/* ------------------------------------------------------------------------- */
/* Import validation                                                         */
/* ------------------------------------------------------------------------- */

static void import_errors(void) {
    BCRYPT_ALG_HANDLE alg = NULL;
    unsigned char *b = g_buf[0];
    unsigned char v[64];
    ULONG n;
    const ULONG N = 64;
    BCRYPT_KEY_HANDLE k = NULL;
    NTSTATUS st;
    BCryptOpenAlgorithmProvider(&alg, L"DH", NULL, 0);
#define PUB() (n = dhblob(b, M_DH_PUB, N, kG512_P, kG512_G, kG512_A_Y, NULL))
#define PRIV() (n = dhblob(b, M_DH_PRIV, N, kG512_P, kG512_G, kG512_A_Y, kG512_A_X))
    PUB(); imp("ie.pub.ok", alg, W_DH_PUB, b, n, 0);
    PUB(); imp("ie.pub.pseudo", P_DH_ALG, W_DH_PUB, b, n, 0);
    PRIV(); imp("ie.priv.ok", alg, W_DH_PRIV, b, n, 0);
    PRIV(); imp("ie.priv.aspub", alg, W_DH_PUB, b, n, 0);
    PUB(); imp("ie.pub.aspriv", alg, W_DH_PRIV, b, n, 0);
    PRIV(); imp("ie.priv.aspubblob", alg, BCRYPT_PUBLIC_KEY_BLOB, b, n, 0);
    PUB(); imp("ie.pub.aspubblob", alg, BCRYPT_PUBLIC_KEY_BLOB, b, n, 0);
    PRIV(); imp("ie.priv.asprivblob", alg, BCRYPT_PRIVATE_KEY_BLOB, b, n, 0);
    PUB(); imp("ie.pub.asprivblob", alg, BCRYPT_PRIVATE_KEY_BLOB, b, n, 0);
    PUB(); imp("ie.pub.legacy", alg, W_DH_LEGACY_PUB, b, n, 0);
    PRIV(); imp("ie.priv.legacy", alg, W_DH_LEGACY_PRIV, b, n, 0);
    PUB(); imp("ie.pub.ecc", alg, BCRYPT_ECCPUBLIC_BLOB, b, n, 0);
    PUB(); imp("ie.pub.foo", alg, L"FOO", b, n, 0);
    PUB(); imp("ie.pub.lowertype", alg, L"dhpublicblob", b, n, 0);
    PUB(); put32(b, 0x12345678); imp("ie.pub.badmagic", alg, W_DH_PUB, b, n, 0);
    PUB(); put32(b, M_DH_PARAMS); imp("ie.pub.parammagic", alg, W_DH_PUB, b, n, 0);
    PUB(); imp("ie.pub.short1", alg, W_DH_PUB, b, n - 1, 0);
    PUB(); imp("ie.pub.long1", alg, W_DH_PUB, b, n + 1, 0);
    PUB(); imp("ie.pub.header", alg, W_DH_PUB, b, 8, 0);
    PUB(); imp("ie.pub.7", alg, W_DH_PUB, b, 7, 0);
    PUB(); imp("ie.pub.0", alg, W_DH_PUB, b, 0, 0);
    PRIV(); imp("ie.priv.short1", alg, W_DH_PRIV, b, n - 1, 0);
    PRIV(); imp("ie.priv.long1", alg, W_DH_PRIV, b, n + 1, 0);
    PRIV(); imp("ie.priv.aspubsize", alg, W_DH_PRIV, b, 8 + 3 * N, 0);
    PUB(); put32(b + 4, 63); imp("ie.pub.cb63", alg, W_DH_PUB, b, 8 + 3 * 63, 0);
    PUB(); put32(b + 4, 65); imp("ie.pub.cb65", alg, W_DH_PUB, b, 8 + 3 * 65, 0);
    PUB(); put32(b + 4, 0); imp("ie.pub.cb0", alg, W_DH_PUB, b, 8, 0);
    PUB(); put32(b + 4, 56); imp("ie.pub.cb56", alg, W_DH_PUB, b, 8 + 3 * 56, 0);
    PUB(); put32(b + 4, 0x40000000); imp("ie.pub.cbhuge", alg, W_DH_PUB, b, n, 0);
    /* y range */
    PUB(); memset(b + 8 + 2 * N, 0, N); imp("ie.y0", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8 + 2 * N, 0, N); b[8 + 3 * N - 1] = 1; imp("ie.y1", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8 + 2 * N, 0, N); b[8 + 3 * N - 1] = 2; imp("ie.y2", alg, W_DH_PUB, b, n, 0);
    PUB(); memcpy(b + 8 + 2 * N, kG512_P, N); b[8 + 3 * N - 1] -= 1; imp("ie.ypm1", alg, W_DH_PUB, b, n, 0);
    PUB(); memcpy(b + 8 + 2 * N, kG512_P, N); b[8 + 3 * N - 1] -= 2; imp("ie.ypm2", alg, W_DH_PUB, b, n, 0);
    PUB(); memcpy(b + 8 + 2 * N, kG512_P, N); imp("ie.yp", alg, W_DH_PUB, b, n, 0);
    PUB(); memcpy(b + 8 + 2 * N, kG512_P, N); b[8 + 3 * N - 1] += 1; imp("ie.ypp1", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8 + 2 * N, 0xff, N); imp("ie.yff", alg, W_DH_PUB, b, n, 0);
    PUB(); memcpy(b + 8 + 2 * N, kG512_P, N); b[8 + 3 * N - 1] += 2; imp("ie.ypp2", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8 + 2 * N, 0, N); b[8 + 3 * N - 1] = 1;
    imp("ie.y1.novalidate", alg, W_DH_PUB, b, n, BCRYPT_NO_KEY_VALIDATION);
    PUB(); memset(b + 8 + 2 * N, 0, N); imp("ie.y0.novalidate", alg, W_DH_PUB, b, n, BCRYPT_NO_KEY_VALIDATION);
    PUB(); memset(b + 8 + 2 * N, 0xff, N); imp("ie.yff.novalidate", alg, W_DH_PUB, b, n, BCRYPT_NO_KEY_VALIDATION);
    /* y not in the order-q subgroup: g^x * (p-1) */
    PUB(); memcpy(v, kG512_P, N); v[N - 1] -= 1;
    {
        /* p - y is outside the subgroup when y is inside and -1 is not. */
        int i, borrow = 0;
        for (i = N - 1; i >= 0; --i) {
            int d = (int)kG512_P[i] - (int)kG512_A_Y[i] - borrow;
            borrow = d < 0;
            b[8 + 2 * N + i] = (unsigned char)(d + (borrow ? 256 : 0));
        }
    }
    imp("ie.ynotsubgroup", alg, W_DH_PUB, b, n, 0);
    /* g and p */
    PUB(); memset(b + 8 + N, 0, N); imp("ie.g0", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8 + N, 0, N); b[8 + 2 * N - 1] = 1; imp("ie.g1", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8 + N, 0, N); b[8 + 2 * N - 1] = 2; imp("ie.g2", alg, W_DH_PUB, b, n, 0);
    PUB(); memcpy(b + 8 + N, kG512_P, N); imp("ie.gp", alg, W_DH_PUB, b, n, 0);
    PUB(); memcpy(b + 8 + N, kG512_P, N); b[8 + 2 * N - 1] -= 1; imp("ie.gpm1", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8 + N, 0xff, N); imp("ie.gff", alg, W_DH_PUB, b, n, 0);
    PUB(); b[8 + N - 1] &= 0xfe; imp("ie.peven", alg, W_DH_PUB, b, n, 0);
    PUB(); b[8] = 0; imp("ie.ptop0", alg, W_DH_PUB, b, n, 0);
    PUB(); b[8 + N - 1] ^= 0x02; imp("ie.pcomposite", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8, 0, N); imp("ie.p0", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8, 0xff, N); imp("ie.pff", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8, 0, 8); imp("ie.p448", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8, 0, 32); imp("ie.p256", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8, 0, N); b[8 + N - 1] = 3; imp("ie.p3", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8, 0, N); b[8 + N - 1] = 1; imp("ie.p1", alg, W_DH_PUB, b, n, 0);
    PUB(); memset(b + 8, 0, N); b[8 + N - 1] = 2; imp("ie.p2", alg, W_DH_PUB, b, n, 0);
    PRIV(); memset(b + 8, 0, 8); imp("ie.priv.p448", alg, W_DH_PRIV, b, n, 0);
    {
        /* smallest accepted modulus: p = 2^(k-1) + 1 for each bit length k */
        static const int ks[] = {2, 3, 8, 9, 16, 17, 18, 19, 20, 23, 24, 25, 28, 30, 31, 32, 33, 63, 64, 65, 128, 129, 160, 161, 255, 256, 257, 511};
        unsigned i;
        for (i = 0; i < sizeof(ks) / sizeof(ks[0]); ++i) {
            char l[48];
            int k = ks[i];
            PUB();
            memset(b + 8, 0, N);
            b[8 + N - 1 - (k - 1) / 8] |= (unsigned char)(1 << ((k - 1) % 8));
            b[8 + N - 1] |= 1;
            memset(b + 8 + 2 * N, 0, N);
            b[8 + 3 * N - 1] = 2; /* y = 2 */
            snprintf(l, sizeof(l), "ie.pbits%d", k);
            imp(l, alg, W_DH_PUB, b, n, 0);
        }
    }
    PUB(); memcpy(b + 8 + 2 * N, kG512_P, N); imp("ie.yp.novalidate", alg, W_DH_PUB, b, n, BCRYPT_NO_KEY_VALIDATION);
    PUB(); memcpy(b + 8 + 2 * N, kG512_P, N); b[8 + 3 * N - 1] -= 1;
    imp("ie.ypm1.novalidate", alg, W_DH_PUB, b, n, BCRYPT_NO_KEY_VALIDATION);
    PUB(); memcpy(b + 8 + 2 * N, kG512_P, N); b[8 + 3 * N - 1] += 1;
    imp("ie.ypp1.novalidate", alg, W_DH_PUB, b, n, BCRYPT_NO_KEY_VALIDATION);
    PRIV(); memset(b + 8 + 2 * N, 0, N); b[8 + 3 * N - 1] = 1; imp("ie.priv.y1", alg, W_DH_PRIV, b, n, 0);
    PRIV(); memset(b + 8 + 2 * N, 0, N); b[8 + 3 * N - 1] = 1;
    imp("ie.priv.y1.novalidate", alg, W_DH_PRIV, b, n, BCRYPT_NO_KEY_VALIDATION);
    PRIV(); memset(b + 8 + 2 * N, 0, N);
    st = import_dh(alg, W_DH_PRIV, b, n, &k, BCRYPT_NO_KEY_VALIDATION);
    line("ie.priv.y0.novalidate", st, 0, NULL, 0);
    if (!st) {
        export_dh("ie.priv.y0.novalidate.export", k, W_DH_PRIV, 8192, 0, 1);
        BCryptDestroyKey(k);
    }
    PRIV(); memset(b + 8 + 3 * N, 0, N); imp("ie.x0.novalidate", alg, W_DH_PRIV, b, n, BCRYPT_NO_KEY_VALIDATION);
    PRIV(); b[8 + N - 1] &= 0xfe; imp("ie.priv.peven", alg, W_DH_PRIV, b, n, 0);
    PRIV(); memset(b + 8, 0, N); b[8 + N - 1] = 3; imp("ie.priv.p3", alg, W_DH_PRIV, b, n, 0);
    PUB(); b[8 + N - 1] &= 0xfe; imp("ie.peven.novalidate", alg, W_DH_PUB, b, n, BCRYPT_NO_KEY_VALIDATION);
    PUB(); b[8 + N - 1] ^= 0x02; imp("ie.pcomposite.novalidate", alg, W_DH_PUB, b, n, BCRYPT_NO_KEY_VALIDATION);
    /* private exponent */
    PRIV(); memset(b + 8 + 3 * N, 0, N); imp("ie.x0", alg, W_DH_PRIV, b, n, 0);
    PRIV(); memset(b + 8 + 3 * N, 0, N); b[8 + 4 * N - 1] = 1; imp("ie.x1", alg, W_DH_PRIV, b, n, 0);
    PRIV(); memcpy(b + 8 + 3 * N, kG512_B_X, N); imp("ie.xmismatch", alg, W_DH_PRIV, b, n, 0);
    PRIV(); memcpy(b + 8 + 3 * N, kG512_B_X, N);
    imp("ie.xmismatch.novalidate", alg, W_DH_PRIV, b, n, BCRYPT_NO_KEY_VALIDATION);
    PRIV(); memcpy(b + 8 + 3 * N, kG512_P, N); imp("ie.xp", alg, W_DH_PRIV, b, n, 0);
    PRIV(); memcpy(b + 8 + 3 * N, kG512_P, N); b[8 + 4 * N - 1] -= 1; imp("ie.xpm1", alg, W_DH_PRIV, b, n, 0);
    PRIV(); memcpy(b + 8 + 3 * N, kG512_P, N); b[8 + 4 * N - 1] -= 2; imp("ie.xpm2", alg, W_DH_PRIV, b, n, 0);
    PRIV(); memset(b + 8 + 3 * N, 0xff, N); imp("ie.xff", alg, W_DH_PRIV, b, n, 0);
    PRIV(); memset(b + 8 + 2 * N, 0, N); imp("ie.priv.y0", alg, W_DH_PRIV, b, n, 0);
    PRIV(); memset(b + 8 + 2 * N, 0, N);
    st = import_dh(alg, W_DH_PRIV, b, n, &k, 0);
    if (!st) {
        export_dh("ie.priv.y0.export", k, W_DH_PRIV, 8192, 0, 1);
        BCryptDestroyKey(k);
    }
    PRIV(); imp("ie.priv.flags1", alg, W_DH_PRIV, b, n, 1);
    PRIV(); imp("ie.priv.flags2", alg, W_DH_PRIV, b, n, 2);
    PRIV(); imp("ie.priv.flags9", alg, W_DH_PRIV, b, n, 9);
    PRIV(); imp("ie.priv.novalidate", alg, W_DH_PRIV, b, n, BCRYPT_NO_KEY_VALIDATION);
    /* sizes: 4096-bit and 4160-bit blobs (FF2048 p zero-extended) */
    {
        unsigned char *big = g_buf[1];
        ULONG nn;
        for (nn = 512; nn <= 520; nn += 8) {
            char l[64];
            memset(big, 0, 8 + 3 * nn);
            put32(big, M_DH_PUB);
            put32(big + 4, nn);
            memcpy(big + 8 + (nn - 256), kFF2048_P, 256);
            memcpy(big + 8 + nn + (nn - 256), kFF2048_G, 256);
            memcpy(big + 8 + 2 * nn + (nn - 256), kFF2048_A_Y, 256);
            snprintf(l, sizeof(l), "ie.pad%lu", (unsigned long)nn);
            st = import_dh(alg, W_DH_PUB, big, 8 + 3 * nn, &k, 0);
            line(l, st, 0, NULL, 0);
            if (!st) {
                snprintf(l, sizeof(l), "ie.pad%lu.KeyLength", (unsigned long)nn);
                prop(l, k, L"KeyLength");
                snprintf(l, sizeof(l), "ie.pad%lu.export", (unsigned long)nn);
                export_dh(l, k, W_DH_PUB, 8192, 0, 0);
                BCryptDestroyKey(k);
            }
        }
        /* FF2048 in a 2112-bit field (264 bytes) */
        nn = 264;
        memset(big, 0, 8 + 3 * nn);
        put32(big, M_DH_PUB);
        put32(big + 4, nn);
        memcpy(big + 8 + 8, kFF2048_P, 256);
        memcpy(big + 8 + nn + 8, kFF2048_G, 256);
        memcpy(big + 8 + 2 * nn + 8, kFF2048_A_Y, 256);
        st = import_dh(alg, W_DH_PUB, big, 8 + 3 * nn, &k, 0);
        line("ie.pad264", st, 0, NULL, 0);
        if (!st) {
            prop("ie.pad264.KeyLength", k, L"KeyLength");
            prop("ie.pad264.KeyStrength", k, L"KeyStrength");
            export_dh("ie.pad264.export", k, W_DH_PUB, 8192, 0, 0);
            dh_params_prop("ie.pad264.DHParameters", k, 0);
            BCryptDestroyKey(k);
        }
    }
    {
        ULONG cb = 0;
        PUB();
        st = BCryptImportKeyPair(alg, NULL, NULL, &k, b, n, 0);
        line("ie.nulltype", st, 0, NULL, 0);
        st = BCryptImportKeyPair(alg, NULL, W_DH_PUB, &k, NULL, n, 0);
        line("ie.nullinput", st, 0, NULL, 0);
        (void)cb;
    }
#undef PUB
#undef PRIV
    BCryptCloseAlgorithmProvider(alg, 0);
}

/* ------------------------------------------------------------------------- */
/* Mixing groups, providers and key states                                   */
/* ------------------------------------------------------------------------- */

static void mix_section(void) {
    BCRYPT_ALG_HANDLE alg = NULL, ec = NULL;
    BCRYPT_KEY_HANDLE a512 = NULL, b1024 = NULL, bg = NULL, ek = NULL, gen = NULL, gen2 = NULL;
    BCRYPT_SECRET_HANDLE s = NULL;
    unsigned char *b = g_buf[0];
    ULONG n;
    NTSTATUS st;
    BCryptOpenAlgorithmProvider(&alg, L"DH", NULL, 0);
    BCryptOpenAlgorithmProvider(&ec, L"ECDH_P256", NULL, 0);
    n = dhblob(b, M_DH_PRIV, 64, kG512_P, kG512_G, kG512_A_Y, kG512_A_X);
    import_dh(alg, W_DH_PRIV, b, n, &a512, 0);
    n = dhblob(b, M_DH_PUB, 128, kG1024_P, kG1024_G, kG1024_B_Y, NULL);
    import_dh(alg, W_DH_PUB, b, n, &b1024, 0);
    /* same p, different g (g = 2: y = 2 is valid there) */
    n = dhblob(b, M_DH_PUB, 64, kG512_P, kG512_G, kG512_B_Y, NULL);
    memset(b + 8 + 64, 0, 64);
    b[8 + 127] = 2;
    st = import_dh(alg, W_DH_PUB, b, n, &bg, 0);
    line("mix.imp.g2", st, 0, NULL, 0);
    BCryptGenerateKeyPair(ec, &ek, 256, 0);
    BCryptFinalizeKeyPair(ek, 0);
    st = BCryptSecretAgreement(a512, b1024, &s, 0);
    line("mix.agree.512x1024", st, 0, NULL, 0);
    if (!st) BCryptDestroySecret(s);
    s = NULL;
    st = BCryptSecretAgreement(a512, bg, &s, 0);
    line("mix.agree.diffg", st, 0, NULL, 0);
    if (!st) {
        kdf("mix.diffg.raw", s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 64, 0, 0);
        BCryptDestroySecret(s);
    }
    s = NULL;
    st = BCryptSecretAgreement(bg, a512, &s, 0);
    line("mix.agree.pubaspriv_diffg", st, 0, NULL, 0);
    if (!st) BCryptDestroySecret(s);
    {
        BCRYPT_KEY_HANDLE dp = NULL, ag = NULL, bp = NULL;
        BCRYPT_SECRET_HANDLE s3 = NULL;
        n = dhblob(b, M_DH_PUB, 64, kG512_P, kG512_G, kG512_B_Y, NULL);
        b[8 + 63] ^= 0x02;
        st = import_dh(alg, W_DH_PUB, b, n, &dp, 0);
        line("mix.imp.diffp", st, 0, NULL, 0);
        st = BCryptSecretAgreement(a512, dp, &s3, 0);
        line("mix.agree.diffp", st, 0, NULL, 0);
        if (!st) {
            kdf("mix.diffp.raw", s3, BCRYPT_KDF_RAW_SECRET, NULL, 0, 64, 0, 0);
            BCryptDestroySecret(s3);
        }
        n = dhblob(b, M_DH_PRIV, 64, kG512_P, kG512_G, kG512_A_Y, kG512_A_X);
        memset(b + 8 + 64, 0, 64);
        b[8 + 127] = 2;
        st = import_dh(alg, W_DH_PRIV, b, n, &ag, 0);
        line("mix.imp.privg2", st, 0, NULL, 0);
        n = dhblob(b, M_DH_PUB, 64, kG512_P, kG512_G, kG512_B_Y, NULL);
        import_dh(alg, W_DH_PUB, b, n, &bp, 0);
        s3 = NULL;
        st = BCryptSecretAgreement(ag, bp, &s3, 0);
        line("mix.agree.privg2", st, 0, NULL, 0);
        if (!st) {
            kdf("mix.privg2.raw", s3, BCRYPT_KDF_RAW_SECRET, NULL, 0, 64, 0, 0);
            BCryptDestroySecret(s3);
        }
        s3 = NULL;
        st = BCryptSecretAgreement(ag, bg, &s3, 0);
        line("mix.agree.bothg2", st, 0, NULL, 0);
        if (!st) {
            kdf("mix.bothg2.raw", s3, BCRYPT_KDF_RAW_SECRET, NULL, 0, 64, 0, 0);
            BCryptDestroySecret(s3);
        }
        /* peer y outside [2, p-2] after NO_KEY_VALIDATION-free import is
           impossible; y = p-2 is the extreme accepted value */
        n = dhblob(b, M_DH_PUB, 64, kG512_P, kG512_G, kG512_P, NULL);
        b[8 + 3 * 64 - 1] -= 2;
        BCryptDestroyKey(bp);
        bp = NULL;
        import_dh(alg, W_DH_PUB, b, n, &bp, 0);
        s3 = NULL;
        st = BCryptSecretAgreement(a512, bp, &s3, 0);
        line("mix.agree.ypm2", st, 0, NULL, 0);
        if (!st) {
            kdf("mix.ypm2.raw", s3, BCRYPT_KDF_RAW_SECRET, NULL, 0, 64, 0, 0);
            BCryptDestroySecret(s3);
        }
        BCryptDestroyKey(dp);
        BCryptDestroyKey(ag);
        BCryptDestroyKey(bp);
    }
    s = NULL;
    st = BCryptSecretAgreement(a512, ek, &s, 0);
    line("mix.agree.dh_ecdh", st, 0, NULL, 0);
    if (!st) BCryptDestroySecret(s);
    s = NULL;
    st = BCryptSecretAgreement(ek, a512, &s, 0);
    line("mix.agree.ecdh_dh", st, 0, NULL, 0);
    if (!st) BCryptDestroySecret(s);
    /* Two generated keys with default 2048-bit groups agree. */
    BCryptGenerateKeyPair(alg, &gen, 2048, 0);
    BCryptFinalizeKeyPair(gen, 0);
    BCryptGenerateKeyPair(alg, &gen2, 2048, 0);
    BCryptFinalizeKeyPair(gen2, 0);
    s = NULL;
    st = BCryptSecretAgreement(gen, gen2, &s, 0);
    line("mix.agree.gen2048", st, 0, NULL, 0);
    kdf("mix.gen2048.raw.size", s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 0, 1, 0);
    {
        BCryptBuffer bb[] = {B(KDF_ALGORITHMID, algid, 7), B(KDF_PARTYUINFO, partyu, 5),
                             B(KDF_PARTYVINFO, partyv, 3)};
        kdf("mix.gen2048.concat.size", s, BCRYPT_KDF_SP80056A_CONCAT, bb, 3, 0, 1, 0);
    }
    if (s) BCryptDestroySecret(s);
    BCryptDestroyKey(gen2);
    gen2 = NULL;
    /* generated 2048 (ffdhe2048) with the fixed FF2048 key: same group */
    n = dhblob(b, M_DH_PUB, 256, kFF2048_P, kFF2048_G, kFF2048_B_Y, NULL);
    import_dh(alg, W_DH_PUB, b, n, &gen2, 0);
    s = NULL;
    st = BCryptSecretAgreement(gen, gen2, &s, 0);
    line("mix.agree.gen2048_ff2048", st, 0, NULL, 0);
    if (s) BCryptDestroySecret(s);
    /* default 3072 key vs a 3968 one (both ffdhe3072, different cbKey) */
    BCryptDestroyKey(gen);
    BCryptDestroyKey(gen2);
    gen = gen2 = NULL;
    BCryptGenerateKeyPair(alg, &gen, 3072, 0);
    BCryptFinalizeKeyPair(gen, 0);
    BCryptGenerateKeyPair(alg, &gen2, 3968, 0);
    BCryptFinalizeKeyPair(gen2, 0);
    s = NULL;
    st = BCryptSecretAgreement(gen, gen2, &s, 0);
    line("mix.agree.3072x3968", st, 0, NULL, 0);
    if (s) BCryptDestroySecret(s);
    s = NULL;
    st = BCryptSecretAgreement(gen2, gen2, &s, 0);
    line("mix.agree.3968self", st, 0, NULL, 0);
    if (!st) {
        kdf("mix.3968.raw.size", s, BCRYPT_KDF_RAW_SECRET, NULL, 0, 0, 1, 0);
        BCryptDestroySecret(s);
    }
    BCryptDestroyKey(gen);
    BCryptDestroyKey(gen2);
    /* destroyed handles */
    st = BCryptDestroyKey(a512);
    line("mix.destroy", st, 0, NULL, 0);
    st = BCryptDestroyKey(b1024);
    BCryptDestroyKey(bg);
    BCryptDestroyKey(ek);
    BCryptCloseAlgorithmProvider(alg, 0);
    BCryptCloseAlgorithmProvider(ec, 0);
}

/* Cases that may fault inside Windows bcrypt.dll; one per process:
 * bcrypt_dh_probe.exe crash <n>. The process exit code shows the fault. */
static int crash_case(int which) {
    BCRYPT_ALG_HANDLE h = NULL;
    BCRYPT_KEY_HANDLE k = NULL, k2 = NULL, pub = NULL;
    BCRYPT_SECRET_HANDLE s = NULL;
    unsigned char *b = g_buf[0];
    ULONG cb = 0, n;
    NTSTATUS st = 0;
    BCryptOpenAlgorithmProvider(&h, L"DH", NULL, 0);
    BCryptGenerateKeyPair(h, &k, 512, 0);
    BCryptGenerateKeyPair(h, &k2, 512, 0);
    BCryptFinalizeKeyPair(k2, 0);
    n = dhblob(b, M_DH_PUB, 64, kG512_P, kG512_G, kG512_A_Y, NULL);
    import_dh(h, W_DH_PUB, b, n, &pub, 0);
    switch (which) {
    case 0: st = BCryptSecretAgreement(k, k2, &s, 0); break;   /* unfinalized private */
    case 1: st = BCryptSecretAgreement(k2, k, &s, 0); break;   /* unfinalized public */
    case 2: st = BCryptExportKey(k, NULL, W_DH_PRIV, g_buf[1], 8192, &cb, 0); break;
    case 3: st = BCryptSecretAgreement(pub, k2, &s, 0); break; /* public-only as private */
    case 4: st = BCryptSecretAgreement(pub, pub, &s, 0); break;
    case 5: st = BCryptImportKeyPair(h, NULL, W_DH_PUB, NULL, b, n, 0); break;
    case 6: st = BCryptGenerateKeyPair(h, NULL, 512, 0); break;
    case 7: st = BCryptDestroyKey(k); break;                   /* destroy unfinalized */
    case 8: st = BCryptExportKey(k2, NULL, W_DH_PUB, g_buf[1], 8192, NULL, 0); break;
    case 9: st = BCryptSecretAgreement(k2, pub, NULL, 0); break;
    case 10: st = BCryptImportKeyPair(h, k2, W_DH_PUB, &k, b, n, 0); break;
    case 11: st = BCryptGenerateKeyPair(NULL, &k, 512, 0); break;
    case 12: st = BCryptFinalizeKeyPair(pub, 0); break;
    case 13: /* DHParameters after BCryptFinalizeKeyPair, then use the key */
    case 14:
    case 15:
    case 16: {
        unsigned char *pb = g_buf[2];
        ULONG np = dhparams(pb, kG512_BYTES, kG512_P, kG512_G);
        st = BCryptSetProperty(k2, W_DH_PARAMS, pb, np, 0);
        printf("crash%d.set %08lx\n", which, (unsigned long)st);
        if (which == 13) export_dh("crash13.pub", k2, W_DH_PUB, 8192, 0, 0);
        if (which == 14) export_dh("crash14.priv", k2, W_DH_PRIV, 8192, 0, 0);
        if (which == 15) st = BCryptSecretAgreement(k2, pub, &s, 0);
        if (which == 16) dh_params_prop("crash16.DHParameters", k2, 0);
        break;
    }
    case 17: /* DHParameters on an imported key */
    {
        unsigned char *pb = g_buf[2];
        ULONG np = dhparams(pb, kG512_BYTES, kG512_P, kG512_G);
        st = BCryptSetProperty(pub, W_DH_PARAMS, pb, np, 0);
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
    gen_section();
    default_section();
    import_errors();
    group_section(&kGroups[0], 1);
    group_section(&kGroups[1], 0);
    group_section(&kGroups[2], 0);
    leading_zero_section();
    mix_section();
    printf("done\n");
    return 0;
}
