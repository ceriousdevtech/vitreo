/* rtl_strings_detail_probe.c -- follow-up measurements for the ntdll Rtl
 * counted-string family (see rtl_strings_probe.c): OEM encoding, odd-length
 * comparisons, NUL-termination thresholds, GUID parse tails, UTF-8 limits,
 * console special characters, custom code page lead-byte tails, and
 * RtlIsTextUnicode parametric families.
 * Outputs: rtl_strings_detail_probe.expected (x64), .x86.expected (x86).
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef LONG NTSTATUS;
typedef struct { USHORT Length, MaximumLength; char *Buffer; } STR;
typedef struct { USHORT Length, MaximumLength; WCHAR *Buffer; } USTR;
typedef struct {
    USHORT CodePage, MaximumCharacterSize, DefaultChar, UniDefaultChar,
           TransDefaultChar, TransUniDefaultChar, DBCSCodePage;
    UCHAR LeadByte[12];
    USHORT *MultiByteTable; void *WideCharTable; USHORT *DBCSRanges, *DBCSOffsets;
} CPTABLEINFO;

#define FN(ret, name, args) typedef ret (WINAPI *name##_t) args; static name##_t p##name;
FN(NTSTATUS, RtlUnicodeToOemN, (char*, ULONG, ULONG*, const WCHAR*, ULONG))
FN(NTSTATUS, RtlUnicodeToMultiByteN, (char*, ULONG, ULONG*, const WCHAR*, ULONG))
FN(NTSTATUS, RtlUpcaseUnicodeToOemN, (char*, ULONG, ULONG*, const WCHAR*, ULONG))
FN(NTSTATUS, RtlUnicodeStringToOemString, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUnicodeStringToCountedOemString, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUpcaseUnicodeStringToOemString, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUpcaseUnicodeStringToCountedOemString, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUnicodeStringToAnsiString, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUnicodeStringToUTF8String, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUTF8StringToUnicodeString, (USTR*, STR*, BOOLEAN))
FN(ULONG, RtlUnicodeStringToOemSize, (USTR*))
FN(ULONG, RtlOemStringToUnicodeSize, (STR*))
FN(BOOLEAN, RtlEqualUnicodeString, (USTR*, USTR*, BOOLEAN))
FN(BOOLEAN, RtlPrefixUnicodeString, (USTR*, USTR*, BOOLEAN))
FN(LONG, RtlCompareUnicodeString, (USTR*, USTR*, BOOLEAN))
FN(BOOLEAN, RtlEqualString, (STR*, STR*, BOOLEAN))
FN(void, RtlCopyUnicodeString, (USTR*, USTR*))
FN(NTSTATUS, RtlAppendUnicodeStringToString, (USTR*, USTR*))
FN(NTSTATUS, RtlAppendUnicodeToString, (USTR*, const WCHAR*))
FN(NTSTATUS, RtlGUIDFromString, (USTR*, GUID*))
FN(NTSTATUS, RtlUnicodeStringToInteger, (USTR*, ULONG, ULONG*))
FN(BOOLEAN, RtlCreateUnicodeStringFromAsciiz, (USTR*, const char*))
FN(void, RtlFreeUnicodeString, (USTR*))
FN(void, RtlFreeAnsiString, (STR*))
FN(NTSTATUS, RtlConsoleMultiByteToUnicodeN, (WCHAR*, ULONG, ULONG*, const char*, ULONG, ULONG*))
FN(NTSTATUS, RtlCustomCPToUnicodeN, (CPTABLEINFO*, WCHAR*, ULONG, ULONG*, const char*, ULONG))
FN(NTSTATUS, RtlUnicodeToCustomCPN, (CPTABLEINFO*, char*, ULONG, ULONG*, const WCHAR*, ULONG))
FN(BOOLEAN, RtlIsTextUnicode, (const void*, INT, INT*))
FN(NTSTATUS, RtlDowncaseUnicodeString, (USTR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUpcaseUnicodeString, (USTR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlOemStringToUnicodeString, (USTR*, STR*, BOOLEAN))
FN(NTSTATUS, RtlMultiByteToUnicodeN, (WCHAR*, ULONG, ULONG*, const char*, ULONG))
FN(NTSTATUS, RtlOemToUnicodeN, (WCHAR*, ULONG, ULONG*, const char*, ULONG))

static void load(void) {
    HMODULE h = GetModuleHandleA("ntdll.dll");
#define L(n) p##n = (n##_t)GetProcAddress(h, #n); if (!p##n) printf("missing %s\n", #n);
    L(RtlUnicodeToOemN) L(RtlUnicodeToMultiByteN) L(RtlUpcaseUnicodeToOemN) L(RtlUnicodeStringToOemString)
    L(RtlUnicodeStringToCountedOemString) L(RtlUpcaseUnicodeStringToOemString) L(RtlUpcaseUnicodeStringToCountedOemString)
    L(RtlUnicodeStringToAnsiString) L(RtlUnicodeStringToUTF8String) L(RtlUTF8StringToUnicodeString)
    L(RtlUnicodeStringToOemSize) L(RtlOemStringToUnicodeSize) L(RtlEqualUnicodeString) L(RtlPrefixUnicodeString)
    L(RtlCompareUnicodeString) L(RtlEqualString) L(RtlCopyUnicodeString) L(RtlAppendUnicodeStringToString)
    L(RtlAppendUnicodeToString) L(RtlGUIDFromString) L(RtlUnicodeStringToInteger) L(RtlCreateUnicodeStringFromAsciiz)
    L(RtlFreeUnicodeString) L(RtlFreeAnsiString) L(RtlConsoleMultiByteToUnicodeN) L(RtlCustomCPToUnicodeN)
    L(RtlUnicodeToCustomCPN) L(RtlIsTextUnicode) L(RtlDowncaseUnicodeString) L(RtlUpcaseUnicodeString)
    L(RtlOemStringToUnicodeString) L(RtlMultiByteToUnicodeN) L(RtlOemToUnicodeN)
#undef L
}
static void hex(const void *p, unsigned n) { const unsigned char *b = p; for (unsigned i = 0; i < n; ++i) printf("%02x", b[i]); }
static USTR mku(const WCHAR *t, int bytes) { USTR s; s.Buffer = (WCHAR*)t; s.Length = (USHORT)(bytes < 0 ? wcslen(t) * 2 : (size_t)bytes); s.MaximumLength = s.Length; return s; }
static unsigned char g_buf[512];
static WCHAR g_wbuf[512];

static void oem_tests(void) {
    const WCHAR *w[] = {L"Ç", L"░", L"é", L"É", L"?", L"a?b", L"Ā", L"α", L"¥", L"€", L"ƒ", L"ÿ"};
    for (int i = 0; i < 12; ++i) {
        ULONG n = 0; NTSTATUS st; USTR u = mku(w[i], -1); STR a;
        memset(g_buf, 0xcc, 8); st = pRtlUnicodeToOemN((char*)g_buf, 8, &n, w[i], u.Length); printf("UToOemN %d st=%08lx n=%lu d=", i, st, n); hex(g_buf, 4);
        memset(g_buf, 0xcc, 8); st = pRtlUnicodeToMultiByteN((char*)g_buf, 8, &n, w[i], u.Length); printf(" | UToMBN st=%08lx d=", st); hex(g_buf, 4);
        memset(g_buf, 0xcc, 8); st = pRtlUpcaseUnicodeToOemN((char*)g_buf, 8, &n, w[i], u.Length); printf(" | UpUToOemN st=%08lx d=", st); hex(g_buf, 4); printf("\n");
        a.Buffer = (char*)g_buf; a.Length = 0x1111; a.MaximumLength = 8; memset(g_buf, 0xcc, 8); st = pRtlUnicodeStringToOemString(&a, &u, FALSE); printf("  UToOem st=%08lx L=%u d=", st, a.Length); hex(g_buf, 4);
        a.Buffer = (char*)g_buf; a.Length = 0x1111; a.MaximumLength = 8; memset(g_buf, 0xcc, 8); st = pRtlUnicodeStringToCountedOemString(&a, &u, FALSE); printf(" | UToCOem st=%08lx L=%u d=", st, a.Length); hex(g_buf, 4);
        a.Buffer = (char*)g_buf; a.Length = 0x1111; a.MaximumLength = 8; memset(g_buf, 0xcc, 8); st = pRtlUpcaseUnicodeStringToOemString(&a, &u, FALSE); printf(" | UpUToOem st=%08lx L=%u d=", st, a.Length); hex(g_buf, 4);
        a.Buffer = (char*)g_buf; a.Length = 0x1111; a.MaximumLength = 8; memset(g_buf, 0xcc, 8); st = pRtlUpcaseUnicodeStringToCountedOemString(&a, &u, FALSE); printf(" | UpUToCOem st=%08lx L=%u d=", st, a.Length); hex(g_buf, 4);
        printf(" | OemSize=%lu\n", pRtlUnicodeStringToOemSize(&u));
    }
    /* OEM string with 437 bytes back to Unicode, and the size */
    { STR a; a.Buffer = "\x80\xb0\xe9"; a.Length = 3; a.MaximumLength = 3; USTR u; u.Buffer = g_wbuf; u.MaximumLength = 20; u.Length = 0;
      NTSTATUS st = pRtlOemStringToUnicodeString(&u, &a, FALSE); printf("OemToU 437 st=%08lx L=%u d=", st, u.Length); hex(g_wbuf, 8); printf(" size=%lu\n", pRtlOemStringToUnicodeSize(&a)); }
    /* truncation of the N functions with exact fit */
    { ULONG n; NTSTATUS st = pRtlOemToUnicodeN(g_wbuf, 6, &n, "abc", 3); printf("OemToUN exact st=%08lx n=%lu\n", st, n);
      st = pRtlMultiByteToUnicodeN(g_wbuf, 6, &n, "abc", 3); printf("MBToUN exact st=%08lx n=%lu\n", st, n);
      st = pRtlUnicodeToOemN((char*)g_buf, 3, &n, L"abc", 6); printf("UToOemN exact st=%08lx n=%lu\n", st, n);
      st = pRtlUnicodeToOemN((char*)g_buf, 3, &n, L"abcd", 7); printf("UToOemN odd st=%08lx n=%lu\n", st, n);
      st = pRtlOemToUnicodeN(g_wbuf, 7, &n, "abc", 3); printf("OemToUN oddcap st=%08lx n=%lu\n", st, n); }
}

