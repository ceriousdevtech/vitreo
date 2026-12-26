/* rtl_strings_probe.c -- ntdll's Rtl counted-string family, measured on
 * Windows (x64: x86_64-w64-mingw32-gcc -O0 -static; x86: i686-w64-mingw32-gcc).
 * Outputs: rtl_strings_probe.expected (x64), rtl_strings_probe.x86.expected.
 * "fault N" runs one NULL-pointer case in a child process; the parent prints
 * the child's exit code (0xC0000005 = access violation, else the return).
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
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
FN(void, RtlInitString, (STR*, const char*))
FN(void, RtlInitAnsiString, (STR*, const char*))
FN(void, RtlInitUTF8String, (STR*, const char*))
FN(NTSTATUS, RtlInitStringEx, (STR*, const char*))
FN(NTSTATUS, RtlInitAnsiStringEx, (STR*, const char*))
FN(NTSTATUS, RtlInitUTF8StringEx, (STR*, const char*))
FN(NTSTATUS, RtlInitUnicodeStringEx, (USTR*, const WCHAR*))
FN(WCHAR, RtlAnsiCharToUnicodeChar, (UCHAR**))
FN(CHAR, RtlUpperChar, (CHAR))
FN(WCHAR, RtlUpcaseUnicodeChar, (WCHAR))
FN(WCHAR, RtlDowncaseUnicodeChar, (WCHAR))
FN(ULONG, RtlAnsiStringToUnicodeSize, (STR*))
FN(ULONG, RtlxAnsiStringToUnicodeSize, (STR*))
FN(ULONG, RtlOemStringToUnicodeSize, (STR*))
FN(ULONG, RtlxOemStringToUnicodeSize, (STR*))
FN(ULONG, RtlUnicodeStringToAnsiSize, (USTR*))
FN(ULONG, RtlxUnicodeStringToAnsiSize, (USTR*))
FN(ULONG, RtlUnicodeStringToOemSize, (USTR*))
FN(ULONG, RtlxUnicodeStringToOemSize, (USTR*))
FN(NTSTATUS, RtlMultiByteToUnicodeSize, (ULONG*, const char*, ULONG))
FN(NTSTATUS, RtlUnicodeToMultiByteSize, (ULONG*, const WCHAR*, ULONG))
FN(NTSTATUS, RtlMultiByteToUnicodeN, (WCHAR*, ULONG, ULONG*, const char*, ULONG))
FN(NTSTATUS, RtlOemToUnicodeN, (WCHAR*, ULONG, ULONG*, const char*, ULONG))
FN(NTSTATUS, RtlConsoleMultiByteToUnicodeN, (WCHAR*, ULONG, ULONG*, const char*, ULONG, ULONG*))
FN(NTSTATUS, RtlUnicodeToMultiByteN, (char*, ULONG, ULONG*, const WCHAR*, ULONG))
FN(NTSTATUS, RtlUnicodeToOemN, (char*, ULONG, ULONG*, const WCHAR*, ULONG))
FN(NTSTATUS, RtlUpcaseUnicodeToMultiByteN, (char*, ULONG, ULONG*, const WCHAR*, ULONG))
FN(NTSTATUS, RtlUpcaseUnicodeToOemN, (char*, ULONG, ULONG*, const WCHAR*, ULONG))
FN(NTSTATUS, RtlUnicodeToUTF8N, (char*, ULONG, ULONG*, const WCHAR*, ULONG))
FN(NTSTATUS, RtlCustomCPToUnicodeN, (CPTABLEINFO*, WCHAR*, ULONG, ULONG*, const char*, ULONG))
FN(NTSTATUS, RtlUnicodeToCustomCPN, (CPTABLEINFO*, char*, ULONG, ULONG*, const WCHAR*, ULONG))
FN(NTSTATUS, RtlUpcaseUnicodeToCustomCPN, (CPTABLEINFO*, char*, ULONG, ULONG*, const WCHAR*, ULONG))
FN(void, RtlInitCodePageTable, (USHORT*, CPTABLEINFO*))
FN(NTSTATUS, RtlAnsiStringToUnicodeString, (USTR*, STR*, BOOLEAN))
FN(NTSTATUS, RtlOemStringToUnicodeString, (USTR*, STR*, BOOLEAN))
FN(NTSTATUS, RtlUTF8StringToUnicodeString, (USTR*, STR*, BOOLEAN))
FN(NTSTATUS, RtlUnicodeStringToAnsiString, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUnicodeStringToOemString, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUnicodeStringToCountedOemString, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUnicodeStringToUTF8String, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUpcaseUnicodeStringToAnsiString, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUpcaseUnicodeStringToOemString, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUpcaseUnicodeStringToCountedOemString, (STR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlUpcaseUnicodeString, (USTR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlDowncaseUnicodeString, (USTR*, USTR*, BOOLEAN))
FN(void, RtlFreeAnsiString, (STR*))
FN(void, RtlFreeOemString, (STR*))
FN(void, RtlFreeUTF8String, (STR*))
FN(void, RtlFreeUnicodeString, (USTR*))
FN(LONG, RtlCompareString, (STR*, STR*, BOOLEAN))
FN(LONG, RtlCompareUnicodeString, (USTR*, USTR*, BOOLEAN))
FN(LONG, RtlCompareUnicodeStrings, (const WCHAR*, SIZE_T, const WCHAR*, SIZE_T, BOOLEAN))
FN(BOOLEAN, RtlEqualString, (STR*, STR*, BOOLEAN))
FN(BOOLEAN, RtlEqualUnicodeString, (USTR*, USTR*, BOOLEAN))
FN(BOOLEAN, RtlPrefixString, (STR*, STR*, BOOLEAN))
FN(BOOLEAN, RtlPrefixUnicodeString, (USTR*, USTR*, BOOLEAN))
FN(void, RtlCopyString, (STR*, STR*))
FN(void, RtlCopyUnicodeString, (USTR*, USTR*))
FN(NTSTATUS, RtlAppendStringToString, (STR*, STR*))
FN(NTSTATUS, RtlAppendUnicodeStringToString, (USTR*, USTR*))
FN(NTSTATUS, RtlAppendAsciizToString, (STR*, const char*))
FN(NTSTATUS, RtlAppendUnicodeToString, (USTR*, const WCHAR*))
FN(void, RtlUpperString, (STR*, STR*))
FN(BOOLEAN, RtlCreateUnicodeString, (USTR*, const WCHAR*))
FN(BOOLEAN, RtlCreateUnicodeStringFromAsciiz, (USTR*, const char*))
FN(NTSTATUS, RtlDuplicateUnicodeString, (ULONG, USTR*, USTR*))
FN(void, RtlEraseUnicodeString, (USTR*))
FN(NTSTATUS, RtlFindCharInUnicodeString, (ULONG, USTR*, USTR*, USHORT*))
FN(WCHAR*, RtlFindUnicodeSubstring, (USTR*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlStringFromGUID, (const GUID*, USTR*))
FN(NTSTATUS, RtlStringFromGUIDEx, (const GUID*, USTR*, BOOLEAN))
FN(NTSTATUS, RtlGUIDFromString, (USTR*, GUID*))
FN(NTSTATUS, RtlHashUnicodeString, (USTR*, BOOLEAN, ULONG, ULONG*))
FN(NTSTATUS, RtlCharToInteger, (const char*, ULONG, ULONG*))
FN(NTSTATUS, RtlUnicodeStringToInteger, (USTR*, ULONG, ULONG*))
FN(NTSTATUS, RtlIntegerToChar, (ULONG, ULONG, LONG, char*))
FN(NTSTATUS, RtlLargeIntegerToChar, (LARGE_INTEGER*, ULONG, LONG, char*))
FN(NTSTATUS, RtlIntegerToUnicodeString, (ULONG, ULONG, USTR*))
FN(NTSTATUS, RtlInt64ToUnicodeString, (ULONGLONG, ULONG, USTR*))
FN(NTSTATUS, RtlValidateUnicodeString, (ULONG, USTR*))
FN(BOOLEAN, RtlIsTextUnicode, (const void*, INT, INT*))

static void load(void) {
    HMODULE h = GetModuleHandleA("ntdll.dll");
#define L(n) p##n = (n##_t)GetProcAddress(h, #n); if (!p##n) printf("missing %s\n", #n);
    L(RtlInitString) L(RtlInitAnsiString) L(RtlInitUTF8String) L(RtlInitStringEx)
    L(RtlInitAnsiStringEx) L(RtlInitUTF8StringEx) L(RtlInitUnicodeStringEx)
    L(RtlAnsiCharToUnicodeChar) L(RtlUpperChar) L(RtlUpcaseUnicodeChar) L(RtlDowncaseUnicodeChar)
    L(RtlAnsiStringToUnicodeSize) L(RtlxAnsiStringToUnicodeSize) L(RtlOemStringToUnicodeSize)
    L(RtlxOemStringToUnicodeSize) L(RtlUnicodeStringToAnsiSize) L(RtlxUnicodeStringToAnsiSize)
    L(RtlUnicodeStringToOemSize) L(RtlxUnicodeStringToOemSize) L(RtlMultiByteToUnicodeSize)
    L(RtlUnicodeToMultiByteSize) L(RtlMultiByteToUnicodeN) L(RtlOemToUnicodeN)
    L(RtlConsoleMultiByteToUnicodeN) L(RtlUnicodeToMultiByteN) L(RtlUnicodeToOemN)
    L(RtlUpcaseUnicodeToMultiByteN) L(RtlUpcaseUnicodeToOemN) L(RtlUnicodeToUTF8N)
    L(RtlCustomCPToUnicodeN) L(RtlUnicodeToCustomCPN) L(RtlUpcaseUnicodeToCustomCPN)
    L(RtlInitCodePageTable)
    L(RtlAnsiStringToUnicodeString) L(RtlOemStringToUnicodeString) L(RtlUTF8StringToUnicodeString)
    L(RtlUnicodeStringToAnsiString) L(RtlUnicodeStringToOemString) L(RtlUnicodeStringToCountedOemString)
    L(RtlUnicodeStringToUTF8String) L(RtlUpcaseUnicodeStringToAnsiString)
    L(RtlUpcaseUnicodeStringToOemString) L(RtlUpcaseUnicodeStringToCountedOemString)
    L(RtlUpcaseUnicodeString) L(RtlDowncaseUnicodeString) L(RtlFreeAnsiString) L(RtlFreeOemString)
    L(RtlFreeUTF8String) L(RtlFreeUnicodeString) L(RtlCompareString) L(RtlCompareUnicodeString)
    L(RtlCompareUnicodeStrings) L(RtlEqualString) L(RtlEqualUnicodeString) L(RtlPrefixString)
    L(RtlPrefixUnicodeString) L(RtlCopyString) L(RtlCopyUnicodeString) L(RtlAppendStringToString)
    L(RtlAppendUnicodeStringToString) L(RtlAppendAsciizToString) L(RtlAppendUnicodeToString)
    L(RtlUpperString) L(RtlCreateUnicodeString) L(RtlCreateUnicodeStringFromAsciiz)
    L(RtlDuplicateUnicodeString) L(RtlEraseUnicodeString) L(RtlFindCharInUnicodeString)
    L(RtlFindUnicodeSubstring) L(RtlStringFromGUID) L(RtlStringFromGUIDEx) L(RtlGUIDFromString)
    L(RtlHashUnicodeString) L(RtlCharToInteger) L(RtlUnicodeStringToInteger) L(RtlIntegerToChar)
    L(RtlLargeIntegerToChar) L(RtlIntegerToUnicodeString) L(RtlInt64ToUnicodeString)
    L(RtlValidateUnicodeString) L(RtlIsTextUnicode)
#undef L
}

static unsigned char g_buf[4096];
static WCHAR g_wbuf[2048];

static void hex(const void *p, unsigned n) {
    const unsigned char *b = p;
    for (unsigned i = 0; i < n; ++i) printf("%02x", b[i]);
}
#define CCPTR ((void*)(UINT_PTR)(sizeof(void*) == 8 ? (UINT_PTR)0xccccccccccccccccULL : (UINT_PTR)0xccccccccUL))
static void bufkind(const void *b, const void *orig) {
    if (!b) printf(" B=null");
    else if (b == CCPTR) printf(" B=untouched");
    else if (b == orig) printf(" B=orig");
    else printf(" B=heap size=%u", (unsigned)HeapSize(GetProcessHeap(), 0, (void*)b));
}
static void ps(const char *tag, NTSTATUS st, const STR *s, const void *orig) {
    printf("%s st=%08lx L=%u M=%u", tag, (unsigned long)st, s->Length, s->MaximumLength);
    bufkind(s->Buffer, orig);
    if (s->Buffer && s->Buffer != CCPTR) { unsigned n = s->MaximumLength + (s->Buffer == orig ? 2 : 0); if (n > 48) n = 48; printf(" d="); hex(s->Buffer, n); }
    printf("\n");
}
static void pu(const char *tag, NTSTATUS st, const USTR *s, const void *orig) {
    printf("%s st=%08lx L=%u M=%u", tag, (unsigned long)st, s->Length, s->MaximumLength);
    bufkind(s->Buffer, orig);
    if (s->Buffer && s->Buffer != CCPTR) { unsigned n = s->MaximumLength + (s->Buffer == (void*)orig ? 2 : 0); if (n > 64) n = 64; printf(" d="); hex(s->Buffer, n); }
    printf("\n");
}
static STR mk(const char *t, int len) { STR s; s.Buffer = (char*)t; s.Length = (USHORT)(len < 0 ? strlen(t) : (size_t)len); s.MaximumLength = s.Length; return s; }
static USTR mku(const WCHAR *t, int bytes) { USTR s; s.Buffer = (WCHAR*)t; s.Length = (USHORT)(bytes < 0 ? wcslen(t) * 2 : (size_t)bytes); s.MaximumLength = s.Length; return s; }

static void init_tests(void) {
    static char big[70001]; memset(big, 'a', 70000); big[70000] = 0;
    static WCHAR wbig[40001]; for (int i = 0; i < 40000; ++i) wbig[i] = 'a'; wbig[40000] = 0;
    const int lens[] = {65533, 65534, 65535, 70000};
    STR s; NTSTATUS st;
    struct { const char *n; void (WINAPI *f)(STR*, const char*); } v[] = {
        {"InitString", pRtlInitString}, {"InitAnsiString", pRtlInitAnsiString}, {"InitUTF8String", pRtlInitUTF8String}};
    for (int k = 0; k < 3; ++k) {
        memset(&s, 0xcc, sizeof s); v[k].f(&s, "abc"); printf("%s abc L=%u M=%u B=%d\n", v[k].n, s.Length, s.MaximumLength, s.Buffer != 0);
        memset(&s, 0xcc, sizeof s); v[k].f(&s, NULL); printf("%s null L=%u M=%u B=%d\n", v[k].n, s.Length, s.MaximumLength, s.Buffer != 0);
        for (int j = 0; j < 4; ++j) { big[lens[j]] = 0; memset(&s, 0xcc, sizeof s); v[k].f(&s, big); printf("%s len%d L=%u M=%u\n", v[k].n, lens[j], s.Length, s.MaximumLength); big[lens[j]] = 'a'; }
    }
    struct { const char *n; NTSTATUS (WINAPI *f)(STR*, const char*); } e[] = {
        {"InitStringEx", pRtlInitStringEx}, {"InitAnsiStringEx", pRtlInitAnsiStringEx}, {"InitUTF8StringEx", pRtlInitUTF8StringEx}};
    for (int k = 0; k < 3; ++k) {
        memset(&s, 0xcc, sizeof s); st = e[k].f(&s, "abc"); printf("%s abc st=%08lx L=%u M=%u B=%d\n", e[k].n, st, s.Length, s.MaximumLength, s.Buffer != 0);
        memset(&s, 0xcc, sizeof s); st = e[k].f(&s, NULL); printf("%s null st=%08lx L=%u M=%u B=%d\n", e[k].n, st, s.Length, s.MaximumLength, s.Buffer != 0);
        for (int j = 0; j < 4; ++j) { big[lens[j]] = 0; memset(&s, 0xcc, sizeof s); st = e[k].f(&s, big); printf("%s len%d st=%08lx L=%04x M=%04x Bset=%d\n", e[k].n, lens[j], st, s.Length, s.MaximumLength, s.Buffer == big); big[lens[j]] = 'a'; }
    }
    // UTF-8 Ex rejects nothing about encoding? feed invalid bytes
    memset(&s, 0xcc, sizeof s); st = pRtlInitUTF8StringEx(&s, "\xff\xfe"); printf("InitUTF8StringEx invalid st=%08lx L=%u M=%u\n", st, s.Length, s.MaximumLength);
    USTR u; const int wl[] = {32765, 32766, 32767, 40000};
    memset(&u, 0xcc, sizeof u); st = pRtlInitUnicodeStringEx(&u, L"abc"); printf("InitUnicodeStringEx abc st=%08lx L=%u M=%u B=%d\n", st, u.Length, u.MaximumLength, u.Buffer != 0);
    memset(&u, 0xcc, sizeof u); st = pRtlInitUnicodeStringEx(&u, NULL); printf("InitUnicodeStringEx null st=%08lx L=%u M=%u B=%d\n", st, u.Length, u.MaximumLength, u.Buffer != 0);
    for (int j = 0; j < 4; ++j) { wbig[wl[j]] = 0; memset(&u, 0xcc, sizeof u); st = pRtlInitUnicodeStringEx(&u, wbig); printf("InitUnicodeStringEx len%d st=%08lx L=%04x M=%04x Bset=%d\n", wl[j], st, u.Length, u.MaximumLength, u.Buffer == wbig); wbig[wl[j]] = 'a'; }
}

static void char_tests(void) {
    int n = 0;
    for (int b = 0; b < 256; ++b) {
        UCHAR c = (UCHAR)b; UCHAR *p = &c; WCHAR w = pRtlAnsiCharToUnicodeChar(&p);
        if (w != b || p != &c + 1) printf("AnsiCharToUnicodeChar %02x -> %04x adv=%d\n", b, w, (int)(p - &c));
    }
    for (int b = 0; b < 256; ++b) { UCHAR r = (UCHAR)pRtlUpperChar((CHAR)b); if (r != b) { printf("UpperChar %02x %02x\n", b, r); ++n; } }
    printf("UpperChar changed=%d\n", n);
    /* runs {first,last,delta} of c -> f(c)-c */
    for (int which = 0; which < 2; ++which) {
        int start = -1, delta = 0, runs = 0;
        for (int c = 0; c <= 0x10000; ++c) {
            int d = 0;
            if (c < 0x10000) { WCHAR r = which ? pRtlDowncaseUnicodeChar((WCHAR)c) : pRtlUpcaseUnicodeChar((WCHAR)c); d = (int)(unsigned short)(r - c); }
            if (start >= 0 && (c == 0x10000 || d != delta)) { printf("%s %04x %04x %04x\n", which ? "down" : "up", start, c - 1, delta); ++runs; start = -1; }
            if (c < 0x10000 && d != 0 && start < 0) { start = c; delta = d; }
        }
        printf("%s runs=%d\n", which ? "down" : "up", runs);
    }
    { typedef WCHAR (__cdecl *tw_t)(WCHAR); tw_t tw = (tw_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "towupper");
      int diff = 0; for (int c = 0; c < 0x10000; ++c) if (pRtlUpcaseUnicodeChar((WCHAR)c) != tw((WCHAR)c)) ++diff;
      printf("upcase_vs_ntdll_towupper diffs=%d\n", diff); }
}

