/* rtl_is_text_unicode_tail_probe.c -- does RtlIsTextUnicode look past the
 * buffer or at its alignment? Controls the bytes after the counted region
 * and the start alignment. Outputs: rtl_is_text_unicode_tail_probe.expected
 * (x64) and .x86.expected (x86).
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef BOOLEAN (WINAPI *itu_t)(const void*, INT, INT*);
static itu_t p;
static __declspec(align(64)) unsigned char arena[512];
static void t(const char *tag, const void *b, int n) {
    int m = 0xffff; BOOLEAN r = p(b, n, &m);
    printf("%s r=%d m=%04x\n", tag, r, m);
}
static WCHAR *at(int off) { memset(arena, 0xee, sizeof arena); return (WCHAR*)(arena + 64 + off); }

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    p = (itu_t)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlIsTextUnicode");
    printf("ptr=%u\n", (unsigned)sizeof(void*));
    char tag[80];
    const int beyond[] = {0x0000, 0x0041, 0x00a0, 0x4141, 0x4100, 0x0100, 0x00ff, 0xeeee};
    const int offs[] = {0, 2, 4, 6, 8, 1};
    for (int o = 0; o < 6; ++o) for (int b = 0; b < 8; ++b) {
        WCHAR *w = at(offs[o]); for (int i = 0; i < 8; ++i) w[i] = (WCHAR)('a' + i);
        if (b != 7) w[8] = (WCHAR)beyond[b];
        sprintf(tag, "H1 off=%d beyond=%04x", offs[o], beyond[b]); t(tag, w, 16);
    }
    const int lastv[] = {0x68, 0x7f, 0x00, 0x30, 0x50, 0x60, 0x66, 0x67, 0x69, 0x6a, 0x70, 0x78, 0x41, 0x61};
    for (int b = 0; b < 3; ++b) for (int k = 0; k < 14; ++k) {
        WCHAR *w = at(0); for (int i = 0; i < 8; ++i) w[i] = (WCHAR)('a' + i); w[7] = (WCHAR)lastv[k];
        w[8] = (WCHAR)(b == 0 ? 0x4141 : b == 1 ? 0x0000 : 0x0061);
        sprintf(tag, "H2 beyond=%04x last=%02x", w[8], lastv[k]); t(tag, w, 16);
    }
    for (int n = 4; n <= 12; ++n) for (int j = 0; j < n; ++j) {
        unsigned char *b = (unsigned char*)at(0); memset(b, 0x41, 32); b[j] = 0;
        sprintf(tag, "H3 n=%d zero@%d", n, j); t(tag, b, n);
    }
    const int pv[] = {0x01, 0x20, 0x41, 0x61, 0x7e};
    for (int bb = 0; bb < 2; ++bb) for (int a = 0; a < 5; ++a) for (int c = 0; c < 5; ++c) {
        WCHAR *w = at(0); w[0] = (WCHAR)pv[a]; w[1] = (WCHAR)pv[c]; w[2] = (WCHAR)(bb ? 0x0000 : 0x4141);
        sprintf(tag, "H4 beyond=%04x %02x %02x", w[2], pv[a], pv[c]); t(tag, w, 4);
    }
    for (int bb = 0; bb < 2; ++bb) for (int k = 1; k <= 12; ++k) {
        WCHAR *w = at(0); for (int i = 0; i < k; ++i) w[i] = 'a'; w[k] = (WCHAR)(bb ? 0x0000 : 0x4141);
        sprintf(tag, "H5 beyond=%04x a*%d", w[k], k); t(tag, w, 2 * k);
    }
    /* sequences 'a'.. with clean tails */
    for (int bb = 0; bb < 2; ++bb) for (int k = 2; k <= 30; ++k) {
        WCHAR *w = at(0); for (int i = 0; i < k; ++i) w[i] = (WCHAR)('a' + i % 26); w[k] = (WCHAR)(bb ? 0x0000 : 0x4141);
        sprintf(tag, "H6 beyond=%04x seq%d", w[k], k); t(tag, w, 2 * k);
    }
    printf("done\n");
    return 0;
}
