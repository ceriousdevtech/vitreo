// TlsAlloc slot-reservation probe (no C runtime: -nostdlib, own entry point,
// so only Windows itself has touched the TLS bitmaps before we look).
//
//   i686-w64-mingw32-gcc   -O0 -nostdlib -e _entry -o tls_slots_32.exe tls_reserved_slots_probe.c -lkernel32
//   x86_64-w64-mingw32-gcc -O0 -nostdlib -e entry -o tls_slots_64.exe tls_reserved_slots_probe.c -lkernel32
//   ssh -4 winoracle 'C:\vprobe\tls_slots_32.exe' > ../../../oracle_data/tls_reserved_slots_probe32.expected
//   ssh -4 winoracle 'C:\vprobe\tls_slots_64.exe' > ../../../oracle_data/tls_reserved_slots_probe64.expected
//
// Rows (tab-separated, hex):
//   b <sizeof(void*)>
//   bitmap <word index 0..1> <PEB.TlsBitmapBits word at entry>
//   xbitmap <word index 0..31> <PEB.TlsExpansionBitmapBits word at entry>
//   alloc <count> <first index> <last index> <indices never returned below 0x440, comma list>
//   refree <index freed> <index TlsAlloc returns next>
//   slot16 <TlsSetValue(16, x) result> <GetLastError>
//   freereserved <slot> <TlsFree result> <GetLastError> <PEB bitmap word 0 after> <next TlsAlloc>
#include <windows.h>

static HANDLE out;
static void put(const char* s) { DWORD n; WriteFile(out, s, lstrlenA(s), &n, 0); }
static void hex(unsigned long long v) { char b[17]; int i = 16; b[i] = 0; do { b[--i] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v); put(b + i); }
static void tab(unsigned long long v) { put("\t"); hex(v); }

static unsigned char* peb(void) {
#ifdef _WIN64
    return (unsigned char*)__readgsqword(0x60);
#else
    return (unsigned char*)__readfsdword(0x30);
#endif
}

void entry(void) {
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    put("b"); tab(sizeof(void*)); put("\n");
    unsigned char* p = peb();
#ifdef _WIN64
    unsigned* bits = (unsigned*)(p + 0x80);
    unsigned* xbits = (unsigned*)(p + 0x240);
#else
    unsigned* bits = (unsigned*)(p + 0x44);
    unsigned* xbits = (unsigned*)(p + 0x154);
#endif
    for (int i = 0; i < 2; ++i) { put("bitmap"); tab(i); tab(bits[i]); put("\n"); }
    for (int i = 0; i < 32; ++i) { put("xbitmap"); tab(i); tab(xbits[i]); put("\n"); }

    static unsigned char seen[0x440];
    DWORD first = TLS_OUT_OF_INDEXES, last = 0, count = 0, idx;
    while ((idx = TlsAlloc()) != TLS_OUT_OF_INDEXES) {
        if (first == TLS_OUT_OF_INDEXES) first = idx;
        last = idx; ++count;
        if (idx < 0x440) seen[idx] = 1;
    }
    put("alloc"); tab(count); tab(first); tab(last); put("\t");
    int any = 0;
    for (int i = 0; i < 0x440; ++i) if (!seen[i]) { if (any) put(","); hex(i); any = 1; }
    if (!any) put("-");
    put("\n");

    // Free a low and a high slot; TlsAlloc must return the lowest free one.
    DWORD a = first + 3, b2 = 0x100;
    TlsFree(b2); TlsFree(a);
    put("refree"); tab(a); tab(TlsAlloc()); put("\n");
    put("refree"); tab(b2); tab(TlsAlloc()); put("\n");

    SetLastError(0);
    BOOL ok = TlsSetValue(16, (LPVOID)0x5a5a);
    put("slot16"); tab(ok); tab(GetLastError()); put("\n");

    // All slots are allocated again here; free each reserved slot and see
    // whether Windows accepts it and whether TlsAlloc then hands it out.
    static const DWORD reserved[] = {16, 0};
    for (int i = 0; i < 2; ++i) {
        SetLastError(0);
        BOOL f = TlsFree(reserved[i]);
        DWORD e = GetLastError();
        put("freereserved"); tab(reserved[i]); tab(f); tab(e); tab(bits[0]); tab(TlsAlloc()); put("\n");
    }
    ExitProcess(0);
}
