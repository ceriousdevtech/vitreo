// actctx_data_probe: shape of PEB.ActivationContextData and
// PEB.SystemDefaultActivationContextData (ACTIVATION_CONTEXT_DATA).
#include <windows.h>
#include <stdio.h>
#ifdef _WIN64
#define PEB_PTR ((BYTE*)__readgsqword(0x60))
enum { ACT = 0x2F8, SYS = 0x308 };
#else
#define PEB_PTR ((BYTE*)__readfsdword(0x30))
enum { ACT = 0x1F8, SYS = 0x200 };
#endif
static void dump(const char* name, const BYTE* d) {
    if (!d) { printf("%s NULL\n", name); return; }
    const ULONG* h = (const ULONG*)d;
    MEMORY_BASIC_INFORMATION mbi; VirtualQuery(d, &mbi, sizeof mbi);
    printf("%s Magic=0x%08lx HeaderSize=%lu FormatVersion=%lu TotalSize=%lu DefaultToc=%lu ExtendedToc=%lu Roster=%lu Flags=0x%lx region Type=0x%lx Protect=0x%lx at_base=%d\n",
           name, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], mbi.Type, mbi.Protect, mbi.AllocationBase == (PVOID)d);
    if (h[4]) { const ULONG* t = (const ULONG*)(d + h[4]);
        printf("  TOC HeaderSize=%lu EntryCount=%lu FirstEntryOffset=%lu Flags=0x%lx\n", t[0], t[1], t[2], t[3]);
        const ULONG* e = (const ULONG*)(d + t[2]);
        for (ULONG i = 0; i < t[1]; ++i) { const ULONG* s = (const ULONG*)(d + e[i*4+1]);
            printf("  section Id=%lu Length=%lu Format=%lu  secMagic=0x%08lx secHeaderSize=%lu ver=%lu flags=0x%lx count=%lu\n", e[i*4], e[i*4+2], e[i*4+3], s[0], s[1], s[2], s[3], s[4]); } }
    if (h[6]) { const ULONG* r = (const ULONG*)(d + h[6]);
        printf("  ROSTER HeaderSize=%lu HashAlgorithm=%lu EntryCount=%lu FirstEntryOffset=%lu AssemblyInfoSectionOffset=%lu\n", r[0], r[1], r[2], r[3], r[4]);
        const ULONG* e = (const ULONG*)(d + r[3]);
        for (ULONG i = 0; i < r[2] && i < 8; ++i) { const ULONG* x = e + i * 6;
            printf("  roster[%lu] Flags=0x%lx PseudoKey=%s NameLen=%lu InfoLen=%lu", i, x[0], x[1] ? "set" : "0", x[3], x[5]);
            if (x[2] && x[3] < 400) { printf(" '"); const WCHAR* w = (const WCHAR*)(d + x[2]); for (ULONG c = 0; c < x[3] / 2; ++c) putchar((char)w[c]); printf("'"); }
            printf("\n"); } }
}
int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("bits=%d\n", (int)sizeof(void*) * 8);
    dump("ActivationContextData", *(const BYTE**)(PEB_PTR + ACT));
    dump("SystemDefaultActivationContextData", *(const BYTE**)(PEB_PTR + SYS));
    return 0;
}
