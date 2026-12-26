#include <windows.h>
#include <stdio.h>
#ifdef _WIN64
#define PEB_PTR ((BYTE*)__readgsqword(0x60))
enum { ACT = 0x2F8, SYS = 0x308 };
#else
#define PEB_PTR ((BYTE*)__readfsdword(0x30))
enum { ACT = 0x1F8, SYS = 0x200 };
#endif
int main(int argc, char** argv) {
    const BYTE* d = *(const BYTE**)(PEB_PTR + (argc > 1 && argv[1][0] == 's' ? SYS : ACT));
    if (!d) { printf("NULL\n"); return 0; }
    ULONG n = ((const ULONG*)d)[3];
    for (ULONG i = 0; i < n; ++i) printf("%02x", d[i]);
    printf("\n");
    return 0;
}