static void cmp_tests(void) {
    USTR a = mku(L"abţ", 5), b = mku(L"abɣ", 5);
    printf("EqU oddhi eq=%d pre=%d cmp=%ld\n", pRtlEqualUnicodeString(&a, &b, 0), pRtlPrefixUnicodeString(&a, &b, 0), pRtlCompareUnicodeString(&a, &b, 0));
    printf("EqU oddhi ci eq=%d pre=%d cmp=%ld\n", pRtlEqualUnicodeString(&a, &b, 1), pRtlPrefixUnicodeString(&a, &b, 1), pRtlCompareUnicodeString(&a, &b, 1));
    USTR c = mku(L"abc", 5), d = mku(L"abd", 5);
    printf("EqU odd ci eq=%d pre=%d\n", pRtlEqualUnicodeString(&c, &d, 1), pRtlPrefixUnicodeString(&c, &d, 1));
    USTR e = mku(L"abC", 5), f = mku(L"abc", 5);
    printf("EqU oddcase eq0=%d eq1=%d pre0=%d pre1=%d\n", pRtlEqualUnicodeString(&e, &f, 0), pRtlEqualUnicodeString(&e, &f, 1), pRtlPrefixUnicodeString(&e, &f, 0), pRtlPrefixUnicodeString(&e, &f, 1));
    USTR g = mku(L"ab", 3), h = mku(L"abc", 6);
    printf("PreU odd1 pre=%d\n", pRtlPrefixUnicodeString(&g, &h, 0));
    USTR i2 = mku(L"abţ", 5), j = mku(L"abɣ", 6);
    printf("PreU oddhi2 pre=%d\n", pRtlPrefixUnicodeString(&i2, &j, 0));
    STR s1 = {3, 3, "abc"}, s2 = {3, 3, "ABC"}; printf("EqStr ci=%d cs=%d\n", pRtlEqualString(&s1, &s2, 1), pRtlEqualString(&s1, &s2, 0));
    STR s3 = {1, 1, "\xe9"}, s4 = {1, 1, "\xc9"}; printf("EqStr e9 ci=%d\n", pRtlEqualString(&s3, &s4, 1));
}