static void size_tests(void) {
    const char *as[] = {"abc", "", "a\x80\xe9", "\x81\x8d\x8f\x90\x9d"};
    for (int i = 0; i < 4; ++i) {
        STR s = mk(as[i], -1);
        printf("AnsiSize %d %lu %lu oem %lu %lu\n", i, pRtlAnsiStringToUnicodeSize(&s), pRtlxAnsiStringToUnicodeSize(&s), pRtlOemStringToUnicodeSize(&s), pRtlxOemStringToUnicodeSize(&s));
    }
    { STR s = mk((char*)g_buf, 65535); memset(g_buf, 'a', sizeof g_buf); printf("AnsiSize max %lu\n", pRtlAnsiStringToUnicodeSize(&s)); }
    const WCHAR *us[] = {L"abc", L"", L"a\u00e9\u20ac", L"\u4e00\u0100\xd800", L"abc"};
    const int ul[] = {6, 0, 6, 6, 5};
    for (int i = 0; i < 5; ++i) {
        USTR u = mku(us[i], ul[i]);
        printf("UniSize %d %lu %lu oem %lu %lu\n", i, pRtlUnicodeStringToAnsiSize(&u), pRtlxUnicodeStringToAnsiSize(&u), pRtlUnicodeStringToOemSize(&u), pRtlxUnicodeStringToOemSize(&u));
    }
    ULONG n = 0xdead; NTSTATUS st;
    st = pRtlMultiByteToUnicodeSize(&n, "abc", 3); printf("MBToUSize abc st=%08lx n=%lu\n", st, n);
    n = 0xdead; st = pRtlMultiByteToUnicodeSize(&n, "abc", 0); printf("MBToUSize 0 st=%08lx n=%lu\n", st, n);
    n = 0xdead; st = pRtlUnicodeToMultiByteSize(&n, L"abc", 6); printf("UToMBSize abc st=%08lx n=%lu\n", st, n);
    n = 0xdead; st = pRtlUnicodeToMultiByteSize(&n, L"abc", 5); printf("UToMBSize odd st=%08lx n=%lu\n", st, n);
    n = 0xdead; st = pRtlUnicodeToMultiByteSize(&n, L"\u4e00\u00e9", 4); printf("UToMBSize cjk st=%08lx n=%lu\n", st, n);
    n = 0xdead; st = pRtlUnicodeToMultiByteSize(&n, L"abc", 0); printf("UToMBSize 0 st=%08lx n=%lu\n", st, n);
}

