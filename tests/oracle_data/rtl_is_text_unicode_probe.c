/* rtl_is_text_unicode_probe.c -- RtlIsTextUnicode parametric families on
 * Windows (x64 and x86 builds). Each line: tag, return value, and the
 * output mask for an all-tests request (0xffff).
 * Outputs: rtl_is_text_unicode_probe.expected (x64), .x86.expected (x86).
 */
#include <windows.h>
#include <stdio.h>

typedef BOOLEAN (WINAPI *itu_t)(const void*, INT, INT*);
static itu_t p;
static void t(const char *tag, const WCHAR *w, int n) {
    int m = 0xffff; BOOLEAN r = p(w, n, &m);
    printf("%s r=%d m=%04x\n", tag, r, m);
}

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    p = (itu_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlIsTextUnicode");
    printf("ptr=%u\n", (unsigned)sizeof(void*));
    WCHAR w[64]; char tag[64];
    /* G1: one WCHAR (n=2) */
    const int g1[] = {0x0000, 0x0001, 0x0009, 0x000d, 0x0020, 0x0041, 0x0048, 0x007e, 0x007f, 0x0080, 0x00ff, 0x0100, 0x0d00,
                      0x2000, 0x3000, 0x4100, 0x4800, 0x6948, 0x4e00, 0x0a0d, 0x0d0a, 0xfeff, 0xfffe, 0xffff, 0x1234, 0x4141};
    for (int i = 0; i < (int)(sizeof g1 / sizeof g1[0]); ++i) { w[0] = (WCHAR)g1[i]; w[1] = 0x4141; sprintf(tag, "G1 %04x", g1[i]); t(tag, w, 2); }
    /* G2: two ASCII characters */
    const int v[] = {0x01, 0x09, 0x10, 0x20, 0x30, 0x40, 0x41, 0x50, 0x60, 0x61, 0x70, 0x7a, 0x7e};
    const int nv = sizeof v / sizeof v[0];
    for (int a = 0; a < nv; ++a) for (int b = 0; b < nv; ++b) { w[0] = (WCHAR)v[a]; w[1] = (WCHAR)v[b]; w[2] = 0x4141; sprintf(tag, "G2 %02x %02x", v[a], v[b]); t(tag, w, 4); }
    /* G3: three ASCII characters */
    for (int x = 0x01; x < 0x7f; x += 5) {
        w[0] = 0x61; w[1] = (WCHAR)x; w[2] = 0x61; w[3] = 0x4141; sprintf(tag, "G3 a %02x a", x); t(tag, w, 6);
        w[0] = (WCHAR)x; w[1] = 0x61; w[2] = (WCHAR)x; sprintf(tag, "G3 %02x a %02x", x, x); t(tag, w, 6);
        w[0] = 0x61; w[1] = 0x61; w[2] = (WCHAR)x; sprintf(tag, "G3 a a %02x", x); t(tag, w, 6);
        w[0] = 0x20; w[1] = (WCHAR)x; w[2] = 0x7e; sprintf(tag, "G3 20 %02x 7e", x); t(tag, w, 6);
    }
    /* G4: a candidate value at each position of an 8-char ASCII base */
    const int g4[] = {0x0000, 0x0a0d, 0x0d0a, 0xfffe, 0xffff, 0xfeff, 0x000d, 0x000a, 0x0009, 0x0020, 0x3000, 0x0d00, 0x0a00, 0x0900, 0x2000, 0x007f, 0x0080, 0x0100};
    for (int k = 0; k < (int)(sizeof g4 / sizeof g4[0]); ++k) for (int pos = 0; pos < 8; ++pos) {
        for (int i = 0; i < 8; ++i) w[i] = (WCHAR)('a' + i); w[8] = 0x4141; w[pos] = (WCHAR)g4[k];
        sprintf(tag, "G4 %04x @%d", g4[k], pos); t(tag, w, 16);
    }
    /* G5: one zero byte at each byte offset of 8 units 0x4141 */
    for (int j = 0; j < 16; ++j) { for (int i = 0; i < 9; ++i) w[i] = 0x4141; ((unsigned char*)w)[j] = 0; sprintf(tag, "G5 zero@%d", j); t(tag, w, 16); }
    for (int j = 0; j < 16; ++j) { for (int i = 0; i < 9; ++i) w[i] = 0x4141; ((unsigned char*)w)[j] = 0; sprintf(tag, "G5 odd zero@%d", j); t(tag, w, 15); }
    /* G6: statistics boundary, constant units */
    const int h[] = {10, 10, 10, 29, 30, 31, 0x20, 0x20, 0x20};
    const int l[] = {29, 30, 31, 10, 10, 10, 0x5f, 0x60, 0x61};
    for (int k = 0; k < 9; ++k) for (int len = 1; len <= 8; len *= 2) {
        for (int i = 0; i < len; ++i) w[i] = (WCHAR)((h[k] << 8) | l[k]); w[len] = 0x4141;
        sprintf(tag, "G6 h=%02x l=%02x n=%d", h[k], l[k], len); t(tag, w, len * 2);
    }
    /* G7: CRLF-as-one-unit families */
    for (int k = 1; k <= 4; ++k) { for (int i = 0; i < k; ++i) w[i] = 0x0a0d; w[k] = 0x41; w[k + 1] = 0x41; sprintf(tag, "G7 crlf%d+A", k); t(tag, w, (k + 1) * 2); sprintf(tag, "G7 crlf%d+AA", k); t(tag, w, (k + 2) * 2); }
    { WCHAR x[] = {0x41, 0x0a0d, 0x41, 0x41}; t("G7 A crlf A", x, 6); t("G7 A crlf A A", x, 8); }
    { WCHAR x[] = {0x0a0d, 0x41, 0x0a0d, 0x41}; t("G7 crlf A crlf A", x, 8); }
    { WCHAR x[] = {0x0d0a, 0x0d0a, 0x41, 0x41}; t("G7 lfcr lfcr A", x, 6); }
    /* G8: longer ASCII text with one change */
    for (int pos = 0; pos < 12; ++pos) { for (int i = 0; i < 12; ++i) w[i] = (WCHAR)('a' + (i * 5) % 26); w[12] = 0x4141; w[pos] = 'A'; sprintf(tag, "G8 upper@%d", pos); t(tag, w, 24); }
    for (int i = 0; i < 12; ++i) w[i] = (WCHAR)('a' + (i * 5) % 26); t("G8 base", w, 24);
    printf("done\n");
    return 0;
}