static void nul_tests(void) {
    USTR src = mku(L"hello", 10), d;
    const USHORT m[] = {10, 11, 12, 13};
    for (int k = 0; k < 4; ++k) {
        memset(g_wbuf, 0xcc, 32); d.Buffer = g_wbuf; d.Length = 0; d.MaximumLength = m[k]; pRtlCopyUnicodeString(&d, &src);
        printf("CopyU M=%u L=%u d=", m[k], d.Length); hex(g_wbuf, 14); printf("\n");
        USTR c = mku(L"cde", 6); memset(g_wbuf, 0xcc, 32); memcpy(g_wbuf, L"ab", 4); d.Length = 4; d.MaximumLength = m[k];
        NTSTATUS st = pRtlAppendUnicodeStringToString(&d, &c); printf("AppendUStr M=%u st=%08lx L=%u d=", m[k], st, d.Length); hex(g_wbuf, 14); printf("\n");
        memset(g_wbuf, 0xcc, 32); memcpy(g_wbuf, L"ab", 4); d.Length = 4; d.MaximumLength = m[k];
        st = pRtlAppendUnicodeToString(&d, L"cde"); printf("AppendU M=%u st=%08lx L=%u d=", m[k], st, d.Length); hex(g_wbuf, 14); printf("\n");
    }
    { USTR o = mku(L"cde", 5); memset(g_wbuf, 0xcc, 32); memcpy(g_wbuf, L"ab", 4); d.Length = 4; d.MaximumLength = 10;
      NTSTATUS st = pRtlAppendUnicodeStringToString(&d, &o); printf("AppendUStr oddsrc M=10 st=%08lx L=%u d=", st, d.Length); hex(g_wbuf, 14); printf("\n");
      memset(g_wbuf, 0xcc, 32); memcpy(g_wbuf, L"ab", 4); d.Length = 4; d.MaximumLength = 9;
      st = pRtlAppendUnicodeStringToString(&d, &o); printf("AppendUStr oddsrc M=9 st=%08lx L=%u d=", st, d.Length); hex(g_wbuf, 14); printf("\n"); }
    { USTR o = mku(L"hello", 9); memset(g_wbuf, 0xcc, 32); d.Buffer = g_wbuf; d.Length = 0; d.MaximumLength = 10; pRtlCopyUnicodeString(&d, &o);
      printf("CopyU oddsrc M=10 L=%u d=", d.Length); hex(g_wbuf, 14); printf("\n");
      memset(g_wbuf, 0xcc, 32); d.Length = 0; d.MaximumLength = 11; pRtlCopyUnicodeString(&d, &o); printf("CopyU oddsrc M=11 L=%u d=", d.Length); hex(g_wbuf, 14); printf("\n"); }
    { USTR o = mku(L"hello", 10); memset(g_wbuf, 0xcc, 32); d.Buffer = g_wbuf; d.Length = 0; d.MaximumLength = 9; pRtlCopyUnicodeString(&d, &o);
      printf("CopyU M=9 L=%u d=", d.Length); hex(g_wbuf, 14); printf("\n"); }
    { USTR u; memset(&u, 0xcc, sizeof u); BOOLEAN r = pRtlCreateUnicodeStringFromAsciiz(&u, NULL);
      printf("CreateUA null r=%d L=%u M=%u buf=%d", r, u.Length, u.MaximumLength, u.Buffer != NULL);
      if (r && u.Buffer) { printf(" size=%u d=", (unsigned)HeapSize(GetProcessHeap(), 0, u.Buffer)); hex(u.Buffer, u.MaximumLength); pRtlFreeUnicodeString(&u); } printf("\n"); }
    { USTR s = mku(L"", 0), d2; memset(&d2, 0xcc, sizeof d2); NTSTATUS st = pRtlDowncaseUnicodeString(&d2, &s, TRUE);
      printf("DowncaseU empty st=%08lx L=%u M=%u buf=%d\n", st, d2.Length, d2.MaximumLength, d2.Buffer != NULL); if (st >= 0 && d2.Buffer) pRtlFreeUnicodeString(&d2);
      USTR n2 = {0, 0, NULL}; memset(&d2, 0xcc, sizeof d2); st = pRtlUpcaseUnicodeString(&d2, &n2, TRUE);
      printf("UpcaseU nullbuf st=%08lx L=%u M=%u buf=%d\n", st, d2.Length, d2.MaximumLength, d2.Buffer != NULL); if (st >= 0 && d2.Buffer) pRtlFreeUnicodeString(&d2); }
}

