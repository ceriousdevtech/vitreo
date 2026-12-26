/* bcrypt RSA contract probe: the RSA and RSA_SIGN providers and their
 * pseudo-handles, properties, BCryptGenerateKeyPair sizes, every RSA key
 * blob (BCRYPT_RSAPUBLIC/PRIVATE/FULLPRIVATE, LEGACY_RSAPUBLIC/PRIVATE,
 * PUBLICBLOB/PRIVATEBLOB) on import and export, blob validation,
 * BCryptSignHash / BCryptVerifySignature with PKCS #1 v1.5 and PSS padding,
 * BCryptEncrypt / BCryptDecrypt with PKCS #1 v1.5, OAEP and no padding.
 *
 * Every output line is "label status cbResult hexbytes" and deterministic:
 * blobs, PKCS #1 v1.5 signatures and unpadded results use FIXED key pairs
 * from bcrypt_rsa_vectors.h (inputs only); randomized outputs (generated
 * keys, PSS signatures, PKCS #1 / OAEP ciphertexts) print only statuses,
 * sizes and the result of decrypting / verifying them again. On failure the
 * first 4 output bytes show whether the buffer (pre-filled with 0xcc) was
 * written; cbResult starts as 0xdead (57005). Build:
 *   x86_64-w64-mingw32-gcc -O1 -o bcrypt_rsa_probe64.exe bcrypt_rsa_probe.c -lbcrypt
 *   i686-w64-mingw32-gcc   -O1 -o bcrypt_rsa_probe32.exe bcrypt_rsa_probe.c -lbcrypt
 * Expected: tests/oracle_data/bcrypt_rsa_probe{64,32}.expected and
 * bcrypt_rsa_probe.crash{64,32}.expected (`crash <n>`, one case per process).
 */
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <stdlib.h>
#include "bcrypt_rsa_vectors.h"

/* Windows SDK 10.0.26100.0 shared/bcrypt.h values. */
#define P_RSA_ALG ((BCRYPT_ALG_HANDLE)(ULONG_PTR)0xe1)
#define P_RSA_SIGN_ALG ((BCRYPT_ALG_HANDLE)(ULONG_PTR)0x311)
#define W_RSA_PUB L"RSAPUBLICBLOB"
#define W_RSA_PRIV L"RSAPRIVATEBLOB"
#define W_RSA_FULL L"RSAFULLPRIVATEBLOB"
#define W_LEGACY_PUB L"CAPIPUBLICBLOB"
#define W_LEGACY_PRIV L"CAPIPRIVATEBLOB"
#define W_PUBLIC L"PUBLICBLOB"
#define W_PRIVATE L"PRIVATEBLOB"
#define M_RSA_PUB 0x31415352u
#define M_RSA_PRIV 0x32415352u
#define M_RSA_FULL 0x33415352u
#define F_PAD_NONE 0x1u
#define F_PAD_PKCS1 0x2u
#define F_PAD_OAEP 0x4u
#define F_PAD_PSS 0x8u
#define F_PAD_OPT_OID 0x10u
#define F_NO_KEY_VALIDATION 0x8u

/* BCRYPT_PKCS1_PADDING_INFO, BCRYPT_PSS_PADDING_INFO, BCRYPT_OAEP_PADDING_INFO */
typedef struct { LPCWSTR pszAlgId; } Pkcs1Info;
typedef struct { LPCWSTR pszAlgId; ULONG cbSalt; } PssInfo;
typedef struct { LPCWSTR pszAlgId; PUCHAR pbLabel; ULONG cbLabel; } OaepInfo;

static unsigned char g_buf[6][20000];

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
    L"ObjectLength", L"KeyLengths", L"AlgorithmName", L"BlockLength", L"HashDigestLength",
    L"KeyLength", L"KeyStrength", L"ChainingMode", L"SignatureLength", L"PaddingSchemes",
    L"MessageBlockLength", L"BlockSizeList", L"EffectiveKeyLength", L"KeyObjectLength",
    L"ProviderHandle", L"PublicKeyLength", L"MultiObjectLength", L"ECCCurveName",
    L"DHParameters", L"HashOIDList", L"PrimitiveType", L"IsKeyedHash",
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

/* ------------------------------------------------------------------------- */
/* Keys and blobs                                                            */
/* ------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    ULONG bits;
    const unsigned char *e, *n, *p, *q;
    ULONG eb, nb, pb, qb;
} Key;

#define KEY(T) {#T, k##T##_BITS, k##T##_E, k##T##_N, k##T##_P, k##T##_Q, \
                sizeof(k##T##_E), sizeof(k##T##_N), sizeof(k##T##_P), sizeof(k##T##_Q)}

static const Key kKeys[] = {KEY(R512), KEY(R576), KEY(R1000), KEY(R1024), KEY(R1024E3), KEY(R640U), KEY(R2048)};
#define K512 (&kKeys[0])
#define K1000 (&kKeys[2])
#define K1024 (&kKeys[3])
#define K2048 (&kKeys[6])

static void put32(unsigned char *b, ULONG v) {
    b[0] = (unsigned char)v; b[1] = (unsigned char)(v >> 8);
    b[2] = (unsigned char)(v >> 16); b[3] = (unsigned char)(v >> 24);
}

/* BCRYPT_RSAKEY_BLOB + e, n (+ p, q when priv). */
static ULONG rsablob(unsigned char *b, ULONG magic, const Key *k, int priv) {
    ULONG at = 24;
    put32(b, magic);
    put32(b + 4, k->bits);
    put32(b + 8, k->eb);
    put32(b + 12, k->nb);
    put32(b + 16, priv ? k->pb : 0);
    put32(b + 20, priv ? k->qb : 0);
    memcpy(b + at, k->e, k->eb); at += k->eb;
    memcpy(b + at, k->n, k->nb); at += k->nb;
    if (priv) {
        memcpy(b + at, k->p, k->pb); at += k->pb;
        memcpy(b + at, k->q, k->qb); at += k->qb;
    }
    return at;
}

static NTSTATUS imp(BCRYPT_ALG_HANDLE h, LPCWSTR type, unsigned char *b, ULONG n, BCRYPT_KEY_HANDLE *k,
                    ULONG flags) {
    *k = NULL;
    return BCryptImportKeyPair(h, NULL, type, k, b, n, flags);
}