static void n_tests(void) {
    const char src[] = "A\x80\x81\xe9\x01\x1f\x7f\x00Z\x9d";
    const ULONG caps[] = {100, 6, 5, 1, 0};
    NTSTATUS st; ULONG n;
    for (int f = 0; f < 3; ++f) {
        const char *name = f == 0 ? "MBToUN" : f == 1 ? "OemToUN" : "ConsoleMBToUN";
        for (int c = 0; c < 5; ++c) for (int withn = 0; withn < 2; ++withn) {
            memset(g_wbuf, 0xcc, 64); n = 0xdead; ULONG special = 0xbeef;
            ULONG *pn = withn ? &n : NULL;
            if (f == 0) st = pRtlMultiByteToUnicodeN(g_wbuf, caps[c], pn, src, 10);
            else if (f == 1) st = pRtlOemToUnicodeN(g_wbuf, caps[c], pn, src, 10);
            else st = pRtlConsoleMultiByteToUnicodeN(g_wbuf, caps[c], pn, src, 10, &special);
            printf("%s cap=%lu n?=%d st=%08lx n=%lx sp=%lx d=", name, caps[c], withn, st, n, special); hex(g_wbuf, 22); printf("\n");
        }
    }
    { ULONG sp = 0xbeef; n = 0xdead; st = pRtlConsoleMultiByteToUnicodeN(g_wbuf, 100, &n, "ab", 2, &sp); printf("ConsoleMBToUN plain st=%08lx n=%lu sp=%lx\n", st, n, sp); }
    { ULONG sp = 0xbeef; n = 0xdead; memset(g_wbuf, 0xcc, 64); char all[32]; for (int i = 0; i < 32; ++i) all[i] = (char)i;
      st = pRtlConsoleMultiByteToUnicodeN(g_wbuf, 100, &n, all, 32, &sp); printf("ConsoleMBToUN ctl st=%08lx n=%lu sp=%lx d=", st, n, sp); hex(g_wbuf, 64); printf("\n"); }
    const WCHAR wsrc[] = L"aZ\u00e9\u20ac\u4e00\u0100\xd800x\u00ff\u00b5";
    const ULONG wlen[] = {20, 19, 0};
    const ULONG wcaps[] = {100, 3, 0};
    for (int f = 0; f < 4; ++f) {
        const char *name = f == 0 ? "UToMBN" : f == 1 ? "UToOemN" : f == 2 ? "UpUToMBN" : "UpUToOemN";
        for (int l = 0; l < 3; ++l) for (int c = 0; c < 3; ++c) for (int withn = 0; withn < 2; ++withn) {
            memset(g_buf, 0xcc, 64); n = 0xdead; ULONG *pn = withn ? &n : NULL;
            if (f == 0) st = pRtlUnicodeToMultiByteN((char*)g_buf, wcaps[c], pn, wsrc, wlen[l]);
            else if (f == 1) st = pRtlUnicodeToOemN((char*)g_buf, wcaps[c], pn, wsrc, wlen[l]);
            else if (f == 2) st = pRtlUpcaseUnicodeToMultiByteN((char*)g_buf, wcaps[c], pn, wsrc, wlen[l]);
            else st = pRtlUpcaseUnicodeToOemN((char*)g_buf, wcaps[c], pn, wsrc, wlen[l]);
            printf("%s len=%lu cap=%lu n?=%d st=%08lx n=%lx d=", name, wlen[l], wcaps[c], withn, st, n); hex(g_buf, 12); printf("\n");
        }
    }
    /* UTF-8 */
    struct { const WCHAR *s; ULONG len; } u8[] = {
        {L"a\u00e9\u20ac", 6}, {L"\xd83d\xde00z", 6}, {L"\xd800z", 4}, {L"\xdc00z", 4}, {L"a\xd800", 4},
        {L"\xd83d\xde00", 3}, {L"abc", 5}, {L"", 0}, {L"\xd800\xd800", 4}, {L"\uffff\ufffe", 4}};
    const ULONG u8caps[] = {100, 3, 1, 0};
    for (int i = 0; i < 10; ++i) for (int c = 0; c < 4; ++c) {
        memset(g_buf, 0xcc, 16); n = 0xdead;
        st = pRtlUnicodeToUTF8N((char*)g_buf, u8caps[c], &n, u8[i].s, u8[i].len);
        printf("UToUTF8N %d cap=%lu st=%08lx n=%lx d=", i, u8caps[c], st, n); hex(g_buf, 12); printf("\n");
        n = 0xdead; st = pRtlUnicodeToUTF8N(NULL, u8caps[c], &n, u8[i].s, u8[i].len);
        printf("UToUTF8N %d nulldst cap=%lu st=%08lx n=%lx\n", i, u8caps[c], st, n);
    }
    n = 0xdead; st = pRtlUnicodeToUTF8N(NULL, 0, NULL, L"ab", 4); printf("UToUTF8N nullboth st=%08lx\n", st);
    n = 0xdead; st = pRtlUnicodeToUTF8N((char*)g_buf, 10, &n, NULL, 4); printf("UToUTF8N nullsrc st=%08lx n=%lx\n", st, n);
    n = 0xdead; st = pRtlUnicodeToUTF8N((char*)g_buf, 10, &n, NULL, 0); printf("UToUTF8N nullsrc0 st=%08lx n=%lx\n", st, n);
}

typedef NTSTATUS (WINAPI *a2u_t)(USTR*, STR*, BOOLEAN);
typedef NTSTATUS (WINAPI *u2a_t)(STR*, USTR*, BOOLEAN);
typedef NTSTATUS (WINAPI *u2u_t)(USTR*, USTR*, BOOLEAN);