static void guid_tests(void) {
    WCHAR w[48]; GUID g; NTSTATUS st;
    struct { const WCHAR *s; int extra; WCHAR e1, e2; } c[] = {
        {L"{01234567-89ab-CDEF-0123-456789ABCDEF}", 2, 0, L'x'}, {L"{01234567-89ab-CDEF-0123-456789ABCDEF}", 2, 0, 0},
        {L"{01234567-89ab-CDEF-0123-456789ABCDEF}", 2, L'x', 0}, {L"{1234567-89ab-CDEF-0123-456789ABCDEF0}", 0, 0, 0},
        {L"{01234567-89aX-CDEF-0123-456789ABCDEF}", 0, 0, 0}, {L"{01234567-89ab-CDEX-0123-456789ABCDEF}", 0, 0, 0},
        {L"{01234567-89ab-CDEF-012X-456789ABCDEF}", 0, 0, 0}, {L"{01234567-89ab-CDEF-0123-456789ABCDEX}", 0, 0, 0},
        {L"{01234567 89ab-CDEF-0123-456789ABCDEF}", 0, 0, 0}, {L"{01234567-89ab-CDEF-0123-456789ABCDEF}", 1, L'}', 0},
        {L"{0x234567-89ab-CDEF-0123-456789ABCDEF}", 0, 0, 0}};
    for (int i = 0; i < 11; ++i) {
        int n = (int)wcslen(c[i].s); memcpy(w, c[i].s, n * 2); w[n] = c[i].e1; w[n + 1] = c[i].e2; w[n + 2] = 0;
        USTR u; u.Buffer = w; u.Length = (USHORT)((n + c[i].extra) * 2); u.MaximumLength = u.Length;
        memset(&g, 0xcc, sizeof g); st = pRtlGUIDFromString(&u, &g); printf("GUIDFromStr %d st=%08lx g=", i, st); hex(&g, 16); printf("\n");
    }
}

