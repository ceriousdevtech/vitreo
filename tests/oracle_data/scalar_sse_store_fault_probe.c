// SPDX-License-Identifier: LGPL-2.1-only
//
// What does Windows report, and what does memory hold, after a 1-, 2-, 4- or
// 8-byte SSE store faults? For every offset that straddles a writable page and
// a denied one: the direction (EXCEPTION_RECORD.ExceptionInformation[0]), the
// reported address as an offset from the start of the SECOND page, and how many
// first-page bytes changed. simd_store_fault_probe.expected is the same for 16
// and 32 bytes. The .expected file is the x64 run followed by the x86 run.
//
//   x86_64-w64-mingw32-gcc -O1 -msse4.1 -o ssp64.exe scalar_sse_store_fault_probe.c
//   i686-w64-mingw32-gcc   -O1 -msse4.1 -o ssp32.exe scalar_sse_store_fault_probe.c
//
// MASKMOVDQU ("maskmov-*", by the bytes its mask selects) is recorded for
// whoever implements it next: Windows faults although no selected byte is
// denied, and names the operand's second half when that is denied.

#include <windows.h>
#include <stdio.h>
#include <string.h>

static volatile LONG_PTR g_info0, g_info1;
static volatile int g_faulted;
static volatile unsigned g_len;

static LONG CALLBACK handler(PEXCEPTION_POINTERS ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    g_info0 = (LONG_PTR)ep->ExceptionRecord->ExceptionInformation[0];
    g_info1 = (LONG_PTR)ep->ExceptionRecord->ExceptionInformation[1];
    g_faulted = 1;
#if defined(_WIN64)
    ep->ContextRecord->Rip += g_len;
#else
    ep->ContextRecord->Eip += g_len;
#endif
    return EXCEPTION_CONTINUE_EXECUTION;
}

static __attribute__((aligned(16))) unsigned char g_src[16];
static __attribute__((aligned(16))) unsigned char g_mask[16];

#define STORE(name, store)                                                  \
    static void name(volatile char* p) {                                    \
        __asm__ volatile("movups %2, %%xmm0\n\t"                            \
                         "movl $(2f-1f), %1\n\t"                            \
                         "movl $0x01020304, %%eax\n\t"                      \
                         "1: " store "\n\t"                                 \
                         "2:\n\t"                                           \
                         ::"c"(p), "m"(g_len), "m"(g_src)                   \
                         : "eax", "xmm0", "memory");                        \
    }
#if defined(_WIN64)
#define AT "(%%rcx)"
#else
#define AT "(%%ecx)"
#endif
STORE(movss, "movss %%xmm0, " AT)
STORE(movsd_, "movsd %%xmm0, " AT)
STORE(movlps, "movlps %%xmm0, " AT)
STORE(movhps, "movhps %%xmm0, " AT)
STORE(movlpd, "movlpd %%xmm0, " AT)
STORE(movhpd, "movhpd %%xmm0, " AT)
STORE(movd, "movd %%xmm0, " AT)
STORE(movq, "movq %%xmm0, " AT)
STORE(pextrb, "pextrb $5, %%xmm0, " AT)
STORE(pextrw, "pextrw $3, %%xmm0, " AT)
STORE(pextrd, "pextrd $1, %%xmm0, " AT)
STORE(extractps, "extractps $1, %%xmm0, " AT)
STORE(movnti, "movnti %%eax, " AT)
STORE(stmxcsr, "stmxcsr " AT)
#if defined(_WIN64)
STORE(pextrq, "pextrq $1, %%xmm0, " AT)
#endif
static void maskmovdqu(volatile char* p) {
    __asm__ volatile("movups %2, %%xmm0\n\t"
                     "movups %3, %%xmm1\n\t"
                     "movl $(2f-1f), %1\n\t"
                     "1: maskmovdqu %%xmm1, %%xmm0\n\t"
                     "2:\n\t" ::"D"(p), "m"(g_len), "m"(g_src), "m"(g_mask)
                     : "xmm0", "xmm1", "memory");
}

static void run(const char* what, void (*fn)(volatile char*), char* base, LONG_PTR page, int offset) {
    memset(base + page - 64, 0x77, 64);
    g_faulted = 0;
    g_info0 = g_info1 = -1;
    fn((volatile char*)(base + page + offset));
    int changed = 0;
    for (int i = 0; i < 64; ++i)
        if ((unsigned char)base[page - 64 + i] != 0x77) ++changed;
    if (!g_faulted) printf("%-10s offset=%d: no fault changed=%d\n", what, offset, changed);
    else printf("%-10s offset=%d: write=%ld reported=%+ld changed=%d\n", what, offset, (long)g_info0,
                (long)(g_info1 - (LONG_PTR)(base + page)), changed);
}

int main(void) {
    for (int i = 0; i < 16; ++i) g_src[i] = (unsigned char)(0xA0 + i);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const LONG_PTR page = (LONG_PTR)si.dwPageSize;
    char* base = (char*)VirtualAlloc(NULL, 2 * page, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (base == NULL) return 1;
    AddVectoredExceptionHandler(1, handler);
    static const struct { const char* name; void (*fn)(volatile char*); int size; } forms[] = {
        {"movss", movss, 4}, {"movsd", movsd_, 8}, {"movlps", movlps, 8}, {"movhps", movhps, 8},
        {"movlpd", movlpd, 8}, {"movhpd", movhpd, 8}, {"movd", movd, 4}, {"movq", movq, 8},
        {"pextrb", pextrb, 1}, {"pextrw", pextrw, 2}, {"pextrd", pextrd, 4}, {"extractps", extractps, 4},
        {"movnti", movnti, 4}, {"stmxcsr", stmxcsr, 4},
#if defined(_WIN64)
        {"pextrq", pextrq, 8},
#endif
    };
    static const struct { const char* name; unsigned lo, hi; } masks[] = {
        {"maskmov-all", 0, 16}, {"maskmov-hi4", 12, 16}, {"maskmov-lo4", 0, 4}, {"maskmov-15", 15, 16}};
    DWORD old;
    printf("%s\n", sizeof(void*) == 8 ? "x64" : "x86");
    for (int pass = 0; pass < 2; ++pass) {
        VirtualProtect(base + page, page, pass == 0 ? PAGE_NOACCESS : PAGE_READONLY, &old);
        printf("second page %s\n", pass == 0 ? "NOACCESS" : "READONLY");
        for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); ++f)
            for (int off = 0; off > -forms[f].size; --off) run(forms[f].name, forms[f].fn, base, page, off);
        for (unsigned m = 0; m < sizeof(masks) / sizeof(masks[0]); ++m) {
            for (unsigned i = 0; i < 16; ++i) g_mask[i] = i >= masks[m].lo && i < masks[m].hi ? 0x80 : 0;
            static const int offs[] = {0, -1, -3, -8, -13, -15};
            for (unsigned o = 0; o < 6; ++o) run(masks[m].name, maskmovdqu, base, page, offs[o]);
        }
    }
    return 0;
}