static void conv_tests(void) {
    NTSTATUS st;
    struct { const char *n; a2u_t f; } a2u[] = {{"AnsiToU", pRtlAnsiStringToUnicodeString}, {"OemToU", pRtlOemStringToUnicodeString}, {"UTF8ToU", pRtlUTF8StringToUnicodeString}};
    const char *asrc[] = {"h\xe9llo", "", "a\xc3\xa9\xff", "abc"};
    for (int k = 0; k < 3; ++k) {
        for (int i = 0; i < 4; ++i) {
            STR a = mk(asrc[i], -1); USTR u; memset(&u, 0xcc, sizeof u);
            st = a2u[k].f(&u, &a, TRUE); pu(a2u[k].n, st, &u, NULL); printf("  case=%d alloc\n", i);
            if (st >= 0 && u.Buffer) pRtlFreeUnicodeString(&u);
            const USHORT maxes[] = {40, 10, 8, 4, 0};
            for (int j = 0; j < 5; ++j) {
                memset(g_wbuf, 0xcc, 64); u.Buffer = g_wbuf; u.Length = 0x1111; u.MaximumLength = maxes[j];
                st = a2u[k].f(&u, &a, FALSE); pu(a2u[k].n, st, &u, g_wbuf); printf("  case=%d max=%u\n", i, maxes[j]);
            }
        }
        /* embedded NUL, explicit Length shorter than text */
        { STR a = mk("ab\0cd", 5); USTR u; memset(&u, 0xcc, sizeof u); st = a2u[k].f(&u, &a, TRUE); pu(a2u[k].n, st, &u, NULL); printf("  case=nul\n"); if (st >= 0) pRtlFreeUnicodeString(&u); }
        { STR a; memset(g_buf, 'a', 0x8001); a.Buffer = (char*)g_buf; a.Length = 0x7fff; a.MaximumLength = 0x7fff; USTR u; memset(&u, 0xcc, sizeof u);
          st = a2u[k].f(&u, &a, TRUE); printf("%s big7fff st=%08lx L=%u M=%u\n", a2u[k].n, st, u.Length, u.MaximumLength); if (st >= 0) pRtlFreeUnicodeString(&u);
          a.Length = 0x8000; memset(&u, 0xcc, sizeof u); st = a2u[k].f(&u, &a, TRUE); printf("%s big8000 st=%08lx L=%u M=%u\n", a2u[k].n, st, u.Length, u.MaximumLength); if (st >= 0) pRtlFreeUnicodeString(&u);
          a.Length = 0x7ffe; memset(&u, 0xcc, sizeof u); st = a2u[k].f(&u, &a, TRUE); printf("%s big7ffe st=%08lx L=%u M=%u\n", a2u[k].n, st, u.Length, u.MaximumLength); if (st >= 0) pRtlFreeUnicodeString(&u); }
    }
    /* invalid UTF-8 handling */
    { const char *bad[] = {"\xff", "a\xc3", "\xed\xa0\x80", "\xf0\x9f\x98\x80"}; for (int i = 0; i < 4; ++i) {
        STR a = mk(bad[i], -1); USTR u; memset(&u, 0xcc, sizeof u); st = pRtlUTF8StringToUnicodeString(&u, &a, TRUE); pu("UTF8ToU bad", st, &u, NULL); if (st >= 0) pRtlFreeUnicodeString(&u);
        memset(g_wbuf, 0xcc, 64); u.Buffer = g_wbuf; u.MaximumLength = 2; st = pRtlUTF8StringToUnicodeString(&u, &a, FALSE); pu("UTF8ToU bad max2", st, &u, g_wbuf); } }

    struct { const char *n; u2a_t f; void (WINAPI *fr)(STR*); } u2a[] = {
        {"UToAnsi", pRtlUnicodeStringToAnsiString, pRtlFreeAnsiString}, {"UToOem", pRtlUnicodeStringToOemString, pRtlFreeOemString},
        {"UToCOem", pRtlUnicodeStringToCountedOemString, pRtlFreeOemString}, {"UToUTF8", pRtlUnicodeStringToUTF8String, pRtlFreeUTF8String},
        {"UpUToAnsi", pRtlUpcaseUnicodeStringToAnsiString, pRtlFreeAnsiString}, {"UpUToOem", pRtlUpcaseUnicodeStringToOemString, pRtlFreeOemString},
        {"UpUToCOem", pRtlUpcaseUnicodeStringToCountedOemString, pRtlFreeOemString}};
    const WCHAR *usrc[] = {L"h\u00e9llo", L"", L"a\u4e00b", L"x\u0100\u00ff", L"ab\xd800" L"c", L"\u20ac"};
    for (int k = 0; k < 7; ++k) {
        for (int i = 0; i < 6; ++i) {
            USTR u = mku(usrc[i], -1); STR a; memset(&a, 0xcc, sizeof a);
            st = u2a[k].f(&a, &u, TRUE); ps(u2a[k].n, st, &a, NULL); printf("  case=%d alloc\n", i);
            if (st >= 0 && a.Buffer) u2a[k].fr(&a);
            const USHORT maxes[] = {20, 6, 5, 4, 0};
            for (int j = 0; j < 5; ++j) {
                memset(g_buf, 0xcc, 64); a.Buffer = (char*)g_buf; a.Length = 0x1111; a.MaximumLength = maxes[j];
                st = u2a[k].f(&a, &u, FALSE); ps(u2a[k].n, st, &a, g_buf); printf("  case=%d max=%u\n", i, maxes[j]);
            }
        }
        { USTR u = mku(L"abc", 5); STR a; memset(&a, 0xcc, sizeof a); st = u2a[k].f(&a, &u, TRUE); ps(u2a[k].n, st, &a, NULL); printf("  case=odd\n"); if (st >= 0 && a.Buffer) u2a[k].fr(&a); }
        { USTR u; for (int i = 0; i < 0x8000; ++i) g_wbuf[i % 2048] = 'a'; static WCHAR wb[0x8000]; for (int i = 0; i < 0x8000; ++i) wb[i] = 'a';
          u.Buffer = wb; u.Length = 0xfffe; u.MaximumLength = 0xfffe; STR a; memset(&a, 0xcc, sizeof a);
          st = u2a[k].f(&a, &u, TRUE); printf("%s bigfffe st=%08lx L=%u M=%u\n", u2a[k].n, st, a.Length, a.MaximumLength); if (st >= 0 && a.Buffer) u2a[k].fr(&a);
          wb[0] = 0x20ac; wb[1] = 0x20ac; u.Length = 0xfffe; memset(&a, 0xcc, sizeof a);
          st = u2a[k].f(&a, &u, TRUE); printf("%s bigfffe_multi st=%08lx L=%u M=%u\n", u2a[k].n, st, a.Length, a.MaximumLength); if (st >= 0 && a.Buffer) u2a[k].fr(&a); }
    }
    struct { const char *n; u2u_t f; } u2u[] = {{"UpcaseU", pRtlUpcaseUnicodeString}, {"DowncaseU", pRtlDowncaseUnicodeString}};
    for (int k = 0; k < 2; ++k) {
        const WCHAR *src[] = {L"aB\u00e9\u00ff\u0131\u03c2z", L""};
        for (int i = 0; i < 2; ++i) {
            USTR s = mku(src[i], -1), d; memset(&d, 0xcc, sizeof d);
            st = u2u[k].f(&d, &s, TRUE); pu(u2u[k].n, st, &d, NULL); printf("  case=%d alloc\n", i); if (st >= 0 && d.Buffer) pRtlFreeUnicodeString(&d);
            const USHORT maxes[] = {40, 14, 12, 0};
            for (int j = 0; j < 4; ++j) { memset(g_wbuf, 0xcc, 64); d.Buffer = g_wbuf; d.Length = 0x1111; d.MaximumLength = maxes[j];
                st = u2u[k].f(&d, &s, FALSE); pu(u2u[k].n, st, &d, g_wbuf); printf("  case=%d max=%u\n", i, maxes[j]); }
        }
        { USTR s = mku(L"abc", 5), d; memset(&d, 0xcc, sizeof d); st = u2u[k].f(&d, &s, TRUE); pu(u2u[k].n, st, &d, NULL); printf("  case=odd\n"); if (st >= 0 && d.Buffer) pRtlFreeUnicodeString(&d); }
        { USTR s = mku(L"abc", 6), d; memcpy(g_wbuf, L"abc", 8); d.Buffer = g_wbuf; d.MaximumLength = 8; d.Length = 6; s.Buffer = g_wbuf;
          st = u2u[k].f(&d, &d, FALSE); pu(u2u[k].n, st, &d, g_wbuf); printf("  case=inplace\n"); }
    }
    /* free functions: struct contents after */
    { unsigned char raw[24]; STR *a = (STR*)raw; USTR u = mku(L"abc", -1);
      memset(raw, 0xcc, sizeof raw); pRtlUnicodeStringToAnsiString(a, &u, TRUE); pRtlFreeAnsiString(a); printf("FreeAnsi after="); hex(raw, sizeof(STR)); printf("\n");
      memset(raw, 0xcc, sizeof raw); pRtlUnicodeStringToOemString(a, &u, TRUE); pRtlFreeOemString(a); printf("FreeOem after="); hex(raw, sizeof(STR)); printf("\n");
      memset(raw, 0xcc, sizeof raw); pRtlUnicodeStringToUTF8String(a, &u, TRUE); pRtlFreeUTF8String(a); printf("FreeUTF8 after="); hex(raw, sizeof(STR)); printf("\n");
      memset(raw, 0xcc, sizeof raw); a->Buffer = NULL; pRtlFreeAnsiString(a); printf("FreeAnsi nullbuf after="); hex(raw, sizeof(STR)); printf("\n");
      memset(raw, 0xcc, sizeof raw); a->Buffer = NULL; pRtlFreeOemString(a); printf("FreeOem nullbuf after="); hex(raw, sizeof(STR)); printf("\n");
      memset(raw, 0xcc, sizeof raw); a->Buffer = NULL; pRtlFreeUTF8String(a); printf("FreeUTF8 nullbuf after="); hex(raw, sizeof(STR)); printf("\n");
      void *blk = HeapAlloc(GetProcessHeap(), 0, 16); memset(raw, 0xcc, sizeof raw); a->Buffer = blk; pRtlFreeAnsiString(a); printf("FreeAnsi heapalloc after="); hex(raw, sizeof(STR)); printf(" valid=%d\n", HeapValidate(GetProcessHeap(), 0, NULL)); }
}

static void cmp_tests(void) {
    struct { const char *a, *b; } p[] = {{"abc", "abc"}, {"abc", "abd"}, {"abd", "abc"}, {"abc", "ABC"}, {"ab", "abc"}, {"abc", "ab"}, {"", ""},
        {"a\xe9", "a\xc9"}, {"a", "\xe9"}, {"abc", "abcdef"}, {"b", "abc"}, {"\xff", "\x9f"}, {"[", "a"}, {"", "a"}, {"_", "a"}};
    for (int i = 0; i < 15; ++i) for (int ci = 0; ci < 2; ++ci) {
        STR a = mk(p[i].a, -1), b = mk(p[i].b, -1);
        printf("CmpStr %d ci=%d cmp=%ld eq=%d pre=%d\n", i, ci, pRtlCompareString(&a, &b, ci), pRtlEqualString(&a, &b, ci), pRtlPrefixString(&a, &b, ci));
    }
    struct { const WCHAR *a, *b; } q[] = {{L"abc", L"abc"}, {L"abc", L"abd"}, {L"abd", L"abc"}, {L"abc", L"ABC"}, {L"ab", L"abc"}, {L"abc", L"ab"}, {L"", L""},
        {L"a\u00e9", L"a\u00c9"}, {L"a", L"\uffff"}, {L"abc", L"abcdef"}, {L"b", L"abc"}, {L"\u0131", L"I"}, {L"[", L"a"}, {L"", L"a"}, {L"_", L"a"}, {L"\u03c2", L"\u03a3"}, {L"\u00ff", L"\u0178"}};
    for (int i = 0; i < 17; ++i) for (int ci = 0; ci < 2; ++ci) {
        USTR a = mku(q[i].a, -1), b = mku(q[i].b, -1);
        printf("CmpU %d ci=%d cmp=%ld cmps=%ld eq=%d pre=%d\n", i, ci, pRtlCompareUnicodeString(&a, &b, ci),
               pRtlCompareUnicodeStrings(q[i].a, wcslen(q[i].a), q[i].b, wcslen(q[i].b), ci),
               pRtlEqualUnicodeString(&a, &b, ci), pRtlPrefixUnicodeString(&a, &b, ci));
    }
    { USTR a = mku(L"abc", 5), b = mku(L"abd", 5); printf("CmpU odd cmp=%ld eq=%d pre=%d\n", pRtlCompareUnicodeString(&a, &b, 0), pRtlEqualUnicodeString(&a, &b, 0), pRtlPrefixUnicodeString(&a, &b, 0)); }
    { USTR a = mku(L"abc", 5), b = mku(L"abc", 4); printf("CmpU odd2 cmp=%ld eq=%d pre=%d\n", pRtlCompareUnicodeString(&a, &b, 0), pRtlEqualUnicodeString(&a, &b, 0), pRtlPrefixUnicodeString(&b, &a, 0)); }
    printf("CmpUs zero=%ld\n", pRtlCompareUnicodeStrings(NULL, 0, NULL, 0, 0));
}