static void utf8_tests(void) {
    static WCHAR w[0x8000]; for (int i = 0; i < 0x7fff; ++i) w[i] = 0x20ac;
    USTR u; u.Buffer = w; STR a; NTSTATUS st;
    const USHORT lens[] = {0xfffe, 2 * 21845, 2 * 21844};
    for (int k = 0; k < 3; ++k) { u.Length = u.MaximumLength = lens[k]; memset(&a, 0xcc, sizeof a); st = pRtlUnicodeStringToUTF8String(&a, &u, TRUE);
        printf("UToUTF8 euro len=%u st=%08lx L=%u M=%u buf=%d\n", lens[k], st, a.Length, a.MaximumLength, a.Buffer != NULL && a.Buffer != (char*)(UINT_PTR)-0x33333334); if (st >= 0) pRtlFreeAnsiString(&a); }
    { u.Length = u.MaximumLength = 2 * 21845; a.Buffer = (char*)HeapAlloc(GetProcessHeap(), 0, 0x10000); a.MaximumLength = 0xffff; a.Length = 0x1111;
      st = pRtlUnicodeStringToUTF8String(&a, &u, FALSE); printf("UToUTF8 euro noalloc M=ffff st=%08lx L=%u\n", st, a.Length);
      u.Length = u.MaximumLength = 2 * 21844; st = pRtlUnicodeStringToUTF8String(&a, &u, FALSE); printf("UToUTF8 euro noalloc 21844 M=ffff st=%08lx L=%u\n", st, a.Length);
      HeapFree(GetProcessHeap(), 0, a.Buffer); }
    { static char b[0x10000]; memset(b, 'a', sizeof b); STR s; s.Buffer = b; USTR o;
      const USHORT al[] = {0x7ffe, 0x7fff, 0xffff};
      for (int k = 0; k < 3; ++k) { s.Length = s.MaximumLength = al[k]; memset(&o, 0xcc, sizeof o); st = pRtlUTF8StringToUnicodeString(&o, &s, TRUE);
        printf("UTF8ToU len=%u st=%08lx L=%u M=%u\n", al[k], st, o.Length, o.MaximumLength); if (st >= 0) pRtlFreeUnicodeString(&o); }
      for (int i = 0; i < 0x7ffe * 3; i += 3) { b[i] = (char)0xe2; b[i + 1] = (char)0x82; b[i + 2] = (char)0xac; }
      s.Length = s.MaximumLength = 0xfffc; memset(&o, 0xcc, sizeof o); st = pRtlUTF8StringToUnicodeString(&o, &s, TRUE);
      printf("UTF8ToU euro len=fffc st=%08lx L=%u M=%u\n", st, o.Length, o.MaximumLength); if (st >= 0) pRtlFreeUnicodeString(&o); }
}