static void imp_line(const char *label, BCRYPT_ALG_HANDLE h, LPCWSTR type, unsigned char *b, ULONG n,
                     ULONG flags) {
    BCRYPT_KEY_HANDLE k = NULL;
    NTSTATUS st = imp(h, type, b, n, &k, flags);
    line(label, st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
}

/* Size query, then the blob; returns its size (0 on failure). */
static ULONG export_line(const char *label, BCRYPT_KEY_HANDLE k, LPCWSTR type, unsigned char *out, int print) {
    char l[128];
    ULONG cb = 0xdead;
    NTSTATUS st = BCryptExportKey(k, NULL, type, NULL, 0, &cb, 0);
    snprintf(l, sizeof(l), "%s.size", label);
    line(l, st, cb, NULL, 0);
    memset(out, 0xcc, 20000);
    cb = 0xdead;
    st = BCryptExportKey(k, NULL, type, out, 20000, &cb, 0);
    line(label, st, cb, out, st == 0 ? (print ? cb : 0) : 4);
    if (st == 0 && cb > 1) {
        ULONG cb2 = 0xdead;
        NTSTATUS s2 = BCryptExportKey(k, NULL, type, g_buf[5], cb - 1, &cb2, 0);
        snprintf(l, sizeof(l), "%s.short", label);
        line(l, s2, cb2, NULL, 0);
    }
    return st == 0 ? cb : 0;
}

static const wchar_t *kKeyProps[] = {
    L"AlgorithmName", L"KeyLength", L"KeyStrength", L"BlockLength", L"SignatureLength",
    L"PaddingSchemes", L"PublicKeyLength", L"ProviderHandle", L"ObjectLength", L"KeyLengths",
    L"ChainingMode", L"HashDigestLength",
};

static void key_props(const char *prefix, BCRYPT_KEY_HANDLE k) {
    unsigned i;
    char l[128], nm[64];
    for (i = 0; i < sizeof(kKeyProps) / sizeof(kKeyProps[0]); ++i) {
        snprintf(nm, sizeof(nm), "%ls", kKeyProps[i]);
        snprintf(l, sizeof(l), "%s.%s", prefix, nm);
        prop(l, k, kKeyProps[i]);
    }
}

static BCRYPT_KEY_HANDLE import_private(BCRYPT_ALG_HANDLE h, const Key *k) {
    BCRYPT_KEY_HANDLE key = NULL;
    ULONG n = rsablob(g_buf[0], M_RSA_PRIV, k, 1);
    if (imp(h, W_RSA_PRIV, g_buf[0], n, &key, 0)) return NULL;
    return key;
}

static BCRYPT_KEY_HANDLE import_public(BCRYPT_ALG_HANDLE h, const Key *k) {
    BCRYPT_KEY_HANDLE key = NULL;
    ULONG n = rsablob(g_buf[0], M_RSA_PUB, k, 0);
    if (imp(h, W_RSA_PUB, g_buf[0], n, &key, 0)) return NULL;
    return key;
}

/* ------------------------------------------------------------------------- */
/* Provider                                                                  */
/* ------------------------------------------------------------------------- */

static void open_section(void) {
    BCRYPT_ALG_HANDLE h = NULL, h2 = NULL, hs = NULL;
    BCRYPT_KEY_HANDLE k = NULL;
    BCRYPT_HASH_HANDLE hh = NULL;
    NTSTATUS st;
    unsigned char *pb = g_buf[0];
    ULONG kl = 1024;
    static const wchar_t *names[] = {L"rsa", L"Rsa", L"RSA_sign", L"rsa_sign", L"RSA ", L"RSASIGN"};
    unsigned i;
    char l[64];
    for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        h2 = NULL;
        st = BCryptOpenAlgorithmProvider(&h2, names[i], NULL, 0);
        snprintf(l, sizeof(l), "open.name%u", i);
        line(l, st, 0, NULL, 0);
        if (!st) BCryptCloseAlgorithmProvider(h2, 0);
    }
    h2 = NULL;
    st = BCryptOpenAlgorithmProvider(&h2, L"RSA", NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    line("open.hmac", st, 0, NULL, 0);
    if (!st) BCryptCloseAlgorithmProvider(h2, 0);
    h2 = NULL;
    st = BCryptOpenAlgorithmProvider(&h2, L"RSA_SIGN", NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    line("open.sign.hmac", st, 0, NULL, 0);
    if (!st) BCryptCloseAlgorithmProvider(h2, 0);
    h2 = NULL;
    st = BCryptOpenAlgorithmProvider(&h2, L"RSA", L"Microsoft Primitive Provider", 0);
    line("open.impl", st, 0, NULL, 0);
    if (!st) BCryptCloseAlgorithmProvider(h2, 0);
    h2 = NULL;
    st = BCryptOpenAlgorithmProvider(&h2, L"RSA", NULL, 1);
    line("open.flag1", st, 0, NULL, 0);
    if (!st) BCryptCloseAlgorithmProvider(h2, 0);
    h2 = NULL;
    st = BCryptOpenAlgorithmProvider(&h2, L"RSA", NULL, 2);
    line("open.flag2", st, 0, NULL, 0);
    if (!st) BCryptCloseAlgorithmProvider(h2, 0);
    st = BCryptOpenAlgorithmProvider(&h, L"RSA", NULL, 0);
    line("open", st, 0, NULL, 0);
    st = BCryptOpenAlgorithmProvider(&hs, L"RSA_SIGN", NULL, 0);
    line("open.sign", st, 0, NULL, 0);
    props("alg", h);
    props("sign", hs);
    props("pseudo", P_RSA_ALG);
    props("pseudo.sign", P_RSA_SIGN_ALG);
    st = BCryptSetProperty(h, L"KeyLength", (PUCHAR)&kl, 4, 0);
    line("alg.set.keylength", st, 0, NULL, 0);
    st = BCryptSetProperty(h, L"PaddingSchemes", (PUCHAR)&kl, 4, 0);
    line("alg.set.padding", st, 0, NULL, 0);
    st = BCryptSetProperty(P_RSA_ALG, L"KeyLength", (PUCHAR)&kl, 4, 0);
    line("pseudo.set.keylength", st, 0, NULL, 0);
    memset(pb, 0x11, 32);
    st = BCryptGenerateSymmetricKey(h, &k, NULL, 0, pb, 16, 0);
    line("alg.gensymmetric", st, 0, NULL, 0);
    k = NULL;
    st = BCryptImportKey(h, NULL, BCRYPT_KEY_DATA_BLOB, &k, NULL, 0, pb, 16, 0);
    line("alg.importkey", st, 0, NULL, 0);
    st = BCryptCreateHash(h, &hh, NULL, 0, NULL, 0, 0);
    line("alg.createhash", st, 0, NULL, 0);
    if (!st) BCryptDestroyHash(hh);
    st = BCryptGenerateKeyPair(P_RSA_ALG, &k, 512, 0);
    line("pseudo.gen", st, 0, NULL, 0);
    if (!st) {
        st = BCryptFinalizeKeyPair(k, 0);
        line("pseudo.final", st, 0, NULL, 0);
        key_props("pseudo.key", k);
        BCryptDestroyKey(k);
    }
    st = BCryptGenerateKeyPair(P_RSA_SIGN_ALG, &k, 512, 0);
    line("pseudo.sign.gen", st, 0, NULL, 0);
    if (!st) {
        st = BCryptFinalizeKeyPair(k, 0);
        line("pseudo.sign.final", st, 0, NULL, 0);
        key_props("pseudo.sign.key", k);
        BCryptDestroyKey(k);
    }
    st = BCryptCloseAlgorithmProvider(hs, 0);
    line("close.sign", st, 0, NULL, 0);
    st = BCryptCloseAlgorithmProvider(h, 0);
    line("close", st, 0, NULL, 0);
    st = BCryptCloseAlgorithmProvider(h, 0);
    line("close.again", st, 0, NULL, 0);
}

/* ------------------------------------------------------------------------- */
/* BCryptGenerateKeyPair / BCryptFinalizeKeyPair                             */
/* ------------------------------------------------------------------------- */

static int sign_verify_roundtrip(BCRYPT_KEY_HANDLE k, ULONG bytes, NTSTATUS *vst) {
    Pkcs1Info pi = {L"SHA256"};
    ULONG cb = 0;
    NTSTATUS st = BCryptSignHash(k, &pi, (PUCHAR)kSha256Msg, 32, g_buf[3], bytes, &cb, F_PAD_PKCS1);
    if (st) return (int)st;
    *vst = BCryptVerifySignature(k, &pi, (PUCHAR)kSha256Msg, 32, g_buf[3], cb, F_PAD_PKCS1);
    return 0;
}

static void gen_key(const char *tag, BCRYPT_ALG_HANDLE h, ULONG bits) {
    BCRYPT_KEY_HANDLE k = NULL;
    NTSTATUS st, vst = 0xdead;
    char l[96];
    ULONG cb, n;
    unsigned char *out = g_buf[1];
    st = BCryptGenerateKeyPair(h, &k, bits, 0);
    snprintf(l, sizeof(l), "%s.%lu.gen", tag, (unsigned long)bits);
    line(l, st, 0, NULL, 0);
    if (st) return;
    snprintf(l, sizeof(l), "%s.%lu.pre.KeyLength", tag, (unsigned long)bits);
    prop(l, k, L"KeyLength");
    snprintf(l, sizeof(l), "%s.%lu.pre.export", tag, (unsigned long)bits);
    cb = 0xdead;
    st = BCryptExportKey(k, NULL, W_RSA_PUB, out, 20000, &cb, 0);
    line(l, st, cb, NULL, 0);
    snprintf(l, sizeof(l), "%s.%lu.pre.sign", tag, (unsigned long)bits);
    {
        Pkcs1Info pi = {L"SHA256"};
        cb = 0xdead;
        st = BCryptSignHash(k, &pi, (PUCHAR)kSha256Msg, 32, out, 20000, &cb, F_PAD_PKCS1);
        line(l, st, cb, NULL, 0);
    }
    st = BCryptFinalizeKeyPair(k, 1);
    snprintf(l, sizeof(l), "%s.%lu.final.flag1", tag, (unsigned long)bits);
    line(l, st, 0, NULL, 0);
    st = BCryptFinalizeKeyPair(k, 0);
    snprintf(l, sizeof(l), "%s.%lu.final", tag, (unsigned long)bits);
    line(l, st, 0, NULL, 0);
    st = BCryptFinalizeKeyPair(k, 0);
    snprintf(l, sizeof(l), "%s.%lu.final.again", tag, (unsigned long)bits);
    line(l, st, 0, NULL, 0);
    snprintf(l, sizeof(l), "%s.%lu.key", tag, (unsigned long)bits);
    key_props(l, k);
    /* Blob sizes and header fields; the key material is random. */
    {
        static const wchar_t *types[] = {W_RSA_PUB, W_RSA_PRIV, W_RSA_FULL, W_LEGACY_PUB, W_LEGACY_PRIV,
                                         W_PUBLIC, W_PRIVATE, L"ECCPUBLICBLOB", L"DHPUBLICBLOB",
                                         L"KeyDataBlob", L"rsapublicblob", L"Bogus"};
        unsigned i;
        for (i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
            char nm[64];
            snprintf(nm, sizeof(nm), "%ls", types[i]);
            snprintf(l, sizeof(l), "%s.%lu.export.%s", tag, (unsigned long)bits, nm);
            cb = 0xdead;
            st = BCryptExportKey(k, NULL, types[i], NULL, 0, &cb, 0);
            line(l, st, cb, NULL, 0);
            if (!st && types[i][0] == L'R') {
                ULONG got = 0;
                st = BCryptExportKey(k, NULL, types[i], out, 20000, &got, 0);
                /* BCRYPT_RSAKEY_BLOB header and the public exponent */
                snprintf(l, sizeof(l), "%s.%lu.export.%s.head", tag, (unsigned long)bits, nm);
                line(l, st, got, out, st ? 0 : 24 + ((ULONG *)out)[2]);
                /* top bit of the modulus, low bit (odd) */
                n = ((ULONG *)out)[3];
                printf("%s.%lu.export.%s.modbits top=%u odd=%u\n", tag, (unsigned long)bits, nm,
                       (unsigned)(out[24 + ((ULONG *)out)[2]] >> 7),
                       (unsigned)(out[24 + ((ULONG *)out)[2] + n - 1] & 1));
            }
            if (!st && types[i][0] == L'C') {
                ULONG got = 0;
                st = BCryptExportKey(k, NULL, types[i], out, 20000, &got, 0);
                /* BLOBHEADER + RSAPUBKEY */
                snprintf(l, sizeof(l), "%s.%lu.export.%s.head", tag, (unsigned long)bits, nm);
                line(l, st, got, out, st ? 0 : 20);
            }
        }
    }
    st = sign_verify_roundtrip(k, bits / 8, &vst);
    snprintf(l, sizeof(l), "%s.%lu.roundtrip", tag, (unsigned long)bits);
    line(l, st, vst, NULL, 0);
    {
        ULONG kl = bits;
        st = BCryptSetProperty(k, L"KeyLength", (PUCHAR)&kl, 4, 0);
        snprintf(l, sizeof(l), "%s.%lu.set.keylength", tag, (unsigned long)bits);
        line(l, st, 0, NULL, 0);
    }
    st = BCryptDestroyKey(k);
    snprintf(l, sizeof(l), "%s.%lu.destroy", tag, (unsigned long)bits);
    line(l, st, 0, NULL, 0);
}

static void gen_section(void) {
    BCRYPT_ALG_HANDLE h = NULL, hs = NULL;
    BCRYPT_KEY_HANDLE k = NULL;
    NTSTATUS st;
    char l[96];
    unsigned i;
    static const ULONG lens[] = {0, 64, 256, 384, 448, 504, 511, 512, 513, 520, 568, 576, 1000, 1024,
                                 1032, 2048, 4096, 8192, 16320, 16384, 16385, 16448, 32768, 0xFFFFFFFFu};
    BCryptOpenAlgorithmProvider(&h, L"RSA", NULL, 0);
    BCryptOpenAlgorithmProvider(&hs, L"RSA_SIGN", NULL, 0);
    for (i = 0; i < sizeof(lens) / sizeof(lens[0]); ++i) {
        k = NULL;
        st = BCryptGenerateKeyPair(h, &k, lens[i], 0);
        snprintf(l, sizeof(l), "gen.%lu", (unsigned long)lens[i]);
        line(l, st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
        k = NULL;
        st = BCryptGenerateKeyPair(hs, &k, lens[i], 0);
        snprintf(l, sizeof(l), "gen.sign.%lu", (unsigned long)lens[i]);
        line(l, st, 0, NULL, 0);
        if (!st) BCryptDestroyKey(k);
    }
    k = NULL;
    st = BCryptGenerateKeyPair(h, &k, 512, 1);
    line("gen.flag1", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    k = NULL;
    st = BCryptGenerateKeyPair(h, &k, 512, F_NO_KEY_VALIDATION);
    line("gen.flag8", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    gen_key("g", h, 512);
    gen_key("g", h, 576);
    gen_key("g", h, 1024);
    gen_key("g", h, 2048);
    gen_key("gs", hs, 1024);
    BCryptCloseAlgorithmProvider(hs, 0);
    BCryptCloseAlgorithmProvider(h, 0);
}

/* ------------------------------------------------------------------------- */
/* Import / export of fixed keys                                             */
/* ------------------------------------------------------------------------- */

static void fixed_key_section(BCRYPT_ALG_HANDLE h, const Key *key, const char *tag) {
    BCRYPT_KEY_HANDLE k = NULL, pub = NULL, k2 = NULL;
    NTSTATUS st;
    char l[128];
    ULONG n;
    static const wchar_t *types[] = {W_RSA_PUB, W_RSA_PRIV, W_RSA_FULL, W_LEGACY_PUB, W_LEGACY_PRIV,
                                     W_PUBLIC, W_PRIVATE};
    unsigned i;
    n = rsablob(g_buf[0], M_RSA_PRIV, key, 1);
    st = imp(h, W_RSA_PRIV, g_buf[0], n, &k, 0);
    snprintf(l, sizeof(l), "%s.%s.imp.priv", tag, key->name);
    line(l, st, 0, NULL, 0);
    n = rsablob(g_buf[0], M_RSA_PUB, key, 0);
    st = imp(h, W_RSA_PUB, g_buf[0], n, &pub, 0);
    snprintf(l, sizeof(l), "%s.%s.imp.pub", tag, key->name);
    line(l, st, 0, NULL, 0);
    if (k) {
        snprintf(l, sizeof(l), "%s.%s.priv", tag, key->name);
        key_props(l, k);
        for (i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
            char nm[64];
            ULONG got;
            snprintf(nm, sizeof(nm), "%ls", types[i]);
            snprintf(l, sizeof(l), "%s.%s.priv.export.%s", tag, key->name, nm);
            got = export_line(l, k, types[i], g_buf[1], 1);
            if (got) {
                /* The exported blob imports again as the same type. */
                memcpy(g_buf[2], g_buf[1], got);
                k2 = NULL;
                st = imp(h, types[i], g_buf[2], got, &k2, 0);
                snprintf(l, sizeof(l), "%s.%s.priv.reimport.%s", tag, key->name, nm);
                line(l, st, 0, NULL, 0);
                if (!st) {
                    ULONG cb = 0xdead;
                    st = BCryptExportKey(k2, NULL, W_RSA_FULL, g_buf[3], 20000, &cb, 0);
                    snprintf(l, sizeof(l), "%s.%s.priv.reimport.%s.full", tag, key->name, nm);
                    line(l, st, cb, g_buf[3], st ? 0 : cb);
                    BCryptDestroyKey(k2);
                }
            }
        }
    }
    if (pub) {
        snprintf(l, sizeof(l), "%s.%s.pub", tag, key->name);
        key_props(l, pub);
        for (i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
            char nm[64];
            snprintf(nm, sizeof(nm), "%ls", types[i]);
            snprintf(l, sizeof(l), "%s.%s.pub.export.%s", tag, key->name, nm);
            export_line(l, pub, types[i], g_buf[1], 1);
        }
        BCryptDestroyKey(pub);
    }
    if (k) BCryptDestroyKey(k);
}

/* ------------------------------------------------------------------------- */
/* Blob validation                                                           */
/* ------------------------------------------------------------------------- */

static void import_errors(BCRYPT_ALG_HANDLE h) {
    const Key *key = K1024;
    unsigned char *b = g_buf[0];
    ULONG n, full_n, lpub_n, lpriv_n;
    BCRYPT_KEY_HANDLE k = NULL, other = NULL;
    NTSTATUS st;
    unsigned char full[2000], lpub[400], lpriv[1200];
    char l[96];
    unsigned i;

    /* Public blob mutations */
#define PUB() (n = rsablob(b, M_RSA_PUB, key, 0))
    PUB(); imp_line("ie.pub.ok", h, W_RSA_PUB, b, n, 0);
    PUB(); imp_line("ie.pub.nokeyval", h, W_RSA_PUB, b, n, F_NO_KEY_VALIDATION);
    PUB(); imp_line("ie.pub.flag1", h, W_RSA_PUB, b, n, 1);
    PUB(); imp_line("ie.pub.flag2", h, W_RSA_PUB, b, n, 2);
    PUB(); imp_line("ie.pub.flag10", h, W_RSA_PUB, b, n, 0x10);
    PUB(); put32(b, M_RSA_PRIV); imp_line("ie.pub.magic.priv", h, W_RSA_PUB, b, n, 0);
    PUB(); put32(b, M_RSA_FULL); imp_line("ie.pub.magic.full", h, W_RSA_PUB, b, n, 0);
    PUB(); put32(b, 0x31534345u); imp_line("ie.pub.magic.ecc", h, W_RSA_PUB, b, n, 0);
    PUB(); put32(b, 0); imp_line("ie.pub.magic.zero", h, W_RSA_PUB, b, n, 0);
    PUB(); imp_line("ie.pub.as.priv", h, W_RSA_PRIV, b, n, 0);
    PUB(); imp_line("ie.pub.as.full", h, W_RSA_FULL, b, n, 0);
    PUB(); imp_line("ie.pub.as.public", h, W_PUBLIC, b, n, 0);
    PUB(); imp_line("ie.pub.as.private", h, W_PRIVATE, b, n, 0);
    PUB(); imp_line("ie.pub.as.lower", h, L"rsapublicblob", b, n, 0);
    PUB(); imp_line("ie.pub.as.ecc", h, L"ECCPUBLICBLOB", b, n, 0);
    PUB(); imp_line("ie.pub.as.legacy", h, W_LEGACY_PUB, b, n, 0);
    PUB(); imp_line("ie.pub.as.bogus", h, L"Bogus", b, n, 0);
    PUB(); put32(b + 4, 1023); imp_line("ie.pub.bits.1023", h, W_RSA_PUB, b, n, 0);
    PUB(); put32(b + 4, 1025); imp_line("ie.pub.bits.1025", h, W_RSA_PUB, b, n, 0);
    PUB(); put32(b + 4, 1016); imp_line("ie.pub.bits.1016", h, W_RSA_PUB, b, n, 0);
    PUB(); put32(b + 4, 1088); imp_line("ie.pub.bits.1088", h, W_RSA_PUB, b, n, 0);
    PUB(); put32(b + 4, 2048); imp_line("ie.pub.bits.2048", h, W_RSA_PUB, b, n, 0);
    PUB(); put32(b + 4, 0); imp_line("ie.pub.bits.0", h, W_RSA_PUB, b, n, 0);
    PUB(); put32(b + 4, 512); imp_line("ie.pub.bits.512", h, W_RSA_PUB, b, n, 0);
    PUB(); put32(b + 16, 64); imp_line("ie.pub.cbprime1", h, W_RSA_PUB, b, n, 0);
    PUB(); put32(b + 20, 64); imp_line("ie.pub.cbprime2", h, W_RSA_PUB, b, n, 0);
    PUB(); imp_line("ie.pub.trunc.hdr", h, W_RSA_PUB, b, 24, 0);
    PUB(); imp_line("ie.pub.trunc.23", h, W_RSA_PUB, b, 23, 0);
    PUB(); imp_line("ie.pub.trunc.0", h, W_RSA_PUB, b, 0, 0);
    PUB(); imp_line("ie.pub.trunc.1", h, W_RSA_PUB, b, n - 1, 0);
    PUB(); imp_line("ie.pub.extra.1", h, W_RSA_PUB, b, n + 1, 0);
    PUB(); imp_line("ie.pub.extra.64", h, W_RSA_PUB, b, n + 64, 0);
    k = NULL;
    PUB(); st = BCryptImportKeyPair(h, NULL, NULL, &k, b, n, 0);
    line("ie.pub.nulltype", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    other = import_public(h, key);
    k = NULL;
    PUB(); st = BCryptImportKeyPair(h, other, W_RSA_PUB, &k, b, n, 0);
    line("ie.pub.importkey", st, 0, NULL, 0);
    if (!st) BCryptDestroyKey(k);
    if (other) BCryptDestroyKey(other);
    /* exponent */
    {
        /* cbPublicExp with leading zeros, and too long */
        static const unsigned char e8[8] = {0, 0, 0, 0, 0, 1, 0, 1};
        static const unsigned char e9[9] = {0, 0, 0, 0, 0, 0, 1, 0, 1};
        static const unsigned char e1[1] = {1}, e2[1] = {2}, e0[1] = {0}, e3[1] = {3};
        static const unsigned char e_big[8] = {0x80, 0, 0, 0, 0, 0, 0, 1};
        static const unsigned char e_n4[4] = {0, 1, 0, 1};
        static const unsigned char e_even[3] = {1, 0, 0};
        struct { const char *name; const unsigned char *e; ULONG eb; } es[] = {
            {"e8", e8, 8}, {"e9", e9, 9}, {"e1", e1, 1}, {"e2", e2, 1}, {"e0", e0, 1}, {"e3", e3, 1},
            {"ebig", e_big, 8}, {"e4lead", e_n4, 4}, {"eeven", e_even, 3},
        };
        for (i = 0; i < sizeof(es) / sizeof(es[0]); ++i) {
            Key kk = *key;
            kk.e = es[i].e;
            kk.eb = es[i].eb;
            n = rsablob(b, M_RSA_PUB, &kk, 0);
            snprintf(l, sizeof(l), "ie.pub.%s", es[i].name);
            st = imp(h, W_RSA_PUB, b, n, &k, 0);
            line(l, st, 0, NULL, 0);
            if (!st) {
                snprintf(l, sizeof(l), "ie.pub.%s.export", es[i].name);
                export_line(l, k, W_RSA_PUB, g_buf[1], 1);
                BCryptDestroyKey(k);
            }
            n = rsablob(b, M_RSA_PRIV, &kk, 1);
            snprintf(l, sizeof(l), "ie.priv.%s", es[i].name);
            imp_line(l, h, W_RSA_PRIV, b, n, 0);
        }
        {
            Key kk = *key;
            kk.eb = 0;
            n = rsablob(b, M_RSA_PUB, &kk, 0);
            imp_line("ie.pub.e.empty", h, W_RSA_PUB, b, n, 0);
        }
    }
    /* modulus */
    {
        unsigned char nn[300];
        Key kk = *key;
        memcpy(nn, key->n, key->nb);
        nn[key->nb - 1] &= 0xfe;  /* even */
        kk.n = nn;
        n = rsablob(b, M_RSA_PUB, &kk, 0);
        imp_line("ie.pub.n.even", h, W_RSA_PUB, b, n, 0);
        imp_line("ie.pub.n.even.nokeyval", h, W_RSA_PUB, b, n, F_NO_KEY_VALIDATION);
        /* leading zero byte, BitLength 1024 / 1032 */
        nn[0] = 0;
        memcpy(nn + 1, key->n, key->nb);
        kk.n = nn;
        kk.nb = key->nb + 1;
        n = rsablob(b, M_RSA_PUB, &kk, 0);
        imp_line("ie.pub.n.lead0", h, W_RSA_PUB, b, n, 0);
        put32(b + 4, 1032);
        st = imp(h, W_RSA_PUB, b, n, &k, 0);
        line("ie.pub.n.lead0.bits1032", st, 0, NULL, 0);
        if (!st) {
            export_line("ie.pub.n.lead0.bits1032.export", k, W_RSA_PUB, g_buf[1], 1);
            prop("ie.pub.n.lead0.bits1032.KeyLength", k, L"KeyLength");
            BCryptDestroyKey(k);
        }
        /* top byte cleared: value has fewer bits than BitLength */
        memcpy(nn, key->n, key->nb);
        nn[0] = 0;
        kk.n = nn;
        kk.nb = key->nb;
        n = rsablob(b, M_RSA_PUB, &kk, 0);
        st = imp(h, W_RSA_PUB, b, n, &k, 0);
        line("ie.pub.n.top0", st, 0, NULL, 0);
        if (!st) {
            prop("ie.pub.n.top0.KeyLength", k, L"KeyLength");
            BCryptDestroyKey(k);
        }
        put32(b + 4, 1016);
        imp_line("ie.pub.n.top0.bits1016", h, W_RSA_PUB, b, n, 0);
        memset(nn, 0, key->nb);
        n = rsablob(b, M_RSA_PUB, &kk, 0);
        imp_line("ie.pub.n.zero", h, W_RSA_PUB, b, n, 0);
        kk.nb = 0;
        n = rsablob(b, M_RSA_PUB, &kk, 0);
        put32(b + 4, 0);
        imp_line("ie.pub.n.empty", h, W_RSA_PUB, b, n, 0);
        /* tiny moduli */
        {
            static const unsigned char n64[8] = {0xc5, 0x3a, 0x1b, 0x2d, 0x9e, 0x4f, 0x61, 0x77};
            static const unsigned char n48[48] = {0xc5};
            kk = *key;
            kk.n = n64;
            kk.nb = 8;
            kk.bits = 64;
            n = rsablob(b, M_RSA_PUB, &kk, 0);
            imp_line("ie.pub.n.64bit", h, W_RSA_PUB, b, n, 0);
            kk.n = n48;
            kk.nb = 48;
            kk.bits = 384;
            memcpy(nn, n48, 48);
            nn[47] = 1;
            kk.n = nn;
            n = rsablob(b, M_RSA_PUB, &kk, 0);
            imp_line("ie.pub.n.384bit", h, W_RSA_PUB, b, n, 0);
        }
    }
    /* Private blob mutations */
#define PRIV() (n = rsablob(b, M_RSA_PRIV, key, 1))
    PRIV(); imp_line("ie.priv.ok", h, W_RSA_PRIV, b, n, 0);
    PRIV(); imp_line("ie.priv.nokeyval", h, W_RSA_PRIV, b, n, F_NO_KEY_VALIDATION);
    PRIV(); imp_line("ie.priv.as.pub", h, W_RSA_PUB, b, n, 0);
    PRIV(); imp_line("ie.priv.as.private", h, W_PRIVATE, b, n, 0);
    PRIV(); imp_line("ie.priv.as.public", h, W_PUBLIC, b, n, 0);
    PRIV(); imp_line("ie.priv.as.full", h, W_RSA_FULL, b, n, 0);
    PRIV(); put32(b, M_RSA_PUB); imp_line("ie.priv.magic.pub", h, W_RSA_PRIV, b, n, 0);
    PRIV(); put32(b, M_RSA_PUB); imp_line("ie.priv.magic.pub.as.private", h, W_PRIVATE, b, n, 0);
    PRIV(); put32(b, M_RSA_FULL); imp_line("ie.priv.magic.full", h, W_RSA_PRIV, b, n, 0);
    PRIV(); imp_line("ie.priv.trunc.1", h, W_RSA_PRIV, b, n - 1, 0);
    PRIV(); imp_line("ie.priv.extra.1", h, W_RSA_PRIV, b, n + 1, 0);
    PRIV(); put32(b + 16, 0); imp_line("ie.priv.cbprime1.0", h, W_RSA_PRIV, b, n, 0);
    PRIV(); put32(b + 20, 0); imp_line("ie.priv.cbprime2.0", h, W_RSA_PRIV, b, n, 0);
    PRIV(); put32(b + 16, 63); imp_line("ie.priv.cbprime1.63", h, W_RSA_PRIV, b, n, 0);
    PRIV(); put32(b + 16, 65); imp_line("ie.priv.cbprime1.65", h, W_RSA_PRIV, b, n, 0);
    PRIV(); put32(b + 4, 1088); imp_line("ie.priv.bits.1088", h, W_RSA_PRIV, b, n, 0);
    PRIV(); put32(b + 4, 1016); imp_line("ie.priv.bits.1016", h, W_RSA_PRIV, b, n, 0);
    PRIV(); b[24 + key->eb + key->nb] ^= 0x01;  /* p flipped: p*q != n */
    imp_line("ie.priv.badp", h, W_RSA_PRIV, b, n, 0);
    imp_line("ie.priv.badp.nokeyval", h, W_RSA_PRIV, b, n, F_NO_KEY_VALIDATION);
    PRIV(); b[24 + key->eb + 5] ^= 0x01;  /* n flipped */
    imp_line("ie.priv.badn", h, W_RSA_PRIV, b, n, 0);
    imp_line("ie.priv.badn.nokeyval", h, W_RSA_PRIV, b, n, F_NO_KEY_VALIDATION);
    {
        /* p and q swapped (p < q) */
        Key kk = *key;
        kk.p = key->q; kk.pb = key->qb;
        kk.q = key->p; kk.qb = key->pb;
        n = rsablob(b, M_RSA_PRIV, &kk, 1);
        st = imp(h, W_RSA_PRIV, b, n, &k, 0);
        line("ie.priv.swap", st, 0, NULL, 0);
        if (!st) {
            export_line("ie.priv.swap.full", k, W_RSA_FULL, g_buf[1], 1);
            export_line("ie.priv.swap.legacy", k, W_LEGACY_PRIV, g_buf[1], 1);
            BCryptDestroyKey(k);
        }
        /* primes with a leading zero byte */
        {
            unsigned char p2[200], q2[200];
            p2[0] = 0; memcpy(p2 + 1, key->p, key->pb);
            q2[0] = 0; memcpy(q2 + 1, key->q, key->qb);
            kk = *key;
            kk.p = p2; kk.pb = key->pb + 1;
            kk.q = q2; kk.qb = key->qb + 1;
            n = rsablob(b, M_RSA_PRIV, &kk, 1);
            st = imp(h, W_RSA_PRIV, b, n, &k, 0);
            line("ie.priv.lead0", st, 0, NULL, 0);
            if (!st) {
                export_line("ie.priv.lead0.priv", k, W_RSA_PRIV, g_buf[1], 1);
                BCryptDestroyKey(k);
            }
        }
    }
    /* Full private blob: export, then mutate */
    k = import_private(h, key);
    full_n = 0;
    lpub_n = lpriv_n = 0;
    if (k) {
        ULONG cb = 0;
        if (!BCryptExportKey(k, NULL, W_RSA_FULL, full, sizeof(full), &cb, 0)) full_n = cb;
        if (!BCryptExportKey(k, NULL, W_LEGACY_PUB, lpub, sizeof(lpub), &cb, 0)) lpub_n = cb;
        if (!BCryptExportKey(k, NULL, W_LEGACY_PRIV, lpriv, sizeof(lpriv), &cb, 0)) lpriv_n = cb;
        BCryptDestroyKey(k);
    }
    if (full_n) {
        const ULONG eb = key->eb, nb = key->nb, pb = key->pb, qb = key->qb;
        const ULONG off_p = 24 + eb + nb, off_dp = off_p + pb + qb, off_dq = off_dp + pb;
        const ULONG off_c = off_dq + qb, off_d = off_c + pb;
        struct { const char *name; ULONG at; } muts[] = {
            {"d", off_d + nb - 1}, {"dp", off_dp + pb - 1}, {"dq", off_dq + qb - 1}, {"coef", off_c + pb - 1},
            {"p", off_p + pb - 1}, {"n", 24 + eb + 3},
        };
        memcpy(b, full, full_n);
        imp_line("ie.full.ok", h, W_RSA_FULL, b, full_n, 0);
        imp_line("ie.full.as.priv", h, W_RSA_PRIV, b, full_n, 0);
        imp_line("ie.full.as.private", h, W_PRIVATE, b, full_n, 0);
        imp_line("ie.full.trunc.1", h, W_RSA_FULL, b, full_n - 1, 0);
        imp_line("ie.full.trunc.d", h, W_RSA_FULL, b, off_d, 0);
        imp_line("ie.full.extra.1", h, W_RSA_FULL, b, full_n + 1, 0);
        put32(b, M_RSA_PRIV);
        imp_line("ie.full.magic.priv", h, W_RSA_FULL, b, full_n, 0);
        imp_line("ie.full.magic.priv.trunc", h, W_RSA_PRIV, b, off_dp, 0);
        for (i = 0; i < sizeof(muts) / sizeof(muts[0]); ++i) {
            BCRYPT_KEY_HANDLE kk = NULL;
            Pkcs1Info pi = {L"SHA256"};
            ULONG flags;
            for (flags = 0; flags <= F_NO_KEY_VALIDATION; flags += F_NO_KEY_VALIDATION) {
                memcpy(b, full, full_n);
                b[muts[i].at] ^= 0x02;
                st = imp(h, W_RSA_FULL, b, full_n, &kk, flags);
                snprintf(l, sizeof(l), "ie.full.bad%s%s", muts[i].name, flags ? ".nokeyval" : "");
                line(l, st, 0, NULL, 0);
                if (!st) {
                    ULONG cb = 0xdead;
                    st = BCryptSignHash(kk, &pi, (PUCHAR)kSha256Msg, 32, g_buf[1], 20000, &cb, F_PAD_PKCS1);
                    snprintf(l, sizeof(l), "ie.full.bad%s%s.sign", muts[i].name, flags ? ".nokeyval" : "");
                    line(l, st, cb, g_buf[1], st ? 0 : cb);
                    cb = 0xdead;
                    st = BCryptExportKey(kk, NULL, W_RSA_FULL, g_buf[1], 20000, &cb, 0);
                    snprintf(l, sizeof(l), "ie.full.bad%s%s.export", muts[i].name, flags ? ".nokeyval" : "");
                    line(l, st, cb, g_buf[1], st ? 0 : cb);
                    BCryptDestroyKey(kk);
                }
            }
        }
    }
    if (lpub_n) {
        static const struct { const char *name; ULONG at; unsigned char v; } muts[] = {
            {"btype", 0, 0x07}, {"bversion1", 1, 1}, {"bversion3", 1, 3}, {"reserved", 2, 1},
            {"algsign", 5, 0x24}, {"algbogus", 5, 0x66}, {"alg0", 4, 0}, {"magic", 8, 0x00},
            {"bits", 12, 0x08},
        };
        line("ie.lpub.src", 0, lpub_n, lpub, 20);
        imp_line("ie.lpub.ok", h, W_LEGACY_PUB, lpub, lpub_n, 0);
        imp_line("ie.lpub.trunc.1", h, W_LEGACY_PUB, lpub, lpub_n - 1, 0);
        imp_line("ie.lpub.trunc.20", h, W_LEGACY_PUB, lpub, 20, 0);
        imp_line("ie.lpub.extra.1", h, W_LEGACY_PUB, lpub, lpub_n + 1, 0);
        imp_line("ie.lpub.as.priv", h, W_LEGACY_PRIV, lpub, lpub_n, 0);
        imp_line("ie.lpub.as.rsapub", h, W_RSA_PUB, lpub, lpub_n, 0);
        for (i = 0; i < sizeof(muts) / sizeof(muts[0]); ++i) {
            memcpy(b, lpub, lpub_n);
            b[muts[i].at] = muts[i].v;
            snprintf(l, sizeof(l), "ie.lpub.%s", muts[i].name);
            imp_line(l, h, W_LEGACY_PUB, b, lpub_n, 0);
        }
        /* pubexp 0, 1, 3 */
        {
            static const ULONG exps[] = {0, 1, 2, 3, 0x10001, 0xFFFFFFFF};
            for (i = 0; i < sizeof(exps) / sizeof(exps[0]); ++i) {
                memcpy(b, lpub, lpub_n);
                put32(b + 16, exps[i]);
                snprintf(l, sizeof(l), "ie.lpub.exp.%lx", (unsigned long)exps[i]);
                st = imp(h, W_LEGACY_PUB, b, lpub_n, &k, 0);
                line(l, st, 0, NULL, 0);
                if (!st) {
                    snprintf(l, sizeof(l), "ie.lpub.exp.%lx.export", (unsigned long)exps[i]);
                    export_line(l, k, W_RSA_PUB, g_buf[1], 1);
                    BCryptDestroyKey(k);
                }
            }
        }
    }
    if (lpriv_n) {
        static const struct { const char *name; ULONG at; unsigned char v; } muts[] = {
            {"btype", 0, 0x06}, {"bversion1", 1, 1}, {"algsign", 5, 0x24}, {"algbogus", 5, 0x66},
            {"magic", 8, 0x31}, {"bits", 12, 0x08}, {"d", 0, 0}, {"p", 0, 0}, {"coef", 0, 0},
        };
        const ULONG nb = key->nb, hb = key->nb / 2;
        line("ie.lpriv.src", 0, lpriv_n, lpriv, 20);
        imp_line("ie.lpriv.ok", h, W_LEGACY_PRIV, lpriv, lpriv_n, 0);
        imp_line("ie.lpriv.trunc.1", h, W_LEGACY_PRIV, lpriv, lpriv_n - 1, 0);
        imp_line("ie.lpriv.trunc.pub", h, W_LEGACY_PRIV, lpriv, 20 + nb, 0);
        imp_line("ie.lpriv.extra.1", h, W_LEGACY_PRIV, lpriv, lpriv_n + 1, 0);
        imp_line("ie.lpriv.as.pub", h, W_LEGACY_PUB, lpriv, lpriv_n, 0);
        for (i = 0; i < sizeof(muts) / sizeof(muts[0]); ++i) {
            BCRYPT_KEY_HANDLE kk = NULL;
            memcpy(b, lpriv, lpriv_n);
            if (!strcmp(muts[i].name, "d")) b[20 + nb + 5 * hb] ^= 2;          /* little-endian low byte of d */
            else if (!strcmp(muts[i].name, "p")) b[20 + nb] ^= 2;
            else if (!strcmp(muts[i].name, "coef")) b[20 + nb + 4 * hb] ^= 2;
            else b[muts[i].at] = muts[i].v;
            snprintf(l, sizeof(l), "ie.lpriv.%s", muts[i].name);
            st = imp(h, W_LEGACY_PRIV, b, lpriv_n, &kk, 0);
            line(l, st, 0, NULL, 0);
            if (!st) {
                ULONG cb = 0xdead;
                snprintf(l, sizeof(l), "ie.lpriv.%s.export", muts[i].name);
                st = BCryptExportKey(kk, NULL, W_RSA_FULL, g_buf[1], 20000, &cb, 0);
                line(l, st, cb, g_buf[1], st ? 0 : cb);
                BCryptDestroyKey(kk);
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* BCryptSignHash / BCryptVerifySignature                                    */
/* ------------------------------------------------------------------------- */

static NTSTATUS sign_line(const char *label, BCRYPT_KEY_HANDLE k, void *pad, const unsigned char *in, ULONG cbin,
                          ULONG cbout, int nullout, ULONG flags, int print, ULONG *cbres) {
    ULONG cb = 0xdead;
    NTSTATUS st;
    unsigned char *out = g_buf[3];
    memset(out, 0xcc, 1024);
    st = BCryptSignHash(k, pad, (PUCHAR)in, cbin, nullout ? NULL : out, cbout, &cb, flags);
    line(label, st, cb, nullout ? NULL : out, nullout ? 0 : (st == 0 ? (print ? cb : 0) : 4));
    if (cbres) *cbres = cb;
    return st;
}

static const struct { const char *name; const wchar_t *alg; const unsigned char *hash; ULONG cb; } kHashes[] = {
    {"null", NULL, kSha256Msg, 32}, {"MD2", L"MD2", kMd5Msg, 16}, {"MD4", L"MD4", kMd5Msg, 16},
    {"MD5", L"MD5", kMd5Msg, 16}, {"SHA1", L"SHA1", kSha1Msg, 20}, {"SHA256", L"SHA256", kSha256Msg, 32},
    {"SHA384", L"SHA384", kSha384Msg, 48}, {"SHA512", L"SHA512", kSha512Msg, 64},
    {"SHA3-256", L"SHA3-256", kSha256Msg, 32}, {"SHA3-384", L"SHA3-384", kSha384Msg, 48},
    {"SHA3-512", L"SHA3-512", kSha512Msg, 64}, {"sha256", L"sha256", kSha256Msg, 32},
    {"AES", L"AES", kSha256Msg, 32}, {"Bogus", L"Bogus", kSha256Msg, 32}, {"empty", L"", kSha256Msg, 32},
    {"RSA", L"RSA", kSha256Msg, 32},
};

static void pkcs1_sign_section(const char *tag, BCRYPT_KEY_HANDLE k, BCRYPT_KEY_HANDLE pub, ULONG bytes) {
    char l[128];
    unsigned i;
    NTSTATUS st;
    ULONG cb;
    unsigned char sig[600];
    for (i = 0; i < sizeof(kHashes) / sizeof(kHashes[0]); ++i) {
        Pkcs1Info pi = {kHashes[i].alg};
        snprintf(l, sizeof(l), "%s.pkcs1.%s", tag, kHashes[i].name);
        st = sign_line(l, k, &pi, kHashes[i].hash, kHashes[i].cb, bytes, 0, F_PAD_PKCS1, 1, &cb);
        if (!st) {
            memcpy(sig, g_buf[3], cb);
            st = BCryptVerifySignature(pub ? pub : k, &pi, (PUCHAR)kHashes[i].hash, kHashes[i].cb, sig, cb,
                                       F_PAD_PKCS1);
            snprintf(l, sizeof(l), "%s.pkcs1.%s.verify", tag, kHashes[i].name);
            line(l, st, 0, NULL, 0);
            st = BCryptVerifySignature(pub ? pub : k, &pi, (PUCHAR)kHashes[i].hash, kHashes[i].cb, sig, cb,
                                       F_PAD_PKCS1 | F_PAD_OPT_OID);
            snprintf(l, sizeof(l), "%s.pkcs1.%s.verify.optoid", tag, kHashes[i].name);
            line(l, st, 0, NULL, 0);
        }
        /* hash one byte short / long */
        snprintf(l, sizeof(l), "%s.pkcs1.%s.short", tag, kHashes[i].name);
        sign_line(l, k, &pi, kHashes[i].hash, kHashes[i].cb - 1, bytes, 0, F_PAD_PKCS1, 0, NULL);
        snprintf(l, sizeof(l), "%s.pkcs1.%s.long", tag, kHashes[i].name);
        {
            unsigned char longer[128];
            memset(longer, 0x77, sizeof(longer));
            memcpy(longer, kSha512Msg, 64);
            sign_line(l, k, &pi, longer, kHashes[i].cb + 1, bytes, 0, F_PAD_PKCS1, 0, NULL);
        }
    }
}

static void sign_section(BCRYPT_ALG_HANDLE h, BCRYPT_ALG_HANDLE hs) {
    BCRYPT_KEY_HANDLE k = import_private(h, K1024), pub = import_public(h, K1024);
    BCRYPT_KEY_HANDLE k512 = import_private(h, K512), k2048 = import_private(h, K2048);
    BCRYPT_KEY_HANDLE k1000 = import_private(h, K1000), ks = import_private(hs, K1024);
    Pkcs1Info p256 = {L"SHA256"}, pnull = {NULL};
    PssInfo pss;
    unsigned char sig[600], big[300];
    char l[128];
    ULONG cb, i;
    NTSTATUS st;
    if (!k || !pub || !k512 || !k2048 || !k1000 || !ks) {
        printf("sign.setup failed\n");
        return;
    }
    pkcs1_sign_section("s1024", k, pub, 128);
    pkcs1_sign_section("s512", k512, NULL, 64);
    pkcs1_sign_section("s1000", k1000, NULL, 125);
    pkcs1_sign_section("s2048", k2048, NULL, 256);
    pkcs1_sign_section("ssign", ks, NULL, 128);
    /* NULL pszAlgId: any length up to k - 11 */
    memset(big, 0x5a, sizeof(big));
    sign_line("s.null.0", k, &pnull, big, 0, 128, 0, F_PAD_PKCS1, 1, NULL);
    sign_line("s.null.1", k, &pnull, big, 1, 128, 0, F_PAD_PKCS1, 1, NULL);
    sign_line("s.null.117", k, &pnull, big, 117, 128, 0, F_PAD_PKCS1, 1, NULL);
    sign_line("s.null.118", k, &pnull, big, 118, 128, 0, F_PAD_PKCS1, 1, NULL);
    sign_line("s.null.128", k, &pnull, big, 128, 128, 0, F_PAD_PKCS1, 1, NULL);
    sign_line("s.null.nullin.0", k, &pnull, NULL, 0, 128, 0, F_PAD_PKCS1, 1, NULL);
    sign_line("s.sha256.nullin", k, &p256, NULL, 32, 128, 0, F_PAD_PKCS1, 0, NULL);
    /* buffer rules */
    sign_line("s.size", k, &p256, kSha256Msg, 32, 0, 1, F_PAD_PKCS1, 0, NULL);
    sign_line("s.size.cb5", k, &p256, kSha256Msg, 32, 5, 1, F_PAD_PKCS1, 0, NULL);
    sign_line("s.short", k, &p256, kSha256Msg, 32, 127, 0, F_PAD_PKCS1, 0, NULL);
    sign_line("s.long", k, &p256, kSha256Msg, 32, 200, 0, F_PAD_PKCS1, 0, NULL);
    sign_line("s.zero", k, &p256, kSha256Msg, 32, 0, 0, F_PAD_PKCS1, 0, NULL);
    sign_line("s.size.bad", k, &p256, kSha256Msg, 20, 0, 1, F_PAD_PKCS1, 0, NULL);
    /* flags / padding info */
    sign_line("s.flags0", k, NULL, kSha256Msg, 32, 128, 0, 0, 1, NULL);
    sign_line("s.flags0.size", k, NULL, kSha256Msg, 32, 0, 1, 0, 0, NULL);
    sign_line("s.flags0.pad", k, &p256, kSha256Msg, 32, 128, 0, 0, 0, NULL);
    sign_line("s.pkcs1.nopad", k, NULL, kSha256Msg, 32, 128, 0, F_PAD_PKCS1, 0, NULL);
    sign_line("s.pkcs1.nopad.size", k, NULL, kSha256Msg, 32, 0, 1, F_PAD_PKCS1, 0, NULL);
    sign_line("s.none", k, NULL, kSha256Msg, 32, 128, 0, F_PAD_NONE, 0, NULL);
    sign_line("s.none.pad", k, &p256, kSha256Msg, 32, 128, 0, F_PAD_NONE, 0, NULL);
    memset(big, 0, sizeof(big));
    big[127] = 7;
    sign_line("s.none.128", k, NULL, big, 128, 128, 0, F_PAD_NONE, 0, NULL);
    sign_line("s.oaep", k, &p256, kSha256Msg, 32, 128, 0, F_PAD_OAEP, 0, NULL);
    sign_line("s.pkcs1pss", k, &p256, kSha256Msg, 32, 128, 0, F_PAD_PKCS1 | F_PAD_PSS, 0, NULL);
    sign_line("s.pkcs1.optoid", k, &p256, kSha256Msg, 32, 128, 0, F_PAD_PKCS1 | F_PAD_OPT_OID, 0, NULL);
    sign_line("s.flag40", k, &p256, kSha256Msg, 32, 128, 0, F_PAD_PKCS1 | 0x40, 0, NULL);
    sign_line("s.flag100", k, &p256, kSha256Msg, 32, 128, 0, F_PAD_PKCS1 | 0x100, 0, NULL);
    sign_line("s.pub", pub, &p256, kSha256Msg, 32, 128, 0, F_PAD_PKCS1, 0, NULL);
    sign_line("s.pub.size", pub, &p256, kSha256Msg, 32, 0, 1, F_PAD_PKCS1, 0, NULL);
    /* PSS: salts, hash algorithms; signatures are random, so verify them */
    {
        static const ULONG salts[] = {0, 1, 10, 20, 32, 62, 63, 94, 95, 96, 128, 0xFFFFFFFFu};
        static const struct { const char *name; const wchar_t *alg; const unsigned char *hash; ULONG cb; } hs2[] = {
            {"SHA1", L"SHA1", kSha1Msg, 20}, {"SHA256", L"SHA256", kSha256Msg, 32},
            {"SHA512", L"SHA512", kSha512Msg, 64}, {"MD5", L"MD5", kMd5Msg, 16}, {"null", NULL, kSha256Msg, 32},
            {"Bogus", L"Bogus", kSha256Msg, 32}, {"SHA3-256", L"SHA3-256", kSha256Msg, 32},
        };
        unsigned j;
        for (j = 0; j < sizeof(hs2) / sizeof(hs2[0]); ++j) {
            for (i = 0; i < sizeof(salts) / sizeof(salts[0]); ++i) {
                pss.pszAlgId = hs2[j].alg;
                pss.cbSalt = salts[i];
                snprintf(l, sizeof(l), "pss.%s.%lu", hs2[j].name, (unsigned long)salts[i]);
                st = sign_line(l, k, &pss, hs2[j].hash, hs2[j].cb, 128, 0, F_PAD_PSS, 0, &cb);
                if (!st) {
                    memcpy(sig, g_buf[3], cb);
                    st = BCryptVerifySignature(pub, &pss, (PUCHAR)hs2[j].hash, hs2[j].cb, sig, cb, F_PAD_PSS);
                    snprintf(l, sizeof(l), "pss.%s.%lu.verify", hs2[j].name, (unsigned long)salts[i]);
                    line(l, st, 0, NULL, 0);
                    pss.cbSalt = salts[i] + 1;
                    st = BCryptVerifySignature(pub, &pss, (PUCHAR)hs2[j].hash, hs2[j].cb, sig, cb, F_PAD_PSS);
                    snprintf(l, sizeof(l), "pss.%s.%lu.verify.salt+1", hs2[j].name, (unsigned long)salts[i]);
                    line(l, st, 0, NULL, 0);
                    pss.cbSalt = 0;
                    st = BCryptVerifySignature(pub, &pss, (PUCHAR)hs2[j].hash, hs2[j].cb, sig, cb, F_PAD_PSS);
                    snprintf(l, sizeof(l), "pss.%s.%lu.verify.salt0", hs2[j].name, (unsigned long)salts[i]);
                    line(l, st, 0, NULL, 0);
                }
            }
            pss.pszAlgId = hs2[j].alg;
            pss.cbSalt = 20;
            snprintf(l, sizeof(l), "pss.%s.short", hs2[j].name);
            sign_line(l, k, &pss, hs2[j].hash, hs2[j].cb - 1, 128, 0, F_PAD_PSS, 0, NULL);
        }
        pss.pszAlgId = L"SHA256";
        pss.cbSalt = 32;
        sign_line("pss.size", k, &pss, kSha256Msg, 32, 0, 1, F_PAD_PSS, 0, NULL);
        sign_line("pss.short", k, &pss, kSha256Msg, 32, 127, 0, F_PAD_PSS, 0, NULL);
        sign_line("pss.nopad", k, NULL, kSha256Msg, 32, 128, 0, F_PAD_PSS, 0, NULL);
        sign_line("pss.512", k512, &pss, kSha256Msg, 32, 64, 0, F_PAD_PSS, 0, NULL);
        pss.cbSalt = 30;
        sign_line("pss.512.30", k512, &pss, kSha256Msg, 32, 64, 0, F_PAD_PSS, 0, NULL);
        pss.cbSalt = 29;
        st = sign_line("pss.1000.29", k1000, &pss, kSha256Msg, 32, 125, 0, F_PAD_PSS, 0, &cb);
        pss.cbSalt = 90;
        st = sign_line("pss.1000.90", k1000, &pss, kSha256Msg, 32, 125, 0, F_PAD_PSS, 0, &cb);
        pss.cbSalt = 91;
        st = sign_line("pss.1000.91", k1000, &pss, kSha256Msg, 32, 125, 0, F_PAD_PSS, 0, &cb);
        pss.cbSalt = 20;
        sign_line("pss.pub", pub, &pss, kSha256Msg, 32, 128, 0, F_PAD_PSS, 0, NULL);
    }
    /* Verification of fixed PSS signatures (bcrypt_rsa_vectors.h) */
    {
        BCRYPT_KEY_HANDLE p1000 = import_public(h, K1000);
        static const struct { const char *name; const wchar_t *alg; const unsigned char *hash; ULONG cbh;
                              const unsigned char *sig; ULONG salt; } kv[] = {
            {"256.32", L"SHA256", kSha256Msg, 32, kSigPssSha256S32, 32},
            {"256.10", L"SHA256", kSha256Msg, 32, kSigPssSha256S10, 10},
            {"1.0", L"SHA1", kSha1Msg, 20, kSigPssSha1S0, 0},
            {"512.62", L"SHA512", kSha512Msg, 64, kSigPssSha512S62, 62},
        };
        for (i = 0; i < sizeof(kv) / sizeof(kv[0]); ++i) {
            static const int deltas[] = {0, 1, -1};
            unsigned d;
            for (d = 0; d < 3; ++d) {
                if (deltas[d] < 0 && kv[i].salt == 0) continue;
                pss.pszAlgId = kv[i].alg;
                pss.cbSalt = kv[i].salt + deltas[d];
                memcpy(sig, kv[i].sig, 128);
                st = BCryptVerifySignature(pub, &pss, (PUCHAR)kv[i].hash, kv[i].cbh, sig, 128, F_PAD_PSS);
                snprintf(l, sizeof(l), "vpss.%s.%d", kv[i].name, deltas[d]);
                line(l, st, 0, NULL, 0);
            }
            pss.cbSalt = kv[i].salt;
            memcpy(sig, kv[i].sig, 128);
            sig[127] ^= 1;
            st = BCryptVerifySignature(pub, &pss, (PUCHAR)kv[i].hash, kv[i].cbh, sig, 128, F_PAD_PSS);
            snprintf(l, sizeof(l), "vpss.%s.flip", kv[i].name);
            line(l, st, 0, NULL, 0);
            memcpy(sig, kv[i].sig, 128);
            st = BCryptVerifySignature(pub, &pss, (PUCHAR)kv[i].hash, kv[i].cbh, sig, 128, F_PAD_PKCS1);
            snprintf(l, sizeof(l), "vpss.%s.aspkcs1", kv[i].name);
            line(l, st, 0, NULL, 0);
            st = BCryptVerifySignature(pub, NULL, (PUCHAR)kv[i].hash, kv[i].cbh, sig, 128, F_PAD_PSS);
            snprintf(l, sizeof(l), "vpss.%s.nopad", kv[i].name);
            line(l, st, 0, NULL, 0);
        }
        pss.pszAlgId = NULL;
        pss.cbSalt = 32;
        st = BCryptVerifySignature(pub, &pss, (PUCHAR)kSha256Msg, 32, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PSS);
        line("vpss.256.32.nullalg", st, 0, NULL, 0);
        pss.pszAlgId = L"SHA256";
        st = BCryptVerifySignature(pub, &pss, (PUCHAR)kSha256Msg, 31, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PSS);
        line("vpss.256.32.hash31", st, 0, NULL, 0);
        st = BCryptVerifySignature(pub, &pss, (PUCHAR)kSha256Msg, 32, (PUCHAR)kSigPssSha256S32, 127, F_PAD_PSS);
        line("vpss.256.32.sig127", st, 0, NULL, 0);
        pss.cbSalt = 20;
        if (p1000) {
            st = BCryptVerifySignature(p1000, &pss, (PUCHAR)kSha256Msg, 32, (PUCHAR)kSigPssSha256S20R1000, 125,
                                       F_PAD_PSS);
            line("vpss.1000.20", st, 0, NULL, 0);
            BCryptDestroyKey(p1000);
        }
    }
    /* PKCS #1 verification rules */
    {
        Pkcs1Info p1 = {L"SHA1"}, p512 = {L"SHA512"}, pmd5 = {L"MD5"}, pbogus = {L"Bogus"};
        PssInfo pss_huge = {L"SHA256", 0xFFFFFFFFu};
        ULONG c256 = 0, cnull = 0;
        unsigned char s256[128], snull[128];
        BCryptSignHash(k, &p256, (PUCHAR)kSha256Msg, 32, s256, 128, &c256, F_PAD_PKCS1);
        BCryptSignHash(k, &pnull, (PUCHAR)kSha256Msg, 32, snull, 128, &cnull, F_PAD_PKCS1);
#define V(label, key, pad, hash, cbh, s, cbs, fl) \
    line(label, BCryptVerifySignature(key, pad, (PUCHAR)(hash), cbh, (PUCHAR)(s), cbs, fl), 0, NULL, 0)
        V("v.ok", pub, &p256, kSha256Msg, 32, s256, 128, F_PAD_PKCS1);
        V("v.priv", k, &p256, kSha256Msg, 32, s256, 128, F_PAD_PKCS1);
        V("v.nulloid.on.oid", pub, &pnull, kSha256Msg, 32, s256, 128, F_PAD_PKCS1);
        V("v.oid.on.nulloid", pub, &p256, kSha256Msg, 32, snull, 128, F_PAD_PKCS1);
        V("v.nulloid.ok", pub, &pnull, kSha256Msg, 32, snull, 128, F_PAD_PKCS1);
        V("v.optoid.on.nulloid", pub, &p256, kSha256Msg, 32, snull, 128, F_PAD_PKCS1 | F_PAD_OPT_OID);
        V("v.optoid.on.oid", pub, &p256, kSha256Msg, 32, s256, 128, F_PAD_PKCS1 | F_PAD_OPT_OID);
        V("v.optoid.alone", pub, &p256, kSha256Msg, 32, s256, 128, F_PAD_OPT_OID);
        V("v.optoid.null.on.oid", pub, &pnull, kSha256Msg, 32, s256, 128, F_PAD_PKCS1 | F_PAD_OPT_OID);
        V("v.wrongalg.sha1", pub, &p1, kSha256Msg, 20, s256, 128, F_PAD_PKCS1);
        V("v.wrongalg.sha1.len32", pub, &p1, kSha256Msg, 32, s256, 128, F_PAD_PKCS1);
        V("v.wrongalg.sha512", pub, &p512, kSha256Msg, 32, s256, 128, F_PAD_PKCS1);
        V("v.wrongalg.md5", pub, &pmd5, kSha256Msg, 16, s256, 128, F_PAD_PKCS1);
        V("v.hash31", pub, &p256, kSha256Msg, 31, s256, 128, F_PAD_PKCS1);
        V("v.hash33", pub, &p256, kSha512Msg, 33, s256, 128, F_PAD_PKCS1);
        V("v.hash0", pub, &p256, kSha256Msg, 0, s256, 128, F_PAD_PKCS1);
        V("v.nullhash", pub, &p256, NULL, 32, s256, 128, F_PAD_PKCS1);
        V("v.nullhash.0", pub, &pnull, NULL, 0, snull, 128, F_PAD_PKCS1);
        V("v.sig127", pub, &p256, kSha256Msg, 32, s256, 127, F_PAD_PKCS1);
        V("v.sig129", pub, &p256, kSha256Msg, 32, s256, 129, F_PAD_PKCS1);
        V("v.sig0", pub, &p256, kSha256Msg, 32, s256, 0, F_PAD_PKCS1);
        V("v.nullsig", pub, &p256, kSha256Msg, 32, NULL, 128, F_PAD_PKCS1);
        V("v.flags0", pub, NULL, kSha256Msg, 32, s256, 128, 0);
        V("v.flags0.pad", pub, &p256, kSha256Msg, 32, s256, 128, 0);
        V("v.nopad", pub, NULL, kSha256Msg, 32, s256, 128, F_PAD_PKCS1);
        V("v.none", pub, NULL, kSha256Msg, 32, s256, 128, F_PAD_NONE);
        V("v.oaep", pub, &p256, kSha256Msg, 32, s256, 128, F_PAD_OAEP);
        V("v.pss", pub, &pss_huge, kSha256Msg, 32, s256, 128, F_PAD_PSS);
        V("v.pkcs1pss", pub, &p256, kSha256Msg, 32, s256, 128, F_PAD_PKCS1 | F_PAD_PSS);
        V("v.flag40", pub, &p256, kSha256Msg, 32, s256, 128, F_PAD_PKCS1 | 0x40);
        V("v.bogusalg", pub, &pbogus, kSha256Msg, 32, s256, 128, F_PAD_PKCS1);
        memcpy(sig, s256, 128);
        sig[127] ^= 1;
        V("v.flip.last", pub, &p256, kSha256Msg, 32, sig, 128, F_PAD_PKCS1);
        memcpy(sig, s256, 128);
        sig[0] ^= 0x80;
        V("v.flip.first", pub, &p256, kSha256Msg, 32, sig, 128, F_PAD_PKCS1);
        memcpy(big, kSha256Msg, 32);
        big[31] ^= 1;
        V("v.flip.hash", pub, &p256, big, 32, s256, 128, F_PAD_PKCS1);
        memset(sig, 0, 128);
        V("v.zero", pub, &p256, kSha256Msg, 32, sig, 128, F_PAD_PKCS1);
        memcpy(sig, K1024->n, 128);
        V("v.n", pub, &p256, kSha256Msg, 32, sig, 128, F_PAD_PKCS1);
        memset(sig, 0xff, 128);
        V("v.ff", pub, &p256, kSha256Msg, 32, sig, 128, F_PAD_PKCS1);
        sig[0] = 0;
        memcpy(sig + 1, s256, 128);
        V("v.sig129.lead0", pub, &p256, kSha256Msg, 32, sig, 129, F_PAD_PKCS1);
        V("v.sig127.trunc0", pub, &p256, kSha256Msg, 32, s256 + 1, 127, F_PAD_PKCS1);
        V("v.signkey", ks, &p256, kSha256Msg, 32, s256, 128, F_PAD_PKCS1);
#undef V
    }
    BCryptDestroyKey(k);
    BCryptDestroyKey(pub);
    BCryptDestroyKey(k512);
    BCryptDestroyKey(k2048);
    BCryptDestroyKey(k1000);
    BCryptDestroyKey(ks);
    (void)p256;
}

/* ------------------------------------------------------------------------- */
/* BCryptEncrypt / BCryptDecrypt                                             */
/* ------------------------------------------------------------------------- */

static NTSTATUS enc_line(const char *label, int enc, BCRYPT_KEY_HANDLE k, const unsigned char *in, ULONG cbin,
                         void *pad, PUCHAR iv, ULONG cbiv, ULONG cbout, int nullout, ULONG flags, int print,
                         unsigned char *keep, ULONG *cbkeep) {
    ULONG cb = 0xdead;
    NTSTATUS st;
    unsigned char *out = g_buf[4];
    memcpy(g_buf[5], in ? in : (const unsigned char *)"", in ? cbin : 0);
    memset(out, 0xcc, 1024);
    if (enc)
        st = BCryptEncrypt(k, in ? g_buf[5] : NULL, cbin, pad, iv, cbiv, nullout ? NULL : out, cbout, &cb, flags);
    else
        st = BCryptDecrypt(k, in ? g_buf[5] : NULL, cbin, pad, iv, cbiv, nullout ? NULL : out, cbout, &cb, flags);
    line(label, st, cb, nullout ? NULL : out, nullout ? 0 : (st == 0 ? (print ? cb : 0) : 4));
    if (keep && st == 0 && !nullout) {
        memcpy(keep, out, cb);
        *cbkeep = cb;
    }
    return st;
}

static void enc_section(BCRYPT_ALG_HANDLE h, BCRYPT_ALG_HANDLE hs) {
    BCRYPT_KEY_HANDLE k = import_private(h, K1024), pub = import_public(h, K1024);
    BCRYPT_KEY_HANDLE k2048 = import_private(h, K2048), ks = import_private(hs, K1024);
    BCRYPT_KEY_HANDLE k1000 = import_private(h, K1000);
    unsigned char ct[600], big[300], iv[16];
    ULONG cbct = 0;
    char l[128];
    unsigned i;
    NTSTATUS st;
    OaepInfo oa;
    if (!k || !pub || !k2048 || !ks || !k1000) {
        printf("enc.setup failed\n");
        return;
    }
    memset(big, 0x41, sizeof(big));
    memset(iv, 0, sizeof(iv));
    /* PKCS #1 v1.5 */
    enc_line("e.pkcs1.size", 1, pub, kMsg, 16, NULL, NULL, 0, 0, 1, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("e.pkcs1.size.nullin", 1, pub, NULL, 16, NULL, NULL, 0, 0, 1, F_PAD_PKCS1, 0, NULL, NULL);
    st = enc_line("e.pkcs1", 1, pub, kMsg, 16, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, ct, &cbct);
    if (!st) enc_line("e.pkcs1.dec", 0, k, ct, cbct, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 1, NULL, NULL);
    st = enc_line("e.pkcs1.priv", 1, k, kMsg, 16, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, ct, &cbct);
    if (!st) enc_line("e.pkcs1.priv.dec", 0, k, ct, cbct, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 1, NULL, NULL);
    st = enc_line("e.pkcs1.117", 1, pub, big, 117, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, ct, &cbct);
    if (!st) enc_line("e.pkcs1.117.dec", 0, k, ct, cbct, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 1, NULL, NULL);
    enc_line("e.pkcs1.118", 1, pub, big, 118, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("e.pkcs1.118.size", 1, pub, big, 118, NULL, NULL, 0, 0, 1, F_PAD_PKCS1, 0, NULL, NULL);
    st = enc_line("e.pkcs1.0", 1, pub, big, 0, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, ct, &cbct);
    if (!st) enc_line("e.pkcs1.0.dec", 0, k, ct, cbct, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 1, NULL, NULL);
    enc_line("e.pkcs1.nullin.0", 1, pub, NULL, 0, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("e.pkcs1.out127", 1, pub, kMsg, 16, NULL, NULL, 0, 127, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("e.pkcs1.out129", 1, pub, kMsg, 16, NULL, NULL, 0, 129, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("e.pkcs1.pad", 1, pub, kMsg, 16, &oa, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("e.pkcs1.iv", 1, pub, kMsg, 16, NULL, iv, 16, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("e.pkcs1.cbiv", 1, pub, kMsg, 16, NULL, NULL, 16, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("e.flags0", 1, pub, kMsg, 16, NULL, NULL, 0, 128, 0, 0, 0, NULL, NULL);
    enc_line("e.flags0.size", 1, pub, kMsg, 16, NULL, NULL, 0, 0, 1, 0, 0, NULL, NULL);
    enc_line("e.pkcs1oaep", 1, pub, kMsg, 16, NULL, NULL, 0, 128, 0, F_PAD_PKCS1 | F_PAD_OAEP, 0, NULL, NULL);
    enc_line("e.pss", 1, pub, kMsg, 16, NULL, NULL, 0, 128, 0, F_PAD_PSS, 0, NULL, NULL);
    enc_line("e.flag20", 1, pub, kMsg, 16, NULL, NULL, 0, 128, 0, F_PAD_PKCS1 | 0x20, 0, NULL, NULL);
    enc_line("e.flag100", 1, pub, kMsg, 16, NULL, NULL, 0, 128, 0, F_PAD_PKCS1 | 0x100, 0, NULL, NULL);
    enc_line("e.signkey", 1, ks, kMsg, 16, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    /* PKCS #1 v1.5 decryption of fixed ciphertexts */
    enc_line("d.pkcs1", 0, k, kCtPkcs1, 128, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 1, NULL, NULL);
    enc_line("d.pkcs1.size", 0, k, kCtPkcs1, 128, NULL, NULL, 0, 0, 1, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("d.pkcs1.out15", 0, k, kCtPkcs1, 128, NULL, NULL, 0, 15, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("d.pkcs1.out16", 0, k, kCtPkcs1, 128, NULL, NULL, 0, 16, 0, F_PAD_PKCS1, 1, NULL, NULL);
    enc_line("d.pkcs1.out0", 0, k, kCtPkcs1, 128, NULL, NULL, 0, 0, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("d.pkcs1.empty", 0, k, kCtPkcs1Empty, 128, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 1, NULL, NULL);
    enc_line("d.pkcs1.empty.size", 0, k, kCtPkcs1Empty, 128, NULL, NULL, 0, 0, 1, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("d.pkcs1.in127", 0, k, kCtPkcs1, 127, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    memcpy(g_buf[2], kCtPkcs1, 128);
    g_buf[2][128] = 0x5a;
    enc_line("d.pkcs1.in129", 0, k, g_buf[2], 129, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("d.pkcs1.in0", 0, k, kCtPkcs1, 0, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("d.pkcs1.pub", 0, pub, kCtPkcs1, 128, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("d.pkcs1.pub.size", 0, pub, kCtPkcs1, 128, NULL, NULL, 0, 0, 1, F_PAD_PKCS1, 0, NULL, NULL);
    oa.pszAlgId = L"SHA1";
    oa.pbLabel = NULL;
    oa.cbLabel = 0;
    enc_line("d.pkcs1.asoaep", 0, k, kCtPkcs1, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP,
             0, NULL, NULL);
    enc_line("d.pkcs1.iv", 0, k, kCtPkcs1, 128, NULL, iv, 16, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("d.pkcs1.pad", 0, k, kCtPkcs1, 128, &oa, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("d.flags0", 0, k, kCtPkcs1, 128, NULL, NULL, 0, 128, 0, 0, 0, NULL, NULL);
    memcpy(ct, kCtPkcs1, 128);
    ct[127] ^= 1;
    enc_line("d.pkcs1.flip", 0, k, ct, 128, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    memcpy(ct, K1024->n, 128);
    enc_line("d.pkcs1.n", 0, k, ct, 128, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    memset(ct, 0xff, 128);
    enc_line("d.pkcs1.ff", 0, k, ct, 128, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    memset(ct, 0, 128);
    enc_line("d.pkcs1.zero", 0, k, ct, 128, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    ct[0] = 0;
    memcpy(ct + 1, kCtPkcs1, 128);
    enc_line("d.pkcs1.in129.lead0", 0, k, ct, 129, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    /* OAEP */
    {
        static const struct { const char *name; const wchar_t *alg; } algs[] = {
            {"SHA1", L"SHA1"}, {"SHA256", L"SHA256"}, {"SHA384", L"SHA384"}, {"SHA512", L"SHA512"},
            {"MD5", L"MD5"}, {"MD2", L"MD2"}, {"MD4", L"MD4"}, {"null", NULL}, {"Bogus", L"Bogus"},
            {"SHA3-256", L"SHA3-256"}, {"sha1", L"sha1"},
        };
        for (i = 0; i < sizeof(algs) / sizeof(algs[0]); ++i) {
            ULONG hl = 0, max;
            unsigned lab;
            for (lab = 0; lab < 2; ++lab) {
                oa.pszAlgId = algs[i].alg;
                oa.pbLabel = lab ? (PUCHAR)kLabel : NULL;
                oa.cbLabel = lab ? sizeof(kLabel) : 0;
                snprintf(l, sizeof(l), "e.oaep.%s%s", algs[i].name, lab ? ".label" : "");
                st = enc_line(l, 1, pub, kMsg, 16, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, ct, &cbct);
                if (!st) {
                    snprintf(l, sizeof(l), "e.oaep.%s%s.dec", algs[i].name, lab ? ".label" : "");
                    enc_line(l, 0, k, ct, cbct, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 1, NULL, NULL);
                    oa.cbLabel = lab ? 0 : sizeof(kLabel);
                    oa.pbLabel = (PUCHAR)kLabel;
                    snprintf(l, sizeof(l), "e.oaep.%s%s.dec.wronglabel", algs[i].name, lab ? ".label" : "");
                    enc_line(l, 0, k, ct, cbct, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
                }
            }
            if (algs[i].alg && !wcscmp(algs[i].alg, L"SHA1")) hl = 20;
            if (algs[i].alg && !wcscmp(algs[i].alg, L"SHA256")) hl = 32;
            if (algs[i].alg && !wcscmp(algs[i].alg, L"SHA384")) hl = 48;
            if (algs[i].alg && !wcscmp(algs[i].alg, L"MD5")) hl = 16;
            if (!hl) continue;
            max = 128 - 2 * hl - 2;
            oa.pszAlgId = algs[i].alg;
            oa.pbLabel = NULL;
            oa.cbLabel = 0;
            snprintf(l, sizeof(l), "e.oaep.%s.max", algs[i].name);
            st = enc_line(l, 1, pub, big, max, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, ct, &cbct);
            if (!st) {
                snprintf(l, sizeof(l), "e.oaep.%s.max.dec", algs[i].name);
                enc_line(l, 0, k, ct, cbct, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 1, NULL, NULL);
            }
            snprintf(l, sizeof(l), "e.oaep.%s.max+1", algs[i].name);
            enc_line(l, 1, pub, big, max + 1, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
            snprintf(l, sizeof(l), "e.oaep.%s.max+1.size", algs[i].name);
            enc_line(l, 1, pub, big, max + 1, &oa, NULL, 0, 0, 1, F_PAD_OAEP, 0, NULL, NULL);
        }
        oa.pszAlgId = L"SHA512";
        oa.pbLabel = NULL;
        oa.cbLabel = 0;
        enc_line("e.oaep.SHA512.0", 1, pub, big, 0, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
        st = enc_line("e.oaep.SHA512.2048", 1, k2048, kMsg, 16, &oa, NULL, 0, 256, 0, F_PAD_OAEP, 0, ct, &cbct);
        if (!st) enc_line("e.oaep.SHA512.2048.dec", 0, k2048, ct, cbct, &oa, NULL, 0, 256, 0, F_PAD_OAEP, 1, NULL, NULL);
        oa.pszAlgId = L"SHA1";
        enc_line("e.oaep.nopad", 1, pub, kMsg, 16, NULL, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
        enc_line("e.oaep.size", 1, pub, kMsg, 16, &oa, NULL, 0, 0, 1, F_PAD_OAEP, 0, NULL, NULL);
        enc_line("e.oaep.out127", 1, pub, kMsg, 16, &oa, NULL, 0, 127, 0, F_PAD_OAEP, 0, NULL, NULL);
        oa.pbLabel = (PUCHAR)kLabel;
        oa.cbLabel = 0;
        st = enc_line("e.oaep.label.0", 1, pub, kMsg, 16, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, ct, &cbct);
        if (!st) {
            oa.pbLabel = NULL;
            enc_line("e.oaep.label.0.dec.null", 0, k, ct, cbct, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 1, NULL, NULL);
        }
        enc_line("e.oaep.1000", 1, k1000, kMsg, 16, &oa, NULL, 0, 125, 0, F_PAD_OAEP, 0, ct, &cbct);
        /* known answers */
        oa.pszAlgId = L"SHA1";
        oa.pbLabel = NULL;
        oa.cbLabel = 0;
        enc_line("d.oaep.sha1", 0, k, kCtOaepSha1, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 1, NULL, NULL);
        enc_line("d.oaep.sha1.size", 0, k, kCtOaepSha1, 128, &oa, NULL, 0, 0, 1, F_PAD_OAEP, 0, NULL, NULL);
        enc_line("d.oaep.sha1.out15", 0, k, kCtOaepSha1, 128, &oa, NULL, 0, 15, 0, F_PAD_OAEP, 0, NULL, NULL);
        enc_line("d.oaep.sha1.empty", 0, k, kCtOaepSha1Empty, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 1, NULL, NULL);
        enc_line("d.oaep.sha1.aspkcs1", 0, k, kCtOaepSha1, 128, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
        enc_line("d.oaep.sha1.nopad", 0, k, kCtOaepSha1, 128, NULL, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
        oa.pszAlgId = L"SHA256";
        enc_line("d.oaep.sha1.as256", 0, k, kCtOaepSha1, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
        enc_line("d.oaep.sha256.nolabel", 0, k, kCtOaepSha256Label, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL,
                 NULL);
        oa.pbLabel = (PUCHAR)kLabel;
        oa.cbLabel = sizeof(kLabel);
        enc_line("d.oaep.sha256.label", 0, k, kCtOaepSha256Label, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 1, NULL,
                 NULL);
        oa.cbLabel = sizeof(kLabel) - 1;
        enc_line("d.oaep.sha256.label-1", 0, k, kCtOaepSha256Label, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL,
                 NULL);
        oa.pszAlgId = L"MD5";
        oa.pbLabel = NULL;
        oa.cbLabel = 0;
        enc_line("d.oaep.md5", 0, k, kCtOaepMd5, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 1, NULL, NULL);
        oa.pszAlgId = NULL;
        enc_line("d.oaep.nullalg", 0, k, kCtOaepSha1, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
        oa.pszAlgId = L"SHA512";
        enc_line("d.oaep.sha512", 0, k2048, kCtOaepSha512R2048, 256, &oa, NULL, 0, 256, 0, F_PAD_OAEP, 1, NULL,
                 NULL);
        oa.pszAlgId = L"SHA1";
        memcpy(ct, kCtOaepSha1, 128);
        ct[100] ^= 4;
        enc_line("d.oaep.flip", 0, k, ct, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
        enc_line("d.oaep.pub", 0, pub, kCtOaepSha1, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
    }
    /* No padding */
    memset(big, 0, sizeof(big));
    memcpy(big + 112, kMsg, 16);
    enc_line("e.none", 1, pub, big, 128, NULL, NULL, 0, 128, 0, F_PAD_NONE, 1, ct, &cbct);
    enc_line("e.none.priv", 1, k, big, 128, NULL, NULL, 0, 128, 0, F_PAD_NONE, 1, NULL, NULL);
    enc_line("e.none.size", 1, pub, big, 128, NULL, NULL, 0, 0, 1, F_PAD_NONE, 0, NULL, NULL);
    enc_line("e.none.size.16", 1, pub, big, 16, NULL, NULL, 0, 0, 1, F_PAD_NONE, 0, NULL, NULL);
    enc_line("e.none.16", 1, pub, kMsg, 16, NULL, NULL, 0, 128, 0, F_PAD_NONE, 1, NULL, NULL);
    enc_line("e.none.127", 1, pub, big + 1, 127, NULL, NULL, 0, 128, 0, F_PAD_NONE, 1, NULL, NULL);
    enc_line("e.none.129", 1, pub, big, 129, NULL, NULL, 0, 128, 0, F_PAD_NONE, 0, NULL, NULL);
    enc_line("e.none.0", 1, pub, big, 0, NULL, NULL, 0, 128, 0, F_PAD_NONE, 0, NULL, NULL);
    enc_line("e.none.out127", 1, pub, big, 128, NULL, NULL, 0, 127, 0, F_PAD_NONE, 0, NULL, NULL);
    enc_line("e.none.pad", 1, pub, big, 128, &oa, NULL, 0, 128, 0, F_PAD_NONE, 0, NULL, NULL);
    enc_line("e.none.iv", 1, pub, big, 128, NULL, iv, 16, 128, 0, F_PAD_NONE, 0, NULL, NULL);
    enc_line("e.none.n", 1, pub, K1024->n, 128, NULL, NULL, 0, 128, 0, F_PAD_NONE, 0, NULL, NULL);
    memset(g_buf[2], 0xff, 128);
    enc_line("e.none.ff", 1, pub, g_buf[2], 128, NULL, NULL, 0, 128, 0, F_PAD_NONE, 0, NULL, NULL);
    memset(g_buf[2], 0, 128);
    enc_line("e.none.zero", 1, pub, g_buf[2], 128, NULL, NULL, 0, 128, 0, F_PAD_NONE, 1, NULL, NULL);
    enc_line("d.none", 0, k, ct, cbct, NULL, NULL, 0, 128, 0, F_PAD_NONE, 1, NULL, NULL);
    enc_line("d.none.size", 0, k, ct, cbct, NULL, NULL, 0, 0, 1, F_PAD_NONE, 0, NULL, NULL);
    enc_line("d.none.out127", 0, k, ct, cbct, NULL, NULL, 0, 127, 0, F_PAD_NONE, 0, NULL, NULL);
    enc_line("d.none.ctpkcs1", 0, k, kCtPkcs1, 128, NULL, NULL, 0, 128, 0, F_PAD_NONE, 1, NULL, NULL);
    enc_line("d.none.16", 0, k, kMsg, 16, NULL, NULL, 0, 128, 0, F_PAD_NONE, 1, NULL, NULL);
    enc_line("d.none.n", 0, k, K1024->n, 128, NULL, NULL, 0, 128, 0, F_PAD_NONE, 0, NULL, NULL);
    enc_line("d.none.pub", 0, pub, ct, cbct, NULL, NULL, 0, 128, 0, F_PAD_NONE, 0, NULL, NULL);
    enc_line("d.none.pad", 0, k, ct, cbct, &oa, NULL, 0, 128, 0, F_PAD_NONE, 0, NULL, NULL);
    enc_line("d.none.1000", 0, k1000, kCtPkcs1, 125, NULL, NULL, 0, 125, 0, F_PAD_NONE, 1, NULL, NULL);
    enc_line("e.none.1000", 1, k1000, kMsg, 16, NULL, NULL, 0, 125, 0, F_PAD_NONE, 1, NULL, NULL);
    BCryptDestroyKey(k);
    BCryptDestroyKey(pub);
    BCryptDestroyKey(k2048);
    BCryptDestroyKey(ks);
    BCryptDestroyKey(k1000);
}

/* ------------------------------------------------------------------------- */
/* Other APIs on RSA keys                                                    */
/* ------------------------------------------------------------------------- */

static void misc_section(BCRYPT_ALG_HANDLE h) {
    BCRYPT_KEY_HANDLE k = import_private(h, K1024), pub = import_public(h, K1024);
    BCRYPT_SECRET_HANDLE s = NULL;
    NTSTATUS st;
    ULONG cb = 0xdead;
    st = BCryptSecretAgreement(k, pub, &s, 0);
    line("m.agree", st, 0, NULL, 0);
    if (!st) BCryptDestroySecret(s);
    st = BCryptDestroyKey(pub);
    line("m.destroy", st, 0, NULL, 0);
    st = BCryptDestroyKey(pub);
    line("m.destroy.again", st, 0, NULL, 0);
    st = BCryptExportKey(k, k, W_RSA_PUB, g_buf[1], 20000, &cb, 0);
    line("m.export.hexport", st, cb, NULL, 0);
    cb = 0xdead;
    st = BCryptExportKey(k, NULL, W_RSA_PUB, g_buf[1], 20000, &cb, 1);
    line("m.export.flag1", st, cb, NULL, 0);
    cb = 0xdead;
    st = BCryptExportKey(k, NULL, NULL, g_buf[1], 20000, &cb, 0);
    line("m.export.nulltype", st, cb, NULL, 0);
    BCryptDestroyKey(k);
}

/* ------------------------------------------------------------------------- */
/* Size rules, flag precedence, partial outputs                              */
/* ------------------------------------------------------------------------- */

static void bits_line(const char *tag, BCRYPT_ALG_HANDLE h, LPCWSTR type, unsigned char *b, ULONG n) {
    BCRYPT_KEY_HANDLE k = NULL;
    char l[128];
    NTSTATUS st = imp(h, type, b, n, &k, 0);
    line(tag, st, 0, NULL, 0);
    if (st) return;
    snprintf(l, sizeof(l), "%s.KeyLength", tag);
    prop(l, k, L"KeyLength");
    snprintf(l, sizeof(l), "%s.BlockLength", tag);
    prop(l, k, L"BlockLength");
    snprintf(l, sizeof(l), "%s.SignatureLength", tag);
    prop(l, k, L"SignatureLength");
    {
        ULONG cb = 0xdead;
        st = BCryptExportKey(k, NULL, W_RSA_PUB, g_buf[3], 20000, &cb, 0);
        snprintf(l, sizeof(l), "%s.export", tag);
        line(l, st, cb, g_buf[3], st ? 0 : 24);
        cb = 0xdead;
        st = BCryptEncrypt(k, g_buf[4], 16, NULL, NULL, 0, NULL, 0, &cb, F_PAD_NONE);
        snprintf(l, sizeof(l), "%s.encsize", tag);
        line(l, st, cb, NULL, 0);
    }
    BCryptDestroyKey(k);
}

static void extra_section(BCRYPT_ALG_HANDLE h) {
    const Key *key = K1024;
    unsigned char *b = g_buf[0];
    char l[128];
    ULONG n, i, cb;
    NTSTATUS st;
    BCRYPT_KEY_HANDLE k = import_private(h, K1024), pub = import_public(h, K1024), kk = NULL;
    static const ULONG bits[] = {0, 1, 8, 64, 65, 96, 127, 128, 129, 192, 200, 248, 255, 256, 257, 383, 384, 504, 511, 512, 513, 1000, 1008, 1015, 1016, 1017, 1020,
                                 1022, 1023, 1024, 1025, 1026, 1031, 1032, 1033, 1040, 1088, 2048, 4096,
                                 16384, 16385, 16392, 0x7FFFFFFFu, 0xFFFFFFFFu};
    for (i = 0; i < sizeof(bits) / sizeof(bits[0]); ++i) {
        n = rsablob(b, M_RSA_PUB, key, 0);
        put32(b + 4, bits[i]);
        snprintf(l, sizeof(l), "x.pubbits.%lu", (unsigned long)bits[i]);
        bits_line(l, h, W_RSA_PUB, b, n);
        n = rsablob(b, M_RSA_PRIV, key, 1);
        put32(b + 4, bits[i]);
        snprintf(l, sizeof(l), "x.privbits.%lu", (unsigned long)bits[i]);
        bits_line(l, h, W_RSA_PRIV, b, n);
    }
    /* modulus values of other sizes; BitLength = value bits */
    {
        static const ULONG vbits[] = {8, 64, 256, 312, 320, 376, 383, 384, 385, 392, 448, 504, 511, 512,
                                      16384, 16392, 16384 + 64};
        for (i = 0; i < sizeof(vbits) / sizeof(vbits[0]); ++i) {
            Key kk2 = *key;
            ULONG nb = (vbits[i] + 7) / 8, j;
            unsigned char *nn = g_buf[2];
            for (j = 0; j < nb; ++j) nn[j] = (unsigned char)(0x5b + 37 * j);
            nn[0] = (unsigned char)(0x80 >> ((8 - vbits[i] % 8) % 8));
            nn[0] |= (unsigned char)(nn[0] >> 1) ? 0 : 0;
            nn[nb - 1] |= 1;
            kk2.n = nn;
            kk2.nb = nb;
            kk2.bits = vbits[i];
            n = rsablob(b, M_RSA_PUB, &kk2, 0);
            snprintf(l, sizeof(l), "x.nbits.%lu", (unsigned long)vbits[i]);
            bits_line(l, h, W_RSA_PUB, b, n);
        }
        {
            /* value bits A inside a 128-byte field, BitLength 1024 */
            static const ULONG abits[] = {3, 9, 64, 65, 127, 128, 129, 200, 255, 256, 257, 383, 384, 511, 512, 1016};
            for (i = 0; i < sizeof(abits) / sizeof(abits[0]); ++i) {
                Key kk2 = *key;
                unsigned char *nn = g_buf[2];
                ULONG j, top = 128 - (abits[i] + 7) / 8;
                memset(nn, 0, 128);
                for (j = top; j < 128; ++j) nn[j] = (unsigned char)(0x5b + 37 * j);
                nn[top] = (unsigned char)(0x80 >> ((8 - abits[i] % 8) % 8));
                nn[127] |= 1;
                kk2.n = nn;
                kk2.nb = 128;
                kk2.bits = 1024;
                n = rsablob(b, M_RSA_PUB, &kk2, 0);
                snprintf(l, sizeof(l), "x.abits.%lu", (unsigned long)abits[i]);
                bits_line(l, h, W_RSA_PUB, b, n);
            }
            /* 16384-bit boundary */
            {
                Key kk2 = *key;
                unsigned char *nn = g_buf[2];
                ULONG j;
                for (j = 0; j < 2049; ++j) nn[j] = (unsigned char)(0x5b + 37 * j);
                nn[0] = 1;
                nn[2048] |= 1;
                kk2.n = nn; kk2.nb = 2049; kk2.bits = 16384;
                n = rsablob(b, M_RSA_PUB, &kk2, 0);
                bits_line("x.a16385.b16384", h, W_RSA_PUB, b, n);
                nn[0] = 0x80;
                n = rsablob(b, M_RSA_PUB, &kk2, 0);
                bits_line("x.a16392.b16384", h, W_RSA_PUB, b, n);
                nn[0] = 0; nn[1] |= 0x80;
                n = rsablob(b, M_RSA_PUB, &kk2, 0);
                bits_line("x.a16384.cb2049", h, W_RSA_PUB, b, n);
            }
        }
        {
            Key kk2 = *key;
            static const unsigned char one[1] = {1}, three[1] = {3};
            kk2.n = one; kk2.nb = 1; kk2.bits = 1;
            n = rsablob(b, M_RSA_PUB, &kk2, 0);
            bits_line("x.n.1", h, W_RSA_PUB, b, n);
            kk2.n = three; kk2.bits = 2;
            n = rsablob(b, M_RSA_PUB, &kk2, 0);
            bits_line("x.n.3", h, W_RSA_PUB, b, n);
            kk2.bits = 1024;
            n = rsablob(b, M_RSA_PUB, &kk2, 0);
            bits_line("x.n.3.bits1024", h, W_RSA_PUB, b, n);
        }
    }
    /* exponents beyond 64 bits */
    {
        static const unsigned char e65[9] = {1, 0, 0, 0, 0, 0, 0, 0, 1};
        static const unsigned char e64[8] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        static const unsigned char e3[1] = {3};
        Key kk2 = *key;
        kk2.e = e65; kk2.eb = 9;
        n = rsablob(b, M_RSA_PUB, &kk2, 0);
        imp_line("x.e65bits", h, W_RSA_PUB, b, n, 0);
        kk2.e = e64; kk2.eb = 8;
        n = rsablob(b, M_RSA_PUB, &kk2, 0);
        imp_line("x.e64bits", h, W_RSA_PUB, b, n, 0);
        kk2.e = e3; kk2.eb = 1;
        n = rsablob(b, M_RSA_PRIV, &kk2, 1);
        st = imp(h, W_RSA_PRIV, b, n, &kk, F_NO_KEY_VALIDATION);
        line("x.priv.e3.nokeyval", st, 0, NULL, 0);
        if (!st) {
            Pkcs1Info pi = {L"SHA256"};
            cb = 0xdead;
            st = BCryptSignHash(kk, &pi, (PUCHAR)kSha256Msg, 32, g_buf[1], 128, &cb, F_PAD_PKCS1);
            line("x.priv.e3.nokeyval.sign", st, cb, NULL, 0);
            cb = 0xdead;
            st = BCryptExportKey(kk, NULL, W_RSA_FULL, g_buf[1], 20000, &cb, 0);
            line("x.priv.e3.nokeyval.export", st, cb, g_buf[1], st ? 0 : cb);
            BCryptDestroyKey(kk);
        }
    }
    /* inconsistent private keys imported without validation */
    {
        Pkcs1Info pi = {L"SHA256"};
        n = rsablob(b, M_RSA_PRIV, key, 1);
        b[24 + key->eb + key->nb] ^= 0x01;
        st = imp(h, W_RSA_PRIV, b, n, &kk, F_NO_KEY_VALIDATION);
        line("x.badp", st, 0, NULL, 0);
        if (!st) {
            cb = 0xdead;
            st = BCryptSignHash(kk, &pi, (PUCHAR)kSha256Msg, 32, g_buf[1], 128, &cb, F_PAD_PKCS1);
            line("x.badp.sign", st, cb, g_buf[1], st ? 0 : cb);
            cb = 0xdead;
            memset(g_buf[1], 0xcc, 256);
            st = BCryptDecrypt(kk, (PUCHAR)kCtPkcs1, 128, NULL, NULL, 0, g_buf[1], 128, &cb, F_PAD_NONE);
            line("x.badp.decnone", st, cb, g_buf[1], st ? 4 : cb);
            cb = 0xdead;
            st = BCryptDecrypt(kk, (PUCHAR)kCtPkcs1, 128, NULL, NULL, 0, g_buf[1], 128, &cb, F_PAD_PKCS1);
            line("x.badp.decpkcs1", st, cb, g_buf[1], st ? 4 : cb);
            cb = 0xdead;
            st = BCryptEncrypt(kk, (PUCHAR)kMsg, 16, NULL, NULL, 0, g_buf[1], 128, &cb, F_PAD_PKCS1);
            line("x.badp.enc", st, cb, NULL, 0);
            BCryptDestroyKey(kk);
        }
        n = rsablob(b, M_RSA_PRIV, key, 1);
        b[24 + key->eb + 5] ^= 0x01;
        st = imp(h, W_RSA_PRIV, b, n, &kk, F_NO_KEY_VALIDATION);
        line("x.badn", st, 0, NULL, 0);
        if (!st) {
            cb = 0xdead;
            st = BCryptSignHash(kk, &pi, (PUCHAR)kSha256Msg, 32, g_buf[1], 128, &cb, F_PAD_PKCS1);
            line("x.badn.sign", st, cb, g_buf[1], st ? 0 : cb);
            cb = 0xdead;
            memset(g_buf[1], 0xcc, 256);
            st = BCryptDecrypt(kk, (PUCHAR)kCtPkcs1, 128, NULL, NULL, 0, g_buf[1], 128, &cb, F_PAD_NONE);
            line("x.badn.decnone", st, cb, g_buf[1], st ? 4 : cb);
            cb = 0xdead;
            st = BCryptVerifySignature(kk, &pi, (PUCHAR)kSha256Msg, 32, g_buf[1], 128, F_PAD_PKCS1);
            line("x.badn.verify", st, 0, NULL, 0);
            BCryptDestroyKey(kk);
        }
    }
    /* padding flag precedence */
    {
        PssInfo ps = {L"SHA256", 0};
        OaepInfo oa = {L"SHA1", NULL, 0};
        ULONG cb2 = 0;
        cb = 0xdead;
        st = BCryptSignHash(k, &ps, (PUCHAR)kSha256Msg, 32, g_buf[1], 128, &cb, F_PAD_PKCS1 | F_PAD_PSS);
        line("x.sign.pkcs1pss", st, cb, g_buf[1], st ? 0 : cb);
        cb = 0xdead;
        st = BCryptSignHash(k, &ps, (PUCHAR)kSha256Msg, 32, g_buf[1], 128, &cb, F_PAD_PSS | F_PAD_OPT_OID);
        line("x.sign.pssoptoid", st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptEncrypt(pub, (PUCHAR)kMsg, 16, &oa, NULL, 0, g_buf[1], 128, &cb, F_PAD_PKCS1 | F_PAD_OAEP);
        line("x.enc.pkcs1oaep", st, cb, NULL, 0);
        if (!st) {
            cb2 = 0xdead;
            st = BCryptDecrypt(k, g_buf[1], 128, NULL, NULL, 0, g_buf[2], 128, &cb2, F_PAD_PKCS1);
            line("x.enc.pkcs1oaep.decpkcs1", st, cb2, g_buf[2], st ? 0 : cb2);
            cb2 = 0xdead;
            st = BCryptDecrypt(k, g_buf[1], 128, &oa, NULL, 0, g_buf[2], 128, &cb2, F_PAD_OAEP);
            line("x.enc.pkcs1oaep.decoaep", st, cb2, g_buf[2], st ? 0 : cb2);
        }
        cb = 0xdead;
        st = BCryptEncrypt(pub, (PUCHAR)kMsg, 16, &oa, NULL, 0, g_buf[1], 128, &cb, F_PAD_NONE | F_PAD_OAEP);
        line("x.enc.noneoaep", st, cb, NULL, 0);
        cb = 0xdead;
        memcpy(g_buf[2], kCtPkcs1, 128);
        st = BCryptDecrypt(k, g_buf[2], 128, NULL, NULL, 0, g_buf[1], 128, &cb, F_PAD_NONE | F_PAD_PKCS1);
        line("x.dec.nonepkcs1", st, cb, g_buf[1], st ? 0 : cb);
        cb = 0xdead;
        st = BCryptDecrypt(k, g_buf[2], 128, &oa, NULL, 0, g_buf[1], 128, &cb, F_PAD_PKCS1 | F_PAD_OAEP);
        line("x.dec.pkcs1oaep", st, cb, g_buf[1], st ? 0 : cb);
        cb = 0xdead;
        st = BCryptDecrypt(k, g_buf[2], 128, NULL, NULL, 0, g_buf[1], 128, &cb, F_PAD_PSS);
        line("x.dec.pss", st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptDecrypt(k, g_buf[2], 128, NULL, NULL, 0, NULL, 0, &cb, 0);
        line("x.dec.flags0.size", st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptDecrypt(k, g_buf[2], 128, NULL, NULL, 0, NULL, 0, &cb, F_PAD_PSS);
        line("x.dec.pss.size", st, cb, NULL, 0);
        cb = 0xdead;
        st = BCryptVerifySignature(pub, &ps, (PUCHAR)kSha256Msg, 32, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PSS | F_PAD_OPT_OID);
        line("x.verify.pssoptoid", st, 0, NULL, 0);
    }
    /* partial outputs and long inputs */
    {
        static const ULONG outs[] = {1, 8, 15};
        for (i = 0; i < 3; ++i) {
            cb = 0xdead;
            memset(g_buf[1], 0xcc, 256);
            memcpy(g_buf[2], kCtPkcs1, 128);
            st = BCryptDecrypt(k, g_buf[2], 128, NULL, NULL, 0, g_buf[1], outs[i], &cb, F_PAD_PKCS1);
            snprintf(l, sizeof(l), "x.dec.pkcs1.out%lu", (unsigned long)outs[i]);
            line(l, st, cb, g_buf[1], 20);
            cb = 0xdead;
            memset(g_buf[1], 0xcc, 256);
            memcpy(g_buf[2], kCtOaepSha1, 128);
            {
                OaepInfo oa = {L"SHA1", NULL, 0};
                st = BCryptDecrypt(k, g_buf[2], 128, &oa, NULL, 0, g_buf[1], outs[i], &cb, F_PAD_OAEP);
            }
            snprintf(l, sizeof(l), "x.dec.oaep.out%lu", (unsigned long)outs[i]);
            line(l, st, cb, g_buf[1], 20);
        }
        {
            static const ULONG lens[] = {129, 130, 200, 256, 257};
            for (i = 0; i < sizeof(lens) / sizeof(lens[0]); ++i) {
                unsigned char *in = g_buf[2];
                ULONG j;
                memcpy(in, kCtPkcs1, 128);
                for (j = 128; j < lens[i]; ++j) in[j] = (unsigned char)(j * 7);
                cb = 0xdead;
                memset(g_buf[1], 0xcc, 512);
                st = BCryptDecrypt(k, in, lens[i], NULL, NULL, 0, g_buf[1], 512, &cb, F_PAD_PKCS1);
                snprintf(l, sizeof(l), "x.dec.pkcs1.in%lu", (unsigned long)lens[i]);
                line(l, st, cb, g_buf[1], st ? 4 : cb);
                cb = 0xdead;
                st = BCryptDecrypt(k, in, lens[i], NULL, NULL, 0, g_buf[1], 512, &cb, F_PAD_NONE);
                snprintf(l, sizeof(l), "x.dec.none.in%lu", (unsigned long)lens[i]);
                line(l, st, cb, g_buf[1], st ? 4 : cb);
                cb = 0xdead;
                st = BCryptDecrypt(k, in, lens[i], NULL, NULL, 0, NULL, 0, &cb, F_PAD_NONE);
                snprintf(l, sizeof(l), "x.dec.none.in%lu.size", (unsigned long)lens[i]);
                line(l, st, cb, NULL, 0);
                memset(in, 0, 128);
                memcpy(in + 112, kMsg, 16);
                cb = 0xdead;
                st = BCryptEncrypt(pub, in, lens[i], NULL, NULL, 0, g_buf[1], 512, &cb, F_PAD_NONE);
                snprintf(l, sizeof(l), "x.enc.none.in%lu", (unsigned long)lens[i]);
                line(l, st, cb, g_buf[1], st ? 4 : cb);
                {
                    Pkcs1Info pi = {L"SHA256"};
                    memcpy(in, kSigPssSha256S32, 0);
                    st = BCryptSignHash(k, &pi, (PUCHAR)kSha256Msg, 32, in, 128, &cb, F_PAD_PKCS1);
                    for (j = 128; j < lens[i]; ++j) in[j] = (unsigned char)(j * 7);
                    st = BCryptVerifySignature(pub, &pi, (PUCHAR)kSha256Msg, 32, in, lens[i], F_PAD_PKCS1);
                    snprintf(l, sizeof(l), "x.verify.pkcs1.in%lu", (unsigned long)lens[i]);
                    line(l, st, 0, NULL, 0);
                }
                {
                    PssInfo ps = {L"SHA256", 32};
                    memcpy(in, kSigPssSha256S32, 128);
                    for (j = 128; j < lens[i]; ++j) in[j] = (unsigned char)(j * 7);
                    st = BCryptVerifySignature(pub, &ps, (PUCHAR)kSha256Msg, 32, in, lens[i], F_PAD_PSS);
                    snprintf(l, sizeof(l), "x.verify.pss.in%lu", (unsigned long)lens[i]);
                    line(l, st, 0, NULL, 0);
                }
            }
        }
        {
            PssInfo ps = {L"SHA256", 32};
            memcpy(g_buf[2], K1024->n, 128);
            st = BCryptVerifySignature(pub, &ps, (PUCHAR)kSha256Msg, 32, g_buf[2], 128, F_PAD_PSS);
            line("x.verify.pss.n", st, 0, NULL, 0);
            st = BCryptVerifySignature(pub, &ps, (PUCHAR)kSha256Msg, 32, (PUCHAR)kSigPssSha256S32, 127, F_PAD_PSS);
            line("x.verify.pss.in127", st, 0, NULL, 0);
            ps.cbSalt = 95;
            st = BCryptVerifySignature(pub, &ps, (PUCHAR)kSha256Msg, 32, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PSS);
            line("x.verify.pss.salt95", st, 0, NULL, 0);
            {
                static const ULONG salts[] = {96, 110, 125, 126, 127, 128, 129, 200, 0x10000, 0xFFFFFFFFu};
                unsigned j;
                for (j = 0; j < sizeof(salts) / sizeof(salts[0]); ++j) {
                    ps.cbSalt = salts[j];
                    st = BCryptVerifySignature(pub, &ps, (PUCHAR)kSha256Msg, 32, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PSS);
                    snprintf(l, sizeof(l), "x.verify.pss.salt%lu", (unsigned long)salts[j]);
                    line(l, st, 0, NULL, 0);
                }
            }
            ps.cbSalt = 32;
            st = BCryptVerifySignature(pub, &ps, (PUCHAR)kSha256Msg, 0, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PSS);
            line("x.verify.pss.hash0", st, 0, NULL, 0);
            ps.pszAlgId = L"Bogus";
            st = BCryptVerifySignature(pub, &ps, (PUCHAR)kSha256Msg, 32, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PSS);
            line("x.verify.pss.bogus", st, 0, NULL, 0);
        }
        /* PSS input lengths */
        {
            static const ULONG lens[] = {0, 1, 31, 33, 64, 65, 100, 128, 200};
            PssInfo ps = {L"SHA256", 0};
            unsigned char in[256];
            memset(in, 0x33, sizeof(in));
            for (i = 0; i < sizeof(lens) / sizeof(lens[0]); ++i) {
                cb = 0xdead;
                st = BCryptSignHash(k, &ps, in, lens[i], g_buf[1], 128, &cb, F_PAD_PSS);
                snprintf(l, sizeof(l), "x.pss.in%lu", (unsigned long)lens[i]);
                line(l, st, cb, NULL, 0);
                if (!st) {
                    st = BCryptVerifySignature(pub, &ps, in, lens[i], g_buf[1], cb, F_PAD_PSS);
                    snprintf(l, sizeof(l), "x.pss.in%lu.verify", (unsigned long)lens[i]);
                    line(l, st, 0, NULL, 0);
                }
            }
            cb = 0xdead;
            st = BCryptSignHash(k, &ps, NULL, 0, g_buf[1], 128, &cb, F_PAD_PSS);
            line("x.pss.nullin", st, cb, NULL, 0);
        }
    }
    /* KeyLength on keys */
    {
        static const ULONG lens[] = {1024, 1000, 513, 256, 2048};
        for (i = 0; i < sizeof(lens) / sizeof(lens[0]); ++i) {
            ULONG v = lens[i];
            kk = NULL;
            BCryptGenerateKeyPair(h, &kk, 512, 0);
            st = BCryptSetProperty(kk, L"KeyLength", (PUCHAR)&v, 4, 0);
            snprintf(l, sizeof(l), "x.setkl.%lu", (unsigned long)v);
            line(l, st, 0, NULL, 0);
            snprintf(l, sizeof(l), "x.setkl.%lu.KeyLength", (unsigned long)v);
            prop(l, kk, L"KeyLength");
            if (v <= 1024) {
                st = BCryptFinalizeKeyPair(kk, 0);
                snprintf(l, sizeof(l), "x.setkl.%lu.final", (unsigned long)v);
                line(l, st, 0, NULL, 0);
                snprintf(l, sizeof(l), "x.setkl.%lu.final.KeyLength", (unsigned long)v);
                prop(l, kk, L"KeyLength");
            }
            BCryptDestroyKey(kk);
        }
        {
            ULONG v = 2048;
            st = BCryptSetProperty(pub, L"KeyLength", (PUCHAR)&v, 4, 0);
            line("x.setkl.imported", st, 0, NULL, 0);
            prop("x.setkl.imported.KeyLength", pub, L"KeyLength");
            st = BCryptSetProperty(pub, L"KeyLength", (PUCHAR)&v, 3, 0);
            line("x.setkl.imported.cb3", st, 0, NULL, 0);
            st = BCryptSetProperty(pub, L"KeyLength", (PUCHAR)&v, 8, 0);
            line("x.setkl.imported.cb8", st, 0, NULL, 0);
            st = BCryptSetProperty(pub, L"BlockLength", (PUCHAR)&v, 4, 0);
            line("x.set.blocklength", st, 0, NULL, 0);
            st = BCryptSetProperty(pub, L"Bogus", (PUCHAR)&v, 4, 0);
            line("x.set.bogus", st, 0, NULL, 0);
            st = BCryptSetProperty(pub, L"KeyLength", (PUCHAR)&v, 4, 1);
            line("x.setkl.flag1", st, 0, NULL, 0);
            kk = NULL;
            BCryptGenerateKeyPair(h, &kk, 512, 0);
            st = BCryptSetProperty(kk, L"KeyLength", (PUCHAR)&v, 3, 0);
            line("x.setkl.gen.cb3", st, 0, NULL, 0);
            st = BCryptSetProperty(kk, L"BlockLength", (PUCHAR)&v, 4, 0);
            line("x.setkl.gen.blocklength", st, 0, NULL, 0);
            BCryptDestroyKey(kk);
        }
        cb = 0xdead;
        st = BCryptGetProperty(pub, L"KeyLength", g_buf[1], 4, &cb, 1);
        line("x.getprop.flag1", st, cb, NULL, 0);
        st = BCryptGetProperty(h, L"KeyLengths", g_buf[1], 12, &cb, 1);
        line("x.getprop.alg.flag1", st, cb, NULL, 0);
    }
    gen_key("g", h, 520);
    BCryptDestroyKey(k);
    BCryptDestroyKey(pub);
}

static void legacy_line(const char *tag, BCRYPT_ALG_HANDLE h, LPCWSTR type, unsigned char *b, ULONG n) {
    BCRYPT_KEY_HANDLE k = NULL;
    char l[128];
    NTSTATUS st = imp(h, type, b, n, &k, 0);
    line(tag, st, 0, NULL, 0);
    if (st) return;
    snprintf(l, sizeof(l), "%s.capipub", tag);
    export_line(l, k, W_LEGACY_PUB, g_buf[3], 1);
    snprintf(l, sizeof(l), "%s.capipriv", tag);
    export_line(l, k, W_LEGACY_PRIV, g_buf[3], 1);
    BCryptDestroyKey(k);
}

static void extra2_section(BCRYPT_ALG_HANDLE h, BCRYPT_ALG_HANDLE hs) {
    const Key *key = K1024;
    unsigned char *b = g_buf[0];
    ULONG n, cb, v;
    NTSTATUS st;
    BCRYPT_KEY_HANDLE un = NULL, k = import_private(h, K1024), pub = import_public(h, K1024), ks = import_private(hs, K1024);
    Pkcs1Info p256 = {L"SHA256"}, pbogus = {L"Bogus"}, pnull = {NULL};
    /* (a) unfinalized key properties */
    BCryptGenerateKeyPair(h, &un, 1000, 0);
    key_props("y.un", un);
    v = 1024;
    st = BCryptFinalizeKeyPair(k, 1);
    line("y.final.imported.flag1", st, 0, NULL, 0);
    BCryptDestroyKey(un);
    /* (b) legacy exports of unusual keys */
    n = rsablob(b, M_RSA_PUB, key, 0);
    put32(b + 4, 2048);
    legacy_line("y.b2048", h, W_RSA_PUB, b, n);
    n = rsablob(b, M_RSA_PRIV, key, 1);
    put32(b + 4, 2048);
    legacy_line("y.priv.b2048", h, W_RSA_PRIV, b, n);
    {
        Key kk = *key;
        static const unsigned char e5[5] = {1, 0, 0, 0, 1}, e0[1] = {0};
        kk.e = e5; kk.eb = 5;
        n = rsablob(b, M_RSA_PUB, &kk, 0);
        legacy_line("y.e5", h, W_RSA_PUB, b, n);
        kk.e = e0; kk.eb = 1;
        n = rsablob(b, M_RSA_PUB, &kk, 0);
        legacy_line("y.e0", h, W_RSA_PUB, b, n);
    }
    {
        Key kk = *key;
        unsigned char *nn = g_buf[2];
        memset(nn, 0, 128);
        memcpy(nn + 96, key->n, 32);
        nn[96] |= 0x80;
        nn[127] |= 1;
        kk.n = nn; kk.nb = 128;
        n = rsablob(b, M_RSA_PUB, &kk, 0);
        legacy_line("y.a256", h, W_RSA_PUB, b, n);
    }
    /* (c) import argument order */
    n = rsablob(b, M_RSA_PUB, key, 0);
    imp_line("y.imp.flag1.bogus", h, L"Bogus", b, n, 1);
    imp_line("y.imp.flag1.short", h, W_RSA_PUB, b, 3, 1);
    {
        BCRYPT_KEY_HANDLE kk = NULL;
        st = BCryptImportKeyPair(h, NULL, NULL, &kk, b, n, 1);
        line("y.imp.flag1.nulltype", st, 0, NULL, 0);
    }
    /* (o) public blob carrying prime sizes and bytes */
    {
        unsigned char *bb = g_buf[2];
        n = rsablob(bb, M_RSA_PRIV, key, 1);
        put32(bb, M_RSA_PUB);
        imp_line("y.pub.withprimes", h, W_RSA_PUB, bb, n, 0);
        put32(bb + 20, 0);
        imp_line("y.pub.withprime1", h, W_RSA_PUB, bb, n - key->qb, 0);
    }
    /* (d) open argument order */
    {
        BCRYPT_ALG_HANDLE h2 = NULL;
        st = BCryptOpenAlgorithmProvider(&h2, L"rsa", NULL, 1);
        line("y.open.lower.flag1", st, 0, NULL, 0);
        st = BCryptOpenAlgorithmProvider(&h2, L"rsa", NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG);
        line("y.open.lower.hmac", st, 0, NULL, 0);
    }
    /* (e) operations on a key whose BitLength exceeds its modulus */
    {
        BCRYPT_KEY_HANDLE kk = NULL;
        PssInfo ps = {L"SHA256", 94};
        n = rsablob(b, M_RSA_PRIV, key, 1);
        put32(b + 4, 2048);
        if (!imp(h, W_RSA_PRIV, b, n, &kk, 0)) {
            sign_line("y.b2048.sign", kk, &p256, kSha256Msg, 32, 256, 0, F_PAD_PKCS1, 1, NULL);
            sign_line("y.b2048.pss94", kk, &ps, kSha256Msg, 32, 256, 0, F_PAD_PSS, 0, NULL);
            ps.cbSalt = 95;
            sign_line("y.b2048.pss95", kk, &ps, kSha256Msg, 32, 256, 0, F_PAD_PSS, 0, NULL);
            enc_line("y.b2048.encsize", 1, kk, kMsg, 16, NULL, NULL, 0, 0, 1, F_PAD_PKCS1, 0, NULL, NULL);
            BCryptDestroyKey(kk);
        }
    }
    /* (h) pcbResult NULL on GetProperty */
    st = BCryptGetProperty(pub, L"KeyLength", g_buf[1], 4, NULL, 0);
    line("y.getprop.nullpcb", st, 0, NULL, 0);
    st = BCryptGetProperty(h, L"KeyLengths", g_buf[1], 12, NULL, 0);
    line("y.getprop.alg.nullpcb", st, 0, NULL, 0);
    /* (k) RSA_SIGN key decrypt */
    enc_line("y.signkey.dec", 0, ks, kCtPkcs1, 128, NULL, NULL, 0, 128, 0, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("y.signkey.dec.none", 0, ks, kCtPkcs1, 128, NULL, NULL, 0, 128, 0, F_PAD_NONE, 0, NULL, NULL);
    enc_line("y.signkey.enc.size", 1, ks, kMsg, 16, NULL, NULL, 0, 0, 1, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("y.signkey.enc.flags0", 1, ks, kMsg, 16, NULL, NULL, 0, 128, 0, 0, 0, NULL, NULL);
    /* (l) decrypt ordering */
    enc_line("y.dec.none.pub.size", 0, pub, kCtPkcs1, 128, NULL, NULL, 0, 0, 1, F_PAD_NONE, 0, NULL, NULL);
    enc_line("y.dec.none.in16.size", 0, k, kCtPkcs1, 16, NULL, NULL, 0, 0, 1, F_PAD_NONE, 0, NULL, NULL);
    enc_line("y.dec.pkcs1.flag20", 0, k, kCtPkcs1, 128, NULL, NULL, 0, 128, 0, F_PAD_PKCS1 | 0x20, 0, NULL, NULL);
    enc_line("y.dec.pkcs1.in127.size", 0, k, kCtPkcs1, 127, NULL, NULL, 0, 0, 1, F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("y.dec.none.out0", 0, k, kCtPkcs1, 128, NULL, NULL, 0, 0, 0, F_PAD_NONE, 0, NULL, NULL);
    {
        OaepInfo oa = {L"SHA1", NULL, 0};
        enc_line("y.dec.oaep.in127", 0, k, kCtOaepSha1, 127, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
        enc_line("y.dec.oaep.in129", 0, k, kCtPkcs1, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
        oa.pszAlgId = L"SHA512";
        enc_line("y.dec.oaep.sha512.1024", 0, k, kCtOaepSha1, 128, &oa, NULL, 0, 128, 0, F_PAD_OAEP, 0, NULL, NULL);
        oa.pszAlgId = L"Bogus";
        enc_line("y.dec.oaep.bogus.size", 0, k, kCtOaepSha1, 128, &oa, NULL, 0, 0, 1, F_PAD_OAEP, 0, NULL, NULL);
    }
    /* (m) encrypt precedence */
    enc_line("y.enc.nonepkcs1", 1, pub, kMsg, 16, NULL, NULL, 0, 128, 0, F_PAD_NONE | F_PAD_PKCS1, 0, NULL, NULL);
    enc_line("y.enc.flags0.nullin", 1, pub, NULL, 16, NULL, NULL, 0, 128, 0, 0, 0, NULL, NULL);
    /* (n) sign argument order */
    sign_line("y.sign.bogus.nullin", k, &pbogus, NULL, 32, 128, 0, F_PAD_PKCS1, 0, NULL);
    sign_line("y.sign.pub.bogus", pub, &pbogus, kSha256Msg, 32, 128, 0, F_PAD_PKCS1, 0, NULL);
    sign_line("y.sign.pub.flags0", pub, NULL, kSha256Msg, 32, 128, 0, 0, 0, NULL);
    sign_line("y.sign.null.cb118.pub", pub, &pnull, kSha256Msg, 32, 128, 0, F_PAD_PKCS1, 0, NULL);
    /* (p) PSS hash algorithms */
    {
        PssInfo ps = {L"MD2", 10};
        cb = 0xdead;
        st = BCryptSignHash(k, &ps, (PUCHAR)kMd5Msg, 16, g_buf[1], 128, &cb, F_PAD_PSS);
        line("y.pss.md2", st, cb, NULL, 0);
        if (!st) line("y.pss.md2.verify", BCryptVerifySignature(pub, &ps, (PUCHAR)kMd5Msg, 16, g_buf[1], 128, F_PAD_PSS), 0, NULL, 0);
        ps.pszAlgId = L"MD4";
        st = BCryptSignHash(k, &ps, (PUCHAR)kMd5Msg, 16, g_buf[1], 128, &cb, F_PAD_PSS);
        line("y.pss.md4", st, cb, NULL, 0);
        ps.pszAlgId = L"SHA3-512";
        st = BCryptSignHash(k, &ps, (PUCHAR)kSha512Msg, 64, g_buf[1], 128, &cb, F_PAD_PSS);
        line("y.pss.sha3-512", st, cb, NULL, 0);
        ps.pszAlgId = L"sha256";
        st = BCryptSignHash(k, &ps, (PUCHAR)kSha256Msg, 32, g_buf[1], 128, &cb, F_PAD_PSS);
        line("y.pss.lower", st, cb, NULL, 0);
    }
    /* (q) KeyLength on a finalized generated key */
    {
        BCRYPT_KEY_HANDLE kk = NULL;
        BCryptGenerateKeyPair(h, &kk, 512, 0);
        BCryptFinalizeKeyPair(kk, 0);
        v = 2048;
        st = BCryptSetProperty(kk, L"KeyLength", (PUCHAR)&v, 4, 0);
        line("y.final.setkl", st, 0, NULL, 0);
        prop("y.final.setkl.KeyLength", kk, L"KeyLength");
        prop("y.final.setkl.BlockLength", kk, L"BlockLength");
        prop("y.final.setkl.KeyStrength", kk, L"KeyStrength");
        prop("y.final.setkl.PublicKeyLength", kk, L"PublicKeyLength");
        cb = 0xdead;
        st = BCryptExportKey(kk, NULL, W_RSA_PUB, g_buf[1], 20000, &cb, 0);
        line("y.final.setkl.export", st, cb, g_buf[1], st ? 0 : 24);
        BCryptDestroyKey(kk);
    }
    /* (r) PKCS #1 verify with NULL pszAlgId and long input */
    {
        static unsigned char in[200];
        memset(in, 0x5a, sizeof(in));
        line("y.v.null.118", BCryptVerifySignature(pub, &pnull, in, 118, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PKCS1), 0, NULL, 0);
        line("y.v.null.128", BCryptVerifySignature(pub, &pnull, in, 128, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PKCS1), 0, NULL, 0);
        line("y.v.null.129", BCryptVerifySignature(pub, &pnull, in, 129, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PKCS1), 0, NULL, 0);
        line("y.v.null.117", BCryptVerifySignature(pub, &pnull, in, 117, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PKCS1), 0, NULL, 0);
        line("y.v.bogus.nullhash", BCryptVerifySignature(pub, &pbogus, NULL, 32, (PUCHAR)kSigPssSha256S32, 128, F_PAD_PKCS1), 0, NULL, 0);
        line("y.v.bogus.sig127", BCryptVerifySignature(pub, &pbogus, (PUCHAR)kSha256Msg, 32, (PUCHAR)kSigPssSha256S32, 127, F_PAD_PKCS1), 0, NULL, 0);
    }
    /* (x) legacy private blob fields */
    {
        BCRYPT_KEY_HANDLE kk = NULL;
        ULONG got = 0;
        unsigned char *lb = g_buf[2];
        if (!BCryptExportKey(k, NULL, W_LEGACY_PRIV, lb, 20000, &got, 0)) {
            memcpy(b, lb, got);
            b[2] = 1;
            imp_line("y.lpriv.reserved", h, W_LEGACY_PRIV, b, got, 0);
            memcpy(b, lb, got);
            b[4] = 0; b[5] = 0;
            imp_line("y.lpriv.alg0", h, W_LEGACY_PRIV, b, got, 0);
            memcpy(b, lb, got);
            put32(b + 16, 3);
            imp_line("y.lpriv.exp3", h, W_LEGACY_PRIV, b, got, 0);
            memcpy(b, lb, got);
            imp_line("y.lpriv.nokeyval", h, W_LEGACY_PRIV, b, got, F_NO_KEY_VALIDATION);
            imp_line("y.lpriv.short20", h, W_LEGACY_PRIV, b, 19, 0);
            imp_line("y.lpriv.as.rsapriv", h, W_RSA_PRIV, b, got, 0);
            st = imp(h, W_LEGACY_PRIV, b, got, &kk, 0);
            if (!st) {
                prop("y.lpriv.KeyLength", kk, L"KeyLength");
                prop("y.lpriv.AlgorithmName", kk, L"AlgorithmName");
                BCryptDestroyKey(kk);
            }
            st = imp(hs, W_LEGACY_PRIV, b, got, &kk, 0);
            line("y.lpriv.signprov", st, 0, NULL, 0);
            if (!st) BCryptDestroyKey(kk);
        }
    }
    BCryptDestroyKey(k);
    BCryptDestroyKey(pub);
    BCryptDestroyKey(ks);
}

/* Cases that may fault inside Windows bcrypt.dll; one per process:
 * bcrypt_rsa_probe.exe crash <n>. The process exit code shows the fault. */
static int crash_case(int which) {
    BCRYPT_ALG_HANDLE h = NULL;
    BCRYPT_KEY_HANDLE k = NULL, pub = NULL, un = NULL;
    Pkcs1Info p256 = {L"SHA256"};
    OaepInfo oa = {L"SHA1", NULL, 0};
    PssInfo pss = {L"SHA256", 20};
    unsigned char *b = g_buf[1];
    ULONG cb = 0, n;
    NTSTATUS st = 0;
    BCryptOpenAlgorithmProvider(&h, L"RSA", NULL, 0);
    k = import_private(h, K1024);
    pub = import_public(h, K1024);
    BCryptGenerateKeyPair(h, &un, 1024, 0);
    n = rsablob(g_buf[2], M_RSA_PUB, K1024, 0);
    switch (which) {
    case 0: st = BCryptGenerateKeyPair(h, NULL, 1024, 0); break;
    case 1: st = BCryptImportKeyPair(h, NULL, W_RSA_PUB, NULL, g_buf[2], n, 0); break;
    case 2: st = BCryptSignHash(k, &p256, (PUCHAR)kSha256Msg, 32, b, 128, NULL, F_PAD_PKCS1); break;
    case 3: st = BCryptSignHash(k, &p256, (PUCHAR)kSha256Msg, 32, NULL, 0, NULL, F_PAD_PKCS1); break;
    case 4: st = BCryptEncrypt(pub, (PUCHAR)kMsg, 16, NULL, NULL, 0, b, 128, NULL, F_PAD_PKCS1); break;
    case 5: st = BCryptDecrypt(k, (PUCHAR)kCtPkcs1, 128, NULL, NULL, 0, b, 128, NULL, F_PAD_PKCS1); break;
    case 6: st = BCryptExportKey(k, NULL, W_RSA_PUB, b, 20000, NULL, 0); break;
    case 7: st = BCryptSignHash(un, &p256, (PUCHAR)kSha256Msg, 32, b, 128, &cb, F_PAD_PKCS1); break;
    case 8: st = BCryptEncrypt(un, (PUCHAR)kMsg, 16, NULL, NULL, 0, b, 128, &cb, F_PAD_PKCS1); break;
    case 9: st = BCryptDecrypt(un, (PUCHAR)kCtPkcs1, 128, NULL, NULL, 0, b, 128, &cb, F_PAD_PKCS1); break;
    case 10: st = BCryptVerifySignature(un, &p256, (PUCHAR)kSha256Msg, 32, b, 128, F_PAD_PKCS1); break;
    case 11: st = BCryptExportKey(un, NULL, W_RSA_PUB, b, 20000, &cb, 0); break;
    case 12: st = BCryptDestroyKey(un); break;
    case 13: st = BCryptEncrypt(pub, (PUCHAR)kMsg, 16, &oa, NULL, 0, b, 128, NULL, F_PAD_OAEP); break;
    case 14: oa.pszAlgId = NULL; st = BCryptDecrypt(k, (PUCHAR)kCtOaepSha1, 128, &oa, NULL, 0, b, 128, &cb, F_PAD_OAEP); break;
    case 15: st = BCryptSignHash(k, &pss, (PUCHAR)kSha256Msg, 32, b, 128, NULL, F_PAD_PSS); break;
    case 16: st = BCryptEncrypt(pub, NULL, 16, NULL, NULL, 0, b, 128, &cb, F_PAD_PKCS1); break;
    case 17: st = BCryptDecrypt(k, NULL, 128, NULL, NULL, 0, b, 128, &cb, F_PAD_PKCS1); break;
    case 18: st = BCryptEncrypt(pub, (PUCHAR)kMsg, 16, NULL, NULL, 0, b, 128, &cb, F_PAD_OAEP); break;
    case 19: st = BCryptFinalizeKeyPair(pub, 0); break;
    case 20: st = BCryptFinalizeKeyPair(k, 0); break;
    case 21: st = BCryptSignHash(k, NULL, (PUCHAR)kSha256Msg, 32, b, 128, &cb, F_PAD_PSS); break;
    case 22: st = BCryptVerifySignature(pub, NULL, (PUCHAR)kSha256Msg, 32, b, 128, F_PAD_PSS); break;
    case 24: st = BCryptSignHash((BCRYPT_KEY_HANDLE)(ULONG_PTR)0x1234, &p256, (PUCHAR)kSha256Msg, 32, b, 128, &cb, F_PAD_PKCS1); break;
    case 25: oa.cbLabel = 5; st = BCryptEncrypt(pub, (PUCHAR)kMsg, 16, &oa, NULL, 0, b, 128, &cb, F_PAD_OAEP); break;
    case 26: st = BCryptSetProperty(un, L"KeyLength", NULL, 4, 0); break;
    case 23: st = BCryptImportKeyPair(h, NULL, W_RSA_PUB, &un, NULL, n, 0); break;
    }
    printf("crash%d %08lx %lu\n", which, (unsigned long)st, (unsigned long)cb);
    return 0;
}

int main(int argc, char **argv) {
    BCRYPT_ALG_HANDLE h = NULL, hs = NULL;
    unsigned i;
    if (argc > 2) return crash_case(atoi(argv[2]));
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("bits %u\n", (unsigned)(sizeof(void *) * 8));
    open_section();
    gen_section();
    BCryptOpenAlgorithmProvider(&h, L"RSA", NULL, 0);
    BCryptOpenAlgorithmProvider(&hs, L"RSA_SIGN", NULL, 0);
    for (i = 0; i < sizeof(kKeys) / sizeof(kKeys[0]); ++i) fixed_key_section(h, &kKeys[i], "fk");
    fixed_key_section(hs, K1024, "fks");
    fixed_key_section(P_RSA_ALG, K512, "fkp");
    import_errors(h);
    sign_section(h, hs);
    enc_section(h, hs);
    misc_section(h);
    extra_section(h);
    extra2_section(h, hs);
    BCryptCloseAlgorithmProvider(hs, 0);
    BCryptCloseAlgorithmProvider(h, 0);
    printf("done\n");
    return 0;
}