static void copy_tests(void) {
    STR d, s = mk("hello", -1); USTR ud, us = mku(L"hello", -1); NTSTATUS st;
    const USHORT maxes[] = {10, 6, 5, 3, 0};
    for (int j = 0; j < 5; ++j) {
        memset(g_buf, 0xcc, 32); d.Buffer = (char*)g_buf; d.Length = 0x1111; d.MaximumLength = maxes[j]; pRtlCopyString(&d, &s); ps("CopyString", 0, &d, g_buf);
        memset(g_wbuf, 0xcc, 32); ud.Buffer = g_wbuf; ud.Length = 0x1111; ud.MaximumLength = maxes[j] * 2; pRtlCopyUnicodeString(&ud, &us); pu("CopyUString", 0, &ud, g_wbuf);
    }
    memset(g_buf, 0xcc, 32); d.Buffer = (char*)g_buf; d.Length = 0x1111; d.MaximumLength = 10; pRtlCopyString(&d, NULL); ps("CopyString null", 0, &d, g_buf);
    memset(g_wbuf, 0xcc, 32); ud.Buffer = g_wbuf; ud.Length = 0x1111; ud.MaximumLength = 10; pRtlCopyUnicodeString(&ud, NULL); pu("CopyUString null", 0, &ud, g_wbuf);
    { USTR odd = mku(L"hello", 5); memset(g_wbuf, 0xcc, 32); ud.Buffer = g_wbuf; ud.Length = 0x1111; ud.MaximumLength = 20; pRtlCopyUnicodeString(&ud, &odd); pu("CopyUString oddsrc", 0, &ud, g_wbuf);
      memset(g_wbuf, 0xcc, 32); ud.Buffer = g_wbuf; ud.Length = 0x1111; ud.MaximumLength = 7; pRtlCopyUnicodeString(&ud, &us); pu("CopyUString odddst", 0, &ud, g_wbuf); }

    const USHORT amax[] = {10, 6, 5, 4, 2};
    for (int j = 0; j < 5; ++j) {
        STR src = mk("cde", -1);
        memset(g_buf, 0xcc, 32); memcpy(g_buf, "ab", 2); d.Buffer = (char*)g_buf; d.Length = 2; d.MaximumLength = amax[j]; st = pRtlAppendStringToString(&d, &src); ps("AppendStr", st, &d, g_buf);
        memset(g_buf, 0xcc, 32); memcpy(g_buf, "ab", 2); d.Buffer = (char*)g_buf; d.Length = 2; d.MaximumLength = amax[j]; st = pRtlAppendAsciizToString(&d, "cde"); ps("AppendAsciiz", st, &d, g_buf);
        USTR usrc = mku(L"cde", -1);
        memset(g_wbuf, 0xcc, 32); memcpy(g_wbuf, L"ab", 4); ud.Buffer = g_wbuf; ud.Length = 4; ud.MaximumLength = amax[j] * 2; st = pRtlAppendUnicodeStringToString(&ud, &usrc); pu("AppendUStr", st, &ud, g_wbuf);
        memset(g_wbuf, 0xcc, 32); memcpy(g_wbuf, L"ab", 4); ud.Buffer = g_wbuf; ud.Length = 4; ud.MaximumLength = amax[j] * 2; st = pRtlAppendUnicodeToString(&ud, L"cde"); pu("AppendU", st, &ud, g_wbuf);
    }
    { STR e = mk("", 0); memset(g_buf, 0xcc, 32); d.Buffer = (char*)g_buf; d.Length = 2; d.MaximumLength = 2; st = pRtlAppendStringToString(&d, &e); ps("AppendStr empty", st, &d, g_buf); }
    memset(g_buf, 0xcc, 32); d.Buffer = (char*)g_buf; d.Length = 2; d.MaximumLength = 2; st = pRtlAppendAsciizToString(&d, NULL); ps("AppendAsciiz null", st, &d, g_buf);
    memset(g_wbuf, 0xcc, 32); ud.Buffer = g_wbuf; ud.Length = 4; ud.MaximumLength = 4; st = pRtlAppendUnicodeToString(&ud, NULL); pu("AppendU null", st, &ud, g_wbuf);
    { USTR e = mku(L"", 0); memset(g_wbuf, 0xcc, 32); ud.Buffer = g_wbuf; ud.Length = 4; ud.MaximumLength = 4; st = pRtlAppendUnicodeStringToString(&ud, &e); pu("AppendUStr empty", st, &ud, g_wbuf); }
    { USTR o = mku(L"cde", 5); memset(g_wbuf, 0xcc, 32); memcpy(g_wbuf, L"ab", 4); ud.Buffer = g_wbuf; ud.Length = 4; ud.MaximumLength = 20; st = pRtlAppendUnicodeStringToString(&ud, &o); pu("AppendUStr oddsrc", st, &ud, g_wbuf); }
    { USTR o = mku(L"cde", 6); memset(g_wbuf, 0xcc, 32); memcpy(g_wbuf, L"ab", 4); ud.Buffer = g_wbuf; ud.Length = 3; ud.MaximumLength = 20; st = pRtlAppendUnicodeStringToString(&ud, &o); pu("AppendUStr odddst", st, &ud, g_wbuf); }

    STR up = mk("ab\xe9\xff\xb5z", -1);
    const USHORT umax[] = {10, 6, 3, 0};
    for (int j = 0; j < 4; ++j) { memset(g_buf, 0xcc, 32); d.Buffer = (char*)g_buf; d.Length = 0x1111; d.MaximumLength = umax[j]; pRtlUpperString(&d, &up); ps("UpperString", 0, &d, g_buf); }
    { memcpy(g_buf, "abc", 4); d.Buffer = (char*)g_buf; d.Length = 3; d.MaximumLength = 4; pRtlUpperString(&d, &d); ps("UpperString inplace", 0, &d, g_buf); }
}

static void create_tests(void) {
    USTR u; BOOLEAN r; NTSTATUS st;
    memset(&u, 0xcc, sizeof u); r = pRtlCreateUnicodeString(&u, L"hello"); pu("CreateU", r, &u, NULL); pRtlFreeUnicodeString(&u);
    memset(&u, 0xcc, sizeof u); r = pRtlCreateUnicodeString(&u, L""); pu("CreateU empty", r, &u, NULL); pRtlFreeUnicodeString(&u);
    memset(&u, 0xcc, sizeof u); r = pRtlCreateUnicodeStringFromAsciiz(&u, "h\xe9llo"); pu("CreateUA", r, &u, NULL); pRtlFreeUnicodeString(&u);
    memset(&u, 0xcc, sizeof u); r = pRtlCreateUnicodeStringFromAsciiz(&u, ""); pu("CreateUA empty", r, &u, NULL); pRtlFreeUnicodeString(&u);
    { static WCHAR big[40000]; for (int i = 0; i < 39999; ++i) big[i] = 'a'; big[39999] = 0;
      memset(&u, 0xcc, sizeof u); r = pRtlCreateUnicodeString(&u, big); printf("CreateU big r=%d L=%u M=%u\n", r, u.Length, u.MaximumLength); if (r) pRtlFreeUnicodeString(&u);
      big[32766] = 0; memset(&u, 0xcc, sizeof u); r = pRtlCreateUnicodeString(&u, big); printf("CreateU 32766 r=%d L=%u M=%u\n", r, u.Length, u.MaximumLength); if (r) pRtlFreeUnicodeString(&u);
      big[32767] = 0; big[32766] = 'a'; memset(&u, 0xcc, sizeof u); r = pRtlCreateUnicodeString(&u, big); printf("CreateU 32767 r=%d L=%u M=%u\n", r, u.Length, u.MaximumLength); if (r) pRtlFreeUnicodeString(&u); }
    { static char big[70000]; memset(big, 'a', 69999); big[69999] = 0;
      memset(&u, 0xcc, sizeof u); r = pRtlCreateUnicodeStringFromAsciiz(&u, big); printf("CreateUA big r=%d L=%u M=%u\n", r, u.Length, u.MaximumLength); if (r) pRtlFreeUnicodeString(&u);
      big[32766] = 0; memset(&u, 0xcc, sizeof u); r = pRtlCreateUnicodeStringFromAsciiz(&u, big); printf("CreateUA 32766 r=%d L=%u M=%u\n", r, u.Length, u.MaximumLength); if (r) pRtlFreeUnicodeString(&u);
      big[32767] = 0; big[32766] = 'a'; memset(&u, 0xcc, sizeof u); r = pRtlCreateUnicodeStringFromAsciiz(&u, big); printf("CreateUA 32767 r=%d L=%u M=%u\n", r, u.Length, u.MaximumLength); if (r) pRtlFreeUnicodeString(&u); }

    USTR srcs[6]; memcpy(g_wbuf, L"abc", 8);
    srcs[0] = mku(g_wbuf, 6); srcs[0].MaximumLength = 8;
    srcs[1].Length = 0; srcs[1].MaximumLength = 0; srcs[1].Buffer = NULL;
    srcs[2].Length = 0; srcs[2].MaximumLength = 10; srcs[2].Buffer = g_wbuf;
    srcs[3] = mku(g_wbuf, 5); srcs[3].MaximumLength = 8;
    srcs[4] = mku(g_wbuf, 8); srcs[4].MaximumLength = 6;
    srcs[5].Length = 0xfffe; srcs[5].MaximumLength = 0xfffe; static WCHAR wb[0x8000]; srcs[5].Buffer = wb;
    const ULONG flags[] = {0, 1, 2, 3, 4, 0x80000000};
    for (int s = 0; s < 6; ++s) for (int f = 0; f < 6; ++f) {
        memset(&u, 0xcc, sizeof u); st = pRtlDuplicateUnicodeString(flags[f], &srcs[s], &u);
        if (s == 5) printf("Dup src=%d flags=%lx st=%08lx L=%u M=%u\n", s, flags[f], st, u.Length, u.MaximumLength);
        else { char tag[64]; sprintf(tag, "Dup src=%d flags=%lx", s, flags[f]); pu(tag, st, &u, (void*)1); }
        if (st >= 0 && u.Buffer && u.Buffer != CCPTR) pRtlFreeUnicodeString(&u);
    }
    memset(&u, 0xcc, sizeof u); st = pRtlDuplicateUnicodeString(0, NULL, &u); pu("Dup nullsrc f0", st, &u, (void*)1);
    memset(&u, 0xcc, sizeof u); st = pRtlDuplicateUnicodeString(2, NULL, &u); pu("Dup nullsrc f2", st, &u, (void*)1);
    memset(&u, 0xcc, sizeof u); st = pRtlDuplicateUnicodeString(3, NULL, &u); pu("Dup nullsrc f3", st, &u, (void*)1);
    st = pRtlDuplicateUnicodeString(0, &srcs[0], NULL); printf("Dup nulldst st=%08lx\n", st);

    memcpy(g_wbuf, L"abcdefgh", 18); u.Buffer = g_wbuf; u.Length = 6; u.MaximumLength = 10; pRtlEraseUnicodeString(&u); pu("Erase", 0, &u, g_wbuf);
    memcpy(g_wbuf, L"abcdefgh", 18); u.Buffer = g_wbuf; u.Length = 6; u.MaximumLength = 7; pRtlEraseUnicodeString(&u); pu("Erase odd", 0, &u, g_wbuf);
    u.Buffer = NULL; u.Length = 6; u.MaximumLength = 10; pRtlEraseUnicodeString(&u); printf("Erase nullbuf L=%u M=%u\n", u.Length, u.MaximumLength);
}