static void misc_tests(void) {
    ULONG v; NTSTATUS st; USTR u;
    u = mku(L"1", 1); v = 0xdead; st = pRtlUnicodeStringToInteger(&u, 0, &v); printf("UStrToInt L1 st=%08lx v=%lx\n", st, v);
    u = mku(L"  ", 4); v = 0xdead; st = pRtlUnicodeStringToInteger(&u, 0, &v); printf("UStrToInt spaces st=%08lx v=%lx\n", st, v);
    u = mku(L"12", 4); v = 0xdead; st = pRtlUnicodeStringToInteger(&u, 3, &v); printf("UStrToInt base3 st=%08lx v=%lx\n", st, v);
    u = mku(L"", 0); v = 0xdead; st = pRtlUnicodeStringToInteger(&u, 3, &v); printf("UStrToInt empty base3 st=%08lx v=%lx\n", st, v);
    u = mku(L"0x", 4); v = 0xdead; st = pRtlUnicodeStringToInteger(&u, 0, &v); printf("UStrToInt 0x st=%08lx v=%lx\n", st, v);
    /* console special char: which single bytes set it */
    printf("ConsoleSpecial:");
    for (int b = 0; b < 256; ++b) { char c = (char)b; ULONG sp = 0xbeef, n; WCHAR o[2]; pRtlConsoleMultiByteToUnicodeN(o, 4, &n, &c, 1, &sp); if (sp != 0) printf(" %02x=%lx", b, sp); }
    printf("\n");
    { ULONG sp = 0xbeef, n; WCHAR o[8]; NTSTATUS s2 = pRtlConsoleMultiByteToUnicodeN(o, 4, &n, "a\x01" "bc", 4, &sp); printf("Console trunc st=%08lx n=%lu sp=%lx\n", s2, n, sp);
      sp = 0xbeef; s2 = pRtlConsoleMultiByteToUnicodeN(o, 4, &n, "ab\x01" "c", 4, &sp); printf("Console trunc2 st=%08lx n=%lu sp=%lx\n", s2, n, sp); }
}

static void customcp_tests(void) {
    /* synthetic DBCS: lead bytes 0x81; trail table maps 0x40+t -> 0x4e00+t */
    static USHORT mb[256], offs[256 + 256], wc[65536];
    for (int i = 0; i < 256; ++i) mb[i] = (USHORT)i;
    mb[0x81] = 0;
    memset(offs, 0, sizeof offs); offs[0x81] = 256; for (int t = 0; t < 256; ++t) offs[256 + t] = (USHORT)(t >= 0x40 ? 0x4e00 + t : 0x30fb);
    for (int i = 0; i < 65536; ++i) wc[i] = '?';
    for (int i = 0; i < 0x80; ++i) wc[i] = (USHORT)i;
    for (int t = 0x40; t < 256; ++t) wc[0x4e00 + t] = (USHORT)(0x8100 | t);
    CPTABLEINFO s; memset(&s, 0, sizeof s); s.CodePage = 9998; s.MaximumCharacterSize = 2; s.DefaultChar = '?'; s.UniDefaultChar = 0x30fb;
    s.TransDefaultChar = '?'; s.TransUniDefaultChar = 0x30fb; s.DBCSCodePage = 1; s.LeadByte[0] = 0x81; s.LeadByte[1] = 0x81;
    s.MultiByteTable = mb; s.WideCharTable = wc; s.DBCSRanges = NULL; s.DBCSOffsets = offs;
    ULONG n; NTSTATUS st;
    const char in[] = "a\x81\x41\x81\x42";
    memset(g_wbuf, 0xcc, 16); n = 0xdead; st = pRtlCustomCPToUnicodeN(&s, g_wbuf, 16, &n, in, 5); printf("DbcsToUN full st=%08lx n=%lu d=", st, n); hex(g_wbuf, 10); printf("\n");
    memset(g_wbuf, 0xcc, 16); n = 0xdead; st = pRtlCustomCPToUnicodeN(&s, g_wbuf, 16, &n, in, 4); printf("DbcsToUN loneLead st=%08lx n=%lu d=", st, n); hex(g_wbuf, 10); printf("\n");
    memset(g_wbuf, 0xcc, 16); n = 0xdead; st = pRtlCustomCPToUnicodeN(&s, g_wbuf, 16, &n, "\x81\x10", 2); printf("DbcsToUN lowtrail st=%08lx n=%lu d=", st, n); hex(g_wbuf, 6); printf("\n");
    memset(g_wbuf, 0xcc, 16); n = 0xdead; st = pRtlCustomCPToUnicodeN(&s, g_wbuf, 16, &n, "\x81", 1); printf("DbcsToUN onlyLead st=%08lx n=%lu d=", st, n); hex(g_wbuf, 6); printf("\n");
    memset(g_wbuf, 0xcc, 16); n = 0xdead; st = pRtlCustomCPToUnicodeN(&s, g_wbuf, 4, &n, in, 5); printf("DbcsToUN cap4 st=%08lx n=%lu d=", st, n); hex(g_wbuf, 10); printf("\n");
    const WCHAR win[] = {'a', 0x4e41, 0x4e42, 0x1234, 'b', 0};
    memset(g_buf, 0xcc, 16); n = 0xdead; st = pRtlUnicodeToCustomCPN(&s, (char*)g_buf, 16, &n, win, 10); printf("UToDbcs full st=%08lx n=%lu d=", st, n); hex(g_buf, 10); printf("\n");
    memset(g_buf, 0xcc, 16); n = 0xdead; st = pRtlUnicodeToCustomCPN(&s, (char*)g_buf, 2, &n, win, 10); printf("UToDbcs cap2 st=%08lx n=%lu d=", st, n); hex(g_buf, 10); printf("\n");
    memset(g_buf, 0xcc, 16); n = 0xdead; st = pRtlUnicodeToCustomCPN(&s, (char*)g_buf, 4, &n, win, 10); printf("UToDbcs cap4 st=%08lx n=%lu d=", st, n); hex(g_buf, 10); printf("\n");
    memset(g_buf, 0xcc, 16); n = 0xdead; st = pRtlUnicodeToCustomCPN(&s, (char*)g_buf, 0, &n, win, 10); printf("UToDbcs cap0 st=%08lx n=%lu\n", st, n);
    /* LeadByte[] vs DBCSOffsets: which decides lead-ness */
    s.LeadByte[0] = 0; s.LeadByte[1] = 0;
    memset(g_wbuf, 0xcc, 16); n = 0xdead; st = pRtlCustomCPToUnicodeN(&s, g_wbuf, 16, &n, in, 5); printf("DbcsToUN noLeadRange st=%08lx n=%lu d=", st, n); hex(g_wbuf, 10); printf("\n");
}

