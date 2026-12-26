// SPDX-License-Identifier: LGPL-2.1-only
// api_set_schema_probe: the loader's API set contract table as a process
// sees it through PEB.ApiSetMap (API_SET_NAMESPACE version 6): header shape,
// then one line per contract: flags|name|hashed_chars|alias=host;...
#include <windows.h>
#include <stdio.h>
#ifdef _WIN64
#define PEB_PTR ((BYTE*)__readgsqword(0x60))
#define APISET 0x68
#else
#define PEB_PTR ((BYTE*)__readfsdword(0x30))
#define APISET 0x38
#endif
typedef struct { ULONG Version, Size, Flags, Count, EntryOffset, HashOffset, HashFactor; } NS;
typedef struct { ULONG Flags, NameOffset, NameLength, HashedLength, ValueOffset, ValueCount; } NE;
typedef struct { ULONG Flags, NameOffset, NameLength, ValueOffset, ValueLength; } VE;
typedef struct { ULONG Hash, Index; } HE;
static void put(const BYTE* base, ULONG off, ULONG len) { const WCHAR* w = (const WCHAR*)(base + off); for (ULONG i = 0; i < len / 2; ++i) putchar((char)w[i]); }
int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    const BYTE* base = *(const BYTE**)(PEB_PTR + APISET);
    const NS* ns = (const NS*)base;
    int names = argc > 1;
    printf("bits=%d Version=%lu Flags=0x%lx EntryOffset=%lu HashFactor=%lu entry_size=%lu hash_after_entries=%d\n", (int)sizeof(void*) * 8, ns->Version, ns->Flags,
           ns->EntryOffset, ns->HashFactor, (ULONG)sizeof(NE), ns->HashOffset >= ns->EntryOffset + ns->Count * sizeof(NE));
    const NE* e = (const NE*)(base + ns->EntryOffset); const HE* h = (const HE*)(base + ns->HashOffset);
    int sorted_names = 1, sorted_hash = 1, hash_ok = 1, lower = 1; ULONG multi = 0, sealed = 0, empty_host = 0;
    for (ULONG i = 0; i < ns->Count; ++i) {
        const WCHAR* n = (const WCHAR*)(base + e[i].NameOffset);
        ULONG hv = 0; for (ULONG c = 0; c < e[i].HashedLength / 2; ++c) { hv = hv * ns->HashFactor + n[c]; if (n[c] >= 'A' && n[c] <= 'Z') lower = 0; }
        int found = 0; for (ULONG k = 0; k < ns->Count; ++k) if (h[k].Hash == hv && h[k].Index == i) { found = 1; break; }
        if (!found) hash_ok = 0;
        if (i && h[i].Hash < h[i - 1].Hash) sorted_hash = 0;
        if (i) { const WCHAR* p = (const WCHAR*)(base + e[i - 1].NameOffset); ULONG pl = e[i - 1].NameLength / 2, nl = e[i].NameLength / 2, m = pl < nl ? pl : nl; int c = 0;
                 for (ULONG x = 0; x < m && !c; ++x) c = (int)p[x] - (int)n[x]; if (!c) c = (int)pl - (int)nl; if (c > 0) sorted_names = 0; }
        if (e[i].ValueCount > 1) multi++; if (e[i].Flags & 1) sealed++;
        const VE* v = (const VE*)(base + e[i].ValueOffset);
        if (e[i].ValueCount && v[0].ValueLength == 0) empty_host++;
        if (names) {
            printf("%lu|", e[i].Flags); put(base, e[i].NameOffset, e[i].NameLength); printf("|%lu|", e[i].HashedLength / 2);
            for (ULONG k = 0; k < e[i].ValueCount; ++k) { if (k) putchar(';'); put(base, v[k].NameOffset, v[k].NameLength); putchar('='); put(base, v[k].ValueOffset, v[k].ValueLength); if (v[k].Flags) printf("#%lu", v[k].Flags); }
            putchar('\n');
        }
    }
    printf("count_gt_500=%d names_sorted=%d names_lowercase_hashed_part=%d hash_entries_sorted=%d every_name_hashes_to_its_entry=%d multi_value_entries>0=%d sealed_all=%d empty_host>0=%d\n",
           ns->Count > 500, sorted_names, lower, sorted_hash, hash_ok, multi > 0, sealed == ns->Count, empty_host > 0);
    printf("first_value_entry_name_empty=%d value_entry_size=%lu\n", ((const VE*)(base + e[0].ValueOffset))->NameLength == 0, (ULONG)sizeof(VE));
    if (names) printf("count=%lu size=%lu entry_offset=%lu hash_offset=%lu\n", ns->Count, ns->Size, ns->EntryOffset, ns->HashOffset);
    return 0;
}