static void find_tests(void) {
    USTR s = mku(L"hello world", -1); USHORT pos; NTSTATUS st;
    const WCHAR *sets[] = {L" o", L"xyz", L"O", L"hel", L"", L"d"};
    for (int k = 0; k < 6; ++k) for (ULONG f = 0; f < 9; ++f) {
        USTR set = mku(sets[k], -1); pos = 0xabcd;
        st = pRtlFindCharInUnicodeString(f, &s, &set, &pos); printf("FindChar set=%d f=%lu st=%08lx pos=%u\n", k, f, st, pos);
    }
    { USTR e = mku(L"", 0), set = mku(L"a", -1); pos = 0xabcd; st = pRtlFindCharInUnicodeString(0, &e, &set, &pos); printf("FindChar emptystr st=%08lx pos=%u\n", st, pos);
      pos = 0xabcd; st = pRtlFindCharInUnicodeString(1, &e, &set, &pos); printf("FindChar emptystr end st=%08lx pos=%u\n", st, pos);
      pos = 0xabcd; st = pRtlFindCharInUnicodeString(2, &e, &set, &pos); printf("FindChar emptystr compl st=%08lx pos=%u\n", st, pos); }
    { USTR o = mku(L"hello", 9), set = mku(L"o", -1); pos = 0xabcd; st = pRtlFindCharInUnicodeString(0, &o, &set, &pos); printf("FindChar oddstr st=%08lx pos=%u\n", st, pos);
      pos = 0xabcd; st = pRtlFindCharInUnicodeString(1, &o, &set, &pos); printf("FindChar oddstr end st=%08lx pos=%u\n", st, pos); }
    { USTR set = mku(L"\u00c9", -1), t = mku(L"ab\u00e9c", -1); pos = 0xabcd; st = pRtlFindCharInUnicodeString(4, &t, &set, &pos); printf("FindChar ci_e st=%08lx pos=%u\n", st, pos);
      USTR set2 = mku(L"\u00e9", -1), t2 = mku(L"AB\u00c9C", -1); pos = 0xabcd; st = pRtlFindCharInUnicodeString(4, &t2, &set2, &pos); printf("FindChar ci_e2 st=%08lx pos=%u\n", st, pos);
      USTR set3 = mku(L"B", -1); pos = 0xabcd; st = pRtlFindCharInUnicodeString(6, &t2, &set3, &pos); printf("FindChar ci_compl st=%08lx pos=%u\n", st, pos); }
    { USTR set = mku(L"o", -1); st = pRtlFindCharInUnicodeString(0, &s, &set, NULL); printf("FindChar nullpos st=%08lx\n", st); }

    USTR full = mku(L"Hello World World", -1);
    const WCHAR *subs[] = {L"World", L"world", L"", L"xyz", L"Hello World World!", L"Hello World World", L"d", L"H", L"lo W"};
    for (int k = 0; k < 9; ++k) for (int ci = 0; ci < 2; ++ci) {
        USTR sub = mku(subs[k], -1); WCHAR *r = pRtlFindUnicodeSubstring(&full, &sub, ci);
        if (r) printf("FindSub %d ci=%d off=%d\n", k, ci, (int)(r - full.Buffer)); else printf("FindSub %d ci=%d null\n", k, ci);
    }
    { USTR e = mku(L"", 0), sub = mku(L"", 0); WCHAR *r = pRtlFindUnicodeSubstring(&e, &sub, 0); printf("FindSub emptyempty %s\n", r ? (r == e.Buffer ? "base" : "other") : "null"); }
    { USTR o = mku(L"abcabc", 11), sub = mku(L"c", 2); WCHAR *r = pRtlFindUnicodeSubstring(&o, &sub, 0); printf("FindSub odd off=%d\n", r ? (int)(r - o.Buffer) : -1);
      USTR sub2 = mku(L"bc", 3); r = pRtlFindUnicodeSubstring(&o, &sub2, 0); printf("FindSub oddsub off=%d\n", r ? (int)(r - o.Buffer) : -1); }
}

static void guid_tests(void) {
    GUID g = {0x01234567, 0x89ab, 0xcdef, {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef}};
    USTR u; NTSTATUS st;
    memset(&u, 0xcc, sizeof u); st = pRtlStringFromGUID(&g, &u); pu("StrFromGUID", st, &u, NULL); pRtlFreeUnicodeString(&u);
    memset(&u, 0xcc, sizeof u); st = pRtlStringFromGUIDEx(&g, &u, TRUE); pu("StrFromGUIDEx alloc", st, &u, NULL); pRtlFreeUnicodeString(&u);
    const USHORT maxes[] = {80, 78, 76, 10, 0};
    for (int j = 0; j < 5; ++j) { static WCHAR b[48]; memset(b, 0xcc, sizeof b); u.Buffer = b; u.Length = 0x1111; u.MaximumLength = maxes[j];
        st = pRtlStringFromGUIDEx(&g, &u, FALSE); printf("StrFromGUIDEx max=%u st=%08lx L=%u M=%u tail=", maxes[j], st, u.Length, u.MaximumLength); hex((char*)b + 72, 10); printf(" head="); hex(b, 6); printf("\n"); }
    struct { const WCHAR *s; int bytes; } in[] = {
        {L"{01234567-89ab-CDEF-0123-456789ABCDEF}", -1}, {L"01234567-89ab-CDEF-0123-456789ABCDEF", -1},
        {L"{01234567-89ab-CDEF-0123-456789ABCDEF}", 74}, {L"{01234567-89ab-CDEF-0123-456789ABCDEF}x", -1},
        {L"{0123456g-89ab-CDEF-0123-456789ABCDEF}", -1}, {L"{01234567-89ab-CDEF-0123x456789ABCDEF}", -1},
        {L"{01234567-89ab-CDEF-0123-456789ABCDEF}", 78}, {L"{01234567-89ab-CDEF-0123-456789ABCDEF}", 77},
        {L"(01234567-89ab-CDEF-0123-456789ABCDEF)", -1}, {L"{01234567-89ab-CDEF-0123-456789ABCDEF)", -1},
        {L"", 0}, {L"{ffffffff-ffff-ffff-ffff-ffffffffffff}", -1}, {L"{01234567-89ab-CDEF-0123-456789ABCDE }", -1},
        {L"{+1234567-89ab-CDEF-0123-456789ABCDEF}", -1}};
    for (int i = 0; i < 14; ++i) {
        USTR s = mku(in[i].s, in[i].bytes); GUID out; memset(&out, 0xcc, sizeof out);
        st = pRtlGUIDFromString(&s, &out); printf("GUIDFromStr %d st=%08lx g=", i, st); hex(&out, 16); printf("\n");
    }
}

static void hash_tests(void) {
    const WCHAR *s[] = {L"", L"a", L"abc", L"Hello World", L"\u00e9\u4e00", L"HELLO WORLD", L"\u0131"};
    NTSTATUS st; ULONG h;
    for (int i = 0; i < 7; ++i) for (int ci = 0; ci < 2; ++ci) for (ULONG alg = 0; alg < 3; ++alg) {
        USTR u = mku(s[i], -1); h = 0xdeadbeef;
        st = pRtlHashUnicodeString(&u, ci, alg, &h); printf("Hash %d ci=%d alg=%lu st=%08lx h=%08lx\n", i, ci, alg, st, h);
    }
    { USTR u = mku(L"abc", 6); h = 0xdeadbeef; st = pRtlHashUnicodeString(&u, 0, 0xffffffff, &h); printf("Hash alg=ffffffff st=%08lx h=%08lx\n", st, h);
      st = pRtlHashUnicodeString(NULL, 0, 0, &h); printf("Hash nullstr st=%08lx\n", st);
      st = pRtlHashUnicodeString(&u, 0, 0, NULL); printf("Hash nullout st=%08lx\n", st);
      USTR o = mku(L"abc", 5); h = 0xdeadbeef; st = pRtlHashUnicodeString(&o, 0, 1, &h); printf("Hash odd st=%08lx h=%08lx\n", st, h);
      st = pRtlHashUnicodeString(&u, 2, 1, &h); printf("Hash ci2 st=%08lx h=%08lx\n", st, h); }
}

static void int_tests(void) {
    struct { const char *s; ULONG base; } c[] = {
        {"123", 0}, {"0x1A", 0}, {"0X1a", 0}, {"0b101", 0}, {"0o17", 0}, {"017", 0}, {"-5", 0}, {"+7", 0}, {"  42", 0}, {"\t42", 0},
        {"ff", 16}, {"FF", 16}, {"12", 3}, {"12", 1}, {"101", 2}, {"17", 8}, {"4294967295", 0}, {"4294967296", 0}, {"99999999999", 0},
        {"abc", 0}, {"", 0}, {"12abc", 0}, {"0x", 0}, {"-0x10", 0}, {"--5", 0}, {"1 2", 0}, {"0x1A", 16}, {"0x1A", 10}, {"z", 36},
        {"19", 8}, {"0b2", 0}, {"\n\v\f\r 9", 0}, {"\x01" "5", 0}, {"0B11", 0}, {"0O7", 0}, {"0x1g", 0}, {"-", 0}, {"+", 0}, {"-4294967295", 0}, {"0b", 0}, {"7", 17}, {"9", 10}};
    const int nc = sizeof c / sizeof c[0];
    NTSTATUS st; ULONG v;
    for (int i = 0; i < nc; ++i) {
        v = 0xdeadbeef; st = pRtlCharToInteger(c[i].s, c[i].base, &v); printf("CharToInt %d st=%08lx v=%08lx\n", i, st, v);
        WCHAR w[32]; int n = (int)strlen(c[i].s); for (int k = 0; k <= n; ++k) w[k] = (unsigned char)c[i].s[k];
        USTR u = mku(w, n * 2); v = 0xdeadbeef; st = pRtlUnicodeStringToInteger(&u, c[i].base, &v); printf("UStrToInt %d st=%08lx v=%08lx\n", i, st, v);
    }
    { USTR u = mku(L"1234", 4); v = 0xdeadbeef; st = pRtlUnicodeStringToInteger(&u, 0, &v); printf("UStrToInt short st=%08lx v=%08lx\n", st, v);
      u = mku(L"12\u0000""34", 10); v = 0xdeadbeef; st = pRtlUnicodeStringToInteger(&u, 0, &v); printf("UStrToInt nul st=%08lx v=%08lx\n", st, v);
      u = mku(L"1\uff12", 4); v = 0xdeadbeef; st = pRtlUnicodeStringToInteger(&u, 0, &v); printf("UStrToInt fullwidth st=%08lx v=%08lx\n", st, v);
      u = mku(L"12", 3); v = 0xdeadbeef; st = pRtlUnicodeStringToInteger(&u, 0, &v); printf("UStrToInt odd st=%08lx v=%08lx\n", st, v);
      u = mku(L"\u00a0" L"5", 4); v = 0xdeadbeef; st = pRtlUnicodeStringToInteger(&u, 0, &v); printf("UStrToInt nbsp st=%08lx v=%08lx\n", st, v);
      u = mku(L"", 0); v = 0xdeadbeef; st = pRtlUnicodeStringToInteger(&u, 0, &v); printf("UStrToInt empty st=%08lx v=%08lx\n", st, v); }

    struct { ULONG v, base; LONG len; } it[] = {{123, 10, 16}, {123, 0, 16}, {0xABCD, 16, 16}, {5, 2, 16}, {8, 8, 16}, {123, 10, 3}, {123, 10, 2},
        {123, 7, 16}, {0, 10, 16}, {0xFFFFFFFF, 10, 16}, {123, 10, 0}, {123, 10, -1}, {0xFFFFFFFF, 2, 33}, {0xFFFFFFFF, 2, 32}, {123, 10, 4}, {0x80000000, 10, 16}, {123, 1, 16}, {123, 36, 16}};
    for (int i = 0; i < (int)(sizeof it / sizeof it[0]); ++i) {
        memset(g_buf, 0xcc, 40); st = pRtlIntegerToChar(it[i].v, it[i].base, it[i].len, (char*)g_buf);
        printf("IntToChar %d st=%08lx d=", i, st); hex(g_buf, 34); printf("\n");
    }
    { memset(g_buf, 0xcc, 40); st = pRtlIntegerToChar(123, 10, 16, NULL); printf("IntToChar nullbuf st=%08lx\n", st); }
    struct { LONGLONG v; ULONG base; LONG len; } lt[] = {{123, 10, 32}, {0x123456789ABCDEFLL, 16, 32}, {-1, 10, 32}, {-1, 16, 32}, {-1, 2, 70}, {-1, 2, 64}, {123, 10, 3}, {123, 10, 2},
        {123, 7, 32}, {0, 0, 32}, {-5, 10, 32}, {123, 10, -1}, {123, 8, 32}, {0x8000000000000000LL, 10, 32}};
    for (int i = 0; i < (int)(sizeof lt / sizeof lt[0]); ++i) {
        LARGE_INTEGER li; li.QuadPart = lt[i].v; memset(g_buf, 0xcc, 72); st = pRtlLargeIntegerToChar(&li, lt[i].base, lt[i].len, (char*)g_buf);
        printf("LIntToChar %d st=%08lx d=", i, st); hex(g_buf, 66); printf("\n");
    }
    struct { ULONGLONG v; ULONG base; USHORT max; } ut[] = {{123, 10, 32}, {123, 0, 32}, {123, 10, 8}, {123, 10, 6}, {123, 10, 4}, {0xABCD, 16, 32}, {5, 2, 32}, {123, 7, 32}, {0, 10, 32}, {0xFFFFFFFF, 10, 32}, {123, 10, 7}, {123, 8, 32}, {0x8000000000000000ULL, 10, 64}, {0xFFFFFFFFFFFFFFFFULL, 16, 64}, {0xFFFFFFFFFFFFFFFFULL, 2, 140}};
    for (int i = 0; i < (int)(sizeof ut / sizeof ut[0]); ++i) {
        USTR u;
        if (ut[i].v <= 0xFFFFFFFFULL) { memset(g_wbuf, 0xcc, 80); u.Buffer = g_wbuf; u.Length = 0x1111; u.MaximumLength = ut[i].max;
            st = pRtlIntegerToUnicodeString((ULONG)ut[i].v, ut[i].base, &u); printf("IntToU %d st=%08lx L=%u M=%u d=", i, st, u.Length, u.MaximumLength); hex(g_wbuf, 24); printf("\n"); }
        memset(g_wbuf, 0xcc, 160); u.Buffer = g_wbuf; u.Length = 0x1111; u.MaximumLength = ut[i].max;
        st = pRtlInt64ToUnicodeString(ut[i].v, ut[i].base, &u); printf("Int64ToU %d st=%08lx L=%u M=%u d=", i, st, u.Length, u.MaximumLength); hex(g_wbuf, 24); printf(" end="); hex((char*)g_wbuf + 120, 12); printf("\n");
    }
}