static unsigned lcg = 12345;
static unsigned rnd(void) { lcg = lcg * 1103515245u + 12345u; return (lcg >> 16) & 0xffff; }
static void itu(const char *tag, const void *b, int n) {
    int all = 0xffff; BOOLEAN r = pRtlIsTextUnicode(b, n, &all);
    printf("%s r=%d m=%04x\n", tag, r, all);
}
static void istext_tests(void) {
    WCHAR w[300]; char tag[64];
    const int hs[] = {0x00, 0x01, 0x04, 0x30, 0x4e, 0x80, 0xff};
    const int ss[] = {0, 1, 3, 7, 13, 37};
    for (int a = 0; a < 7; ++a) for (int b = 0; b < 6; ++b) {
        for (int i = 0; i < 32; ++i) w[i] = (WCHAR)((hs[a] << 8) | ((0x41 + i * ss[b]) & 0xff));
        sprintf(tag, "F1 h=%02x s=%d", hs[a], ss[b]); itu(tag, w, 64);
    }
    for (int a = 0; a < 7; ++a) for (int b = 0; b < 6; ++b) {
        for (int i = 0; i < 32; ++i) w[i] = (WCHAR)((((0x41 + i * ss[b]) & 0xff) << 8) | hs[a]);
        sprintf(tag, "F2 l=%02x s=%d", hs[a], ss[b]); itu(tag, w, 64);
    }
    const int masks[] = {0x00, 0x01, 0x03, 0x07, 0x0f, 0x1f, 0x3f, 0x7f, 0xff};
    for (int k = 0; k < 9; ++k) for (int rep = 0; rep < 3; ++rep) {
        for (int i = 0; i < 32; ++i) { unsigned r = rnd(); w[i] = (WCHAR)((((r >> 8) & masks[k]) << 8) | (r & 0xff)); }
        sprintf(tag, "F3 mask=%02x rep=%d", masks[k], rep); itu(tag, w, 64);
    }
    for (int k = 0; k < 9; ++k) for (int rep = 0; rep < 2; ++rep) {
        for (int i = 0; i < 32; ++i) { unsigned r = rnd(); w[i] = (WCHAR)((((r >> 8) & 0xff) << 8) | (r & masks[k])); }
        sprintf(tag, "F3r mask=%02x rep=%d", masks[k], rep); itu(tag, w, 64);
    }
    const int cs[] = {0x01, 0x09, 0x0a, 0x0d, 0x1f, 0x20, 0x21, 0x41, 0x61, 0x70, 0x71, 0x7a, 0x7e, 0x7f, 0x80, 0xff, 0x100, 0x3000, 0x2000, 0x0d00, 0xa0};
    const int ls[] = {2, 3, 4, 8, 16, 32};
    for (int a = 0; a < 21; ++a) for (int b = 0; b < 6; ++b) {
        for (int i = 0; i < ls[b]; ++i) w[i] = (WCHAR)cs[a];
        sprintf(tag, "F4 c=%04x n=%d", cs[a], ls[b]); itu(tag, w, ls[b] * 2);
    }
    for (int k = 2; k <= 40; ++k) { for (int i = 0; i < k; ++i) w[i] = (WCHAR)('a' + i % 26); sprintf(tag, "F5 seq%d", k); itu(tag, w, k * 2); }
    for (int k = 2; k <= 40; ++k) { for (int i = 0; i < k; ++i) w[i] = (WCHAR)('a' + (i * 7) % 26); sprintf(tag, "F5 jump%d", k); itu(tag, w, k * 2); }
    for (int k = 2; k <= 20; ++k) { for (int i = 0; i < k; ++i) w[i] = (WCHAR)(i % 2 ? 'a' : 'z'); sprintf(tag, "F5 az%d", k); itu(tag, w, k * 2); }
    for (int k = 2; k <= 20; ++k) { for (int i = 0; i < k; ++i) w[i] = (WCHAR)(i % 2 ? 'a' : 'b'); sprintf(tag, "F5 ab%d", k); itu(tag, w, k * 2); }
    for (int n = 3; n <= 12; ++n) { for (int i = 0; i < 8; ++i) w[i] = 'a'; sprintf(tag, "F6 n=%d", n); itu(tag, w, n); }
    /* single-position variants on an ASCII16 base */
    const int vs[] = {0x0000, 0x00ff, 0x0100, 0x0a0d, 0x0d0a, 0xfffe, 0xffff, 0xfeff, 0x3000, 0x2000, 0x0900, 0x0a00, 0x0d00, 0x000d, 0x0009, 0x000a, 0xd800, 0xdc00};
    for (int a = 0; a < 18; ++a) for (int pos = 0; pos < 3; ++pos) {
        for (int i = 0; i < 16; ++i) w[i] = (WCHAR)('a' + i);
        w[pos == 0 ? 0 : pos == 1 ? 8 : 15] = (WCHAR)vs[a];
        sprintf(tag, "F7 v=%04x pos=%d", vs[a], pos); itu(tag, w, 32);
    }
    /* scan window: text then binary at increasing offsets */
    for (int cut = 4; cut <= 200; cut += 4) {
        for (int i = 0; i < 300; ++i) w[i] = i < cut ? (WCHAR)('a' + i % 26) : (WCHAR)(0x8000 | (rnd() & 0x7fff));
        sprintf(tag, "F8 cut=%d", cut); itu(tag, w, 600);
    }
    for (int cut = 4; cut <= 200; cut += 4) {
        for (int i = 0; i < 300; ++i) w[i] = i < cut ? (WCHAR)(0x8000 | (rnd() & 0x7fff)) : (WCHAR)('a' + i % 26);
        sprintf(tag, "F9 cut=%d", cut); itu(tag, w, 600);
    }
    /* signature combos */
    { WCHAR x[8] = {0xfeff, 'a', 'b', 0}; itu("F10 bom_ab", x, 6); x[0] = 0xfffe; itu("F10 rbom_ab", x, 6); x[0] = 0xfeff; itu("F10 bom_a_odd", x, 5); itu("F10 bom_3", x, 3); }
    /* per-flag returns for a mixed case */
    { for (int i = 0; i < 16; ++i) w[i] = (WCHAR)('a' + i); w[3] = 0x0d00; w[5] = ' ';
      for (int bit = 0; bit < 16; ++bit) { int m = 1 << bit; BOOLEAN r = pRtlIsTextUnicode(w, 32, &m); printf("F11 bit=%x r=%d m=%x\n", 1 << bit, r, m); }
      int m = 0x0007; BOOLEAN r = pRtlIsTextUnicode(w, 32, &m); printf("F11 m7 r=%d m=%x\n", r, m);
      m = 0x0f0f; r = pRtlIsTextUnicode(w, 32, &m); printf("F11 m0f0f r=%d m=%x\n", r, m);
      m = 0x00f0; r = pRtlIsTextUnicode(w, 32, &m); printf("F11 mf0 r=%d m=%x\n", r, m); }
}

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    load();
    printf("ptr=%u\n", (unsigned)sizeof(void*));
    oem_tests(); cmp_tests(); nul_tests(); guid_tests(); utf8_tests(); misc_tests(); customcp_tests(); istext_tests();
    printf("done\n");
    return 0;
}
