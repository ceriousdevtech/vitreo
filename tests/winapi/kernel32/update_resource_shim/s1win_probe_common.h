// Shared CRT-free output helpers for the probe programs.
// Every line is "name ret=<hex> err=<hex>"; the last error is primed with
// 0xDEAD before each call so "untouched on success" is visible.
#ifndef S1WIN_PROBE_COMMON_H
#define S1WIN_PROBE_COMMON_H
#include <windows.h>

static HANDLE g_out;
static void put(const char* s) { DWORD n; WriteFile(g_out, s, lstrlenA(s), &n, 0); }
static void hexn(unsigned long long v, int digits) {
    char b[17]; b[digits] = 0;
    for (int i = digits - 1; i >= 0; --i) { b[i] = "0123456789abcdef"[v & 15]; v >>= 4; }
    put(b);
}
static void dec(long long v) {
    char b[24]; int i = 23; b[i] = 0;
    int neg = v < 0; unsigned long long u = neg ? (unsigned long long)(-v) : (unsigned long long)v;
    do { b[--i] = (char)('0' + u % 10); u /= 10; } while (u);
    if (neg) b[--i] = '-';
    put(b + i);
}
static void line(const char* name, unsigned long long ret, DWORD err) {
    put(name); put(" ret="); hexn(ret, 8); put(" err="); hexn(err, 8); put("\r\n");
}
static void wput(const WCHAR* s) {
    char b[256]; int i = 0;
    for (; s && s[i] && i < 255; ++i) b[i] = (s[i] < 0x80) ? (char)s[i] : '?';
    b[i] = 0; put(b);
}
static void rect_line(const char* name, const RECT* r) {
    put(name); put(" rect="); dec(r->left); put(","); dec(r->top); put(","); dec(r->right); put(","); dec(r->bottom); put("\r\n");
}
static void zero(void* p, unsigned n) { unsigned char* z = (unsigned char*)p; for (unsigned i = 0; i < n; ++i) z[i] = 0; }
static void fill(void* p, unsigned n, unsigned char v) { unsigned char* z = (unsigned char*)p; for (unsigned i = 0; i < n; ++i) z[i] = v; }

#define T(name, expr) do { SetLastError(0xDEAD); unsigned long long r_ = (unsigned long long)(expr); DWORD e_ = GetLastError(); line(name, r_, e_); } while (0)
// For pointer-sized results whose exact value is machine-specific: print only
// whether they are zero.
#define TNZ(name, expr) do { SetLastError(0xDEAD); unsigned long long r_ = (unsigned long long)(ULONG_PTR)(expr); DWORD e_ = GetLastError(); line(name, r_ != 0, e_); } while (0)
#define V(name, expr) line(name, (unsigned long long)(expr), 0)

#if defined(_WIN64)
#define BITS_BANNER "== x64\r\n"
#else
#define BITS_BANNER "== x86\r\n"
#endif

#endif