static void validate_tests(void) {
    struct { USHORT l, m; int buf; } v[] = {{6, 8, 1}, {7, 8, 1}, {8, 6, 1}, {0, 0, 0}, {2, 2, 0}, {6, 7, 1}, {0, 2, 0}, {0, 0, 1}, {0xfffe, 0xfffe, 1}, {0xffff, 0xffff, 1}, {0, 0xffff, 1}};
    for (int i = 0; i < 11; ++i) for (ULONG f = 0; f < 3; ++f) {
        USTR u; u.Length = v[i].l; u.MaximumLength = v[i].m; u.Buffer = v[i].buf ? g_wbuf : NULL;
        printf("Validate %d f=%lu st=%08lx\n", i, f, pRtlValidateUnicodeString(f, &u));
    }
    printf("Validate null st=%08lx\n", pRtlValidateUnicodeString(0, NULL));
    printf("Validate null f1 st=%08lx\n", pRtlValidateUnicodeString(1, NULL));
}

static void itu(const char *tag, const void *b, int n) {
    BOOLEAN r0 = pRtlIsTextUnicode(b, n, NULL);
    int all = 0xffff; BOOLEAN ra = pRtlIsTextUnicode(b, n, &all);
    printf("IsText %s n=%d null=%d all=%d/%04x", tag, n, r0, ra, all);
    for (int bit = 0; bit < 16; ++bit) { int m = 1 << bit; BOOLEAN r = pRtlIsTextUnicode(b, n, &m); if (r || m) printf(" [%x:%d/%x]", 1 << bit, r, m); }
    int z = 0; BOOLEAN rz = pRtlIsTextUnicode(b, n, &z); printf(" zero=%d/%x\n", rz, z);
}

static void istext_tests(void) {
    static unsigned char b[1024];
    const WCHAR *t = L"Hello World, this is a test.";
    int n = (int)wcslen(t) * 2;
    itu("ascii16", t, n);
    for (int i = 0; i < n; i += 2) { b[i] = ((unsigned char*)t)[i + 1]; b[i + 1] = ((unsigned char*)t)[i]; } itu("rev_ascii16", b, n);
    b[0] = 0xff; b[1] = 0xfe; memcpy(b + 2, t, n); itu("bom", b, n + 2);
    b[0] = 0xfe; b[1] = 0xff; for (int i = 0; i < n; i += 2) { b[i + 2] = ((unsigned char*)t)[i + 1]; b[i + 3] = ((unsigned char*)t)[i]; } itu("rev_bom", b, n + 2);
    itu("bom_only", "\xff\xfe", 2); itu("rev_bom_only", "\xfe\xff", 2);
    const char *a = "Hello World, this is a test."; itu("ansi", a, (int)strlen(a));
    itu("ansi_short", "Hi", 2); itu("ansi4", "Hiya", 4);
    const WCHAR *cjk = L"\u4e00\u4e8c\u4e09\u56db\u4e94\u516d\u4e03\u516b\u4e5d\u5341"; itu("cjk", cjk, 20);
    const WCHAR *crlf = L"line1\r\nline2\r\n"; itu("crlf", crlf, (int)wcslen(crlf) * 2);
    for (int i = 0; i < (int)wcslen(crlf) * 2; i += 2) { b[i] = ((unsigned char*)crlf)[i + 1]; b[i + 1] = ((unsigned char*)crlf)[i]; } itu("rev_crlf", b, (int)wcslen(crlf) * 2);
    itu("odd", t, n - 1); itu("one", t, 1); itu("zero", t, 0); itu("two", t, 2); itu("neg", t, -2);
    for (int i = 0; i < 64; ++i) b[i] = (unsigned char)(i * 37 + 11); itu("binary", b, 64);
    memset(b, 0, 64); itu("zeros", b, 64);
    const WCHAR wn[] = L"ab\0cd\0ef"; itu("widenul", wn, 16);
    const WCHAR fffe[] = L"ab\ufffecd"; itu("fffe", fffe, 10);
    const WCHAR ffff[] = L"ab\uffffcd"; itu("ffff", ffff, 10);
    const WCHAR feff[] = L"ab\ufeffcd"; itu("feff_mid", feff, 10);
    const WCHAR space[] = L"          "; itu("spaces", space, 20);
    const WCHAR tab[] = L"a\tb\tc\td"; itu("tabs", tab, 14);
    const WCHAR nl[] = L"a\nb\nc\nd"; itu("newlines", nl, 14);
    const WCHAR x0d0a[] = { 0x0a0d, 0x0a0d, 0x0041, 0 }; itu("0a0d", x0d0a, 6);
    const char *a2 = "\r\n\r\n\r\n\r\n"; itu("ansi_crlf", a2, 8);
    const char *amix = "ab\0\0cd"; itu("ansi_nulls", amix, 6);
    const WCHAR lat[] = L"\u00e9t\u00e9 \u00e0 Paris, tr\u00e8s chaud"; itu("latin1", lat, (int)wcslen(lat) * 2);
    const WCHAR cyr[] = L"\u041f\u0440\u0438\u0432\u0435\u0442 \u043c\u0438\u0440"; itu("cyrillic", cyr, (int)wcslen(cyr) * 2);
    /* statistics sweep: k ASCII16 letters followed by (16-k) random-ish high units */
    for (int k = 0; k <= 16; ++k) {
        WCHAR w[16]; for (int i = 0; i < 16; ++i) w[i] = i < k ? (WCHAR)('a' + i) : (WCHAR)(0x8000 + i * 0x1111);
        char tag[32]; sprintf(tag, "sweep%d", k); itu(tag, w, 32);
    }
    /* high-byte diversity sweep: units with high byte = 0x30..0x30+k */
    for (int k = 1; k <= 8; ++k) {
        WCHAR w[32]; for (int i = 0; i < 32; ++i) w[i] = (WCHAR)(((0x30 + (i % k)) << 8) | (0x41 + i));
        char tag[32]; sprintf(tag, "hidiv%d", k); itu(tag, w, 64);
    }
    for (int k = 1; k <= 8; ++k) {
        WCHAR w[32]; for (int i = 0; i < 32; ++i) w[i] = (WCHAR)(((0x41 + i) << 8) | (0x30 + (i % k)));
        char tag[32]; sprintf(tag, "lodiv%d", k); itu(tag, w, 64);
    }
    /* ASCII16 then one non-ASCII */
    { WCHAR w[10]; for (int i = 0; i < 10; ++i) w[i] = 'a' + i; w[5] = 0x0100; itu("ascii16_one_hi", w, 20); w[5] = 0x00e9; itu("ascii16_e9", w, 20); w[5] = 0x0d00; itu("ascii16_rev_cr", w, 20); w[5] = 0x2000; itu("ascii16_rev_space", w, 20); }
    { char s[300]; for (int i = 0; i < 300; ++i) s[i] = 'a' + (i % 26); itu("ansi300", s, 300); WCHAR w[150]; for (int i = 0; i < 150; ++i) w[i] = 'a' + (i % 26); itu("ascii16_300", w, 300); }
    /* longer than 256 bytes: only a prefix examined? */
    { WCHAR w[400]; for (int i = 0; i < 400; ++i) w[i] = 'a' + (i % 26); for (int i = 200; i < 400; ++i) w[i] = (WCHAR)(0x8000 + i * 0x0101); itu("prefix_then_bin", w, 800); }
    { WCHAR w[400]; for (int i = 0; i < 400; ++i) w[i] = (WCHAR)(0x8000 + i * 0x0101); for (int i = 200; i < 400; ++i) w[i] = 'a' + (i % 26); itu("bin_then_text", w, 800); }
    /* DBCS lead byte: only with DBCS ACP, report anyway */
    itu("dbcsish", "\x82\xa0\x82\xa2", 4);
}

static void customcp_tests(void) {
    /* layout of a real NLS table as parsed by RtlInitCodePageTable */
    for (int k = 0; k < 2; ++k) {
        const char *path = k ? "C:\\Windows\\System32\\C_932.NLS" : "C:\\Windows\\System32\\C_1252.NLS";
        HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) { printf("CustomCP %d open failed\n", k); continue; }
        DWORD size = GetFileSize(f, NULL), got = 0; USHORT *data = HeapAlloc(GetProcessHeap(), 0, size);
        ReadFile(f, data, size, &got, NULL); CloseHandle(f);
        CPTABLEINFO info; memset(&info, 0xcc, sizeof info); pRtlInitCodePageTable(data, &info);
        printf("CustomCP %d cp=%u max=%u def=%04x unidef=%04x tdef=%04x tunidef=%04x dbcscp=%u lead=", k, info.CodePage, info.MaximumCharacterSize, info.DefaultChar, info.UniDefaultChar, info.TransDefaultChar, info.TransUniDefaultChar, info.DBCSCodePage);
        hex(info.LeadByte, 12);
        printf(" mb=%d wc=%d rng=%d off=%d sizeof=%u\n", (int)((char*)info.MultiByteTable - (char*)data), (int)((char*)info.WideCharTable - (char*)data),
               info.DBCSRanges ? (int)((char*)info.DBCSRanges - (char*)data) : -1, info.DBCSOffsets ? (int)((char*)info.DBCSOffsets - (char*)data) : -1, (unsigned)sizeof info);
        if (info.DBCSOffsets) printf("CustomCP %d offs[0]=%04x offs[0x81]=%04x offs[0x82]=%04x mb[0x81]=%04x\n", k, info.DBCSOffsets[0], info.DBCSOffsets[0x81], info.DBCSOffsets[0x82], info.MultiByteTable[0x81]);
        const char *in = k ? "a\x82\xa0\x82" : "a\x80\xff\x81";
        ULONG n; NTSTATUS st; memset(g_wbuf, 0xcc, 16);
        n = 0xdead; st = pRtlCustomCPToUnicodeN(&info, g_wbuf, 16, &n, in, 4); printf("CustomCPToUN %d st=%08lx n=%lu d=", k, st, n); hex(g_wbuf, 12); printf("\n");
        n = 0xdead; memset(g_wbuf, 0xcc, 16); st = pRtlCustomCPToUnicodeN(&info, g_wbuf, 2, &n, in, 4); printf("CustomCPToUN %d cap2 st=%08lx n=%lu d=", k, st, n); hex(g_wbuf, 12); printf("\n");
        n = 0xdead; memset(g_wbuf, 0xcc, 16); st = pRtlCustomCPToUnicodeN(&info, g_wbuf, 3, &n, in, 4); printf("CustomCPToUN %d cap3 st=%08lx n=%lu d=", k, st, n); hex(g_wbuf, 12); printf("\n");
        const WCHAR *w = L"a\u3042\u20ac\u4e00\u00e9z";
        n = 0xdead; memset(g_buf, 0xcc, 16); st = pRtlUnicodeToCustomCPN(&info, (char*)g_buf, 16, &n, w, 12); printf("UToCustomCPN %d st=%08lx n=%lu d=", k, st, n); hex(g_buf, 14); printf("\n");
        n = 0xdead; memset(g_buf, 0xcc, 16); st = pRtlUnicodeToCustomCPN(&info, (char*)g_buf, 2, &n, w, 12); printf("UToCustomCPN %d cap2 st=%08lx n=%lu d=", k, st, n); hex(g_buf, 14); printf("\n");
        n = 0xdead; memset(g_buf, 0xcc, 16); st = pRtlUnicodeToCustomCPN(&info, (char*)g_buf, 16, &n, w, 11); printf("UToCustomCPN %d odd st=%08lx n=%lu d=", k, st, n); hex(g_buf, 14); printf("\n");
        n = 0xdead; memset(g_buf, 0xcc, 16); st = pRtlUpcaseUnicodeToCustomCPN(&info, (char*)g_buf, 16, &n, w, 12); printf("UpUToCustomCPN %d st=%08lx n=%lu d=", k, st, n); hex(g_buf, 14); printf("\n");
        n = 0xdead; memset(g_buf, 0xcc, 16); st = pRtlUnicodeToCustomCPN(&info, (char*)g_buf, 16, NULL, w, 12); printf("UToCustomCPN %d nulln st=%08lx\n", k, st);
        HeapFree(GetProcessHeap(), 0, data);
    }
    /* a synthetic SBCS table */
    static USHORT mb[256]; static unsigned char wc[65536];
    for (int i = 0; i < 256; ++i) mb[i] = (USHORT)(i < 0x80 ? i : 0x0400 + i);
    memset(wc, '#', sizeof wc); for (int i = 0; i < 256; ++i) wc[mb[i]] = (unsigned char)i;
    CPTABLEINFO s; memset(&s, 0, sizeof s); s.CodePage = 9999; s.MaximumCharacterSize = 1; s.DefaultChar = '#'; s.UniDefaultChar = 0x25a1; s.TransDefaultChar = '#'; s.TransUniDefaultChar = 0x25a1;
    s.MultiByteTable = mb; s.WideCharTable = wc;
    ULONG n; NTSTATUS st;
    n = 0xdead; memset(g_wbuf, 0xcc, 16); st = pRtlCustomCPToUnicodeN(&s, g_wbuf, 16, &n, "a\x80\xff", 3); printf("SynthToUN st=%08lx n=%lu d=", st, n); hex(g_wbuf, 8); printf("\n");
    n = 0xdead; memset(g_buf, 0xcc, 16); st = pRtlUnicodeToCustomCPN(&s, (char*)g_buf, 16, &n, L"a\u0480\u04ffb\u0461", 10); printf("SynthToCP st=%08lx n=%lu d=", st, n); hex(g_buf, 8); printf("\n");
    n = 0xdead; memset(g_buf, 0xcc, 16); st = pRtlUpcaseUnicodeToCustomCPN(&s, (char*)g_buf, 16, &n, L"a\u0480\u04ffb\u0461", 10); printf("SynthUpToCP st=%08lx n=%lu d=", st, n); hex(g_buf, 8); printf("\n");
}

static int fault_case(int k) {
    STR a = mk("abc", -1); USTR u = mku(L"abc", -1); ULONG v; GUID g;
    switch (k) {
    case 0: pRtlInitAnsiString(NULL, "a"); return 0x1234;
    case 1: return pRtlAnsiStringToUnicodeString(&u, NULL, TRUE);
    case 2: return pRtlAnsiStringToUnicodeString(NULL, &a, TRUE);
    case 3: return pRtlCompareUnicodeString(NULL, &u, 0);
    case 4: pRtlFreeAnsiString(NULL); return 0x1234;
    case 5: return pRtlUnicodeStringToInteger(&u, 0, NULL);
    case 6: return pRtlCharToInteger(NULL, 0, &v);
    case 7: pRtlCopyUnicodeString(NULL, &u); return 0x1234;
    case 8: return pRtlEqualUnicodeString(NULL, &u, 0);
    case 9: return pRtlUpcaseUnicodeString(NULL, &u, TRUE);
    case 10: return pRtlAnsiStringToUnicodeSize(NULL);
    case 11: return pRtlUnicodeToMultiByteN(NULL, 10, &v, L"abc", 6);
    case 12: return pRtlMultiByteToUnicodeN(g_wbuf, 10, NULL, NULL, 3);
    case 13: return pRtlGUIDFromString(NULL, &g);
    case 14: return pRtlStringFromGUID(NULL, &u);
    case 15: return pRtlHashUnicodeString(NULL, 0, 0, &v);
    case 16: return pRtlValidateUnicodeString(0, NULL);
    case 17: return pRtlIntegerToChar(1, 10, 16, NULL);
    case 18: return pRtlIsTextUnicode(NULL, 10, NULL);
    case 19: return pRtlDuplicateUnicodeString(0, NULL, &u);
    case 20: return pRtlFindCharInUnicodeString(0, NULL, &u, (USHORT*)&v);
    case 21: return pRtlAppendUnicodeToString(&u, NULL);
    case 22: pRtlEraseUnicodeString(NULL); return 0x1234;
    case 23: return pRtlUnicodeToUTF8N(NULL, 0, NULL, L"abc", 2);
    case 24: return pRtlCreateUnicodeString(&u, NULL);
    case 25: return pRtlInitUnicodeStringEx(NULL, L"a");
    case 26: return pRtlAnsiCharToUnicodeChar(NULL);
    case 27: pRtlUpperString(NULL, &a); return 0x1234;
    case 28: return pRtlCompareUnicodeStrings(NULL, 0, NULL, 0, 0);
    case 29: return (int)(INT_PTR)pRtlFindUnicodeSubstring(NULL, &u, 0);
    case 30: { USTR nb = {6, 6, NULL}; STR o; return pRtlUnicodeStringToAnsiString(&o, &nb, TRUE); }
    case 31: return pRtlIntegerToUnicodeString(1, 10, NULL);
    case 32: return pRtlInitAnsiStringEx(NULL, "a");
    case 33: return pRtlInitAnsiStringEx(NULL, NULL);
    case 34: pRtlInitUnicodeStringEx(NULL, NULL); return 0x1234;
    case 35: return pRtlCreateUnicodeStringFromAsciiz(&u, NULL);
    case 36: return pRtlIsTextUnicode(NULL, 0, NULL);
    case 37: { int r = 0xffff; return pRtlIsTextUnicode(NULL, 10, &r); }
    case 38: return pRtlUnicodeToMultiByteN((char*)g_buf, 10, &v, NULL, 0);
    case 39: return pRtlUnicodeToMultiByteSize(NULL, L"abc", 6);
    case 40: return pRtlMultiByteToUnicodeN(NULL, 0, &v, "abc", 3);
    case 41: return pRtlMultiByteToUnicodeN(NULL, 10, &v, "abc", 3);
    case 42: return pRtlDuplicateUnicodeString(0, &u, NULL);
    case 43: { STR o = {0, 10, NULL}; return pRtlUnicodeStringToAnsiString(&o, &u, FALSE); }
    case 44: { STR o = {0, 0, NULL}; USTR e = {0, 0, NULL}; return pRtlUnicodeStringToAnsiString(&o, &e, FALSE); }
    case 45: return pRtlGUIDFromString(&u, NULL);
    case 46: return pRtlCompareString(&a, NULL, 0);
    case 47: pRtlFreeUnicodeString(NULL); return 0x1234;
    case 48: return pRtlConsoleMultiByteToUnicodeN(g_wbuf, 100, &v, "ab", 2, NULL);
    case 49: return pRtlUnicodeToUTF8N((char*)g_buf, 10, NULL, L"ab", 4);
    }
    return 0x5555;
}
#define NFAULT 50

int main(int argc, char **argv) {
    setvbuf(stdout, 0, _IONBF, 0);
    load();
    if (argc == 3 && !strcmp(argv[1], "fault")) return fault_case(atoi(argv[2]));
    printf("ptr=%u acp=%u oemcp=%u\n", (unsigned)sizeof(void*), GetACP(), GetOEMCP());
    init_tests(); char_tests(); size_tests(); n_tests(); conv_tests(); cmp_tests(); copy_tests(); create_tests();
    find_tests(); guid_tests(); hash_tests(); int_tests(); validate_tests(); istext_tests(); customcp_tests();
    char self[MAX_PATH]; GetModuleFileNameA(NULL, self, MAX_PATH);
    for (int k = 0; k < NFAULT; ++k) {
        char cmd[MAX_PATH + 32]; sprintf(cmd, "\"%s\" fault %d", self, k);
        STARTUPINFOA si; PROCESS_INFORMATION pi; memset(&si, 0, sizeof si); si.cb = sizeof si;
        SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
        if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { printf("fault %d spawn failed\n", k); continue; }
        WaitForSingleObject(pi.hProcess, 10000); DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
        printf("fault %d exit=%08lx\n", k, code); CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    }
    printf("done\n");
    return 0;
}
