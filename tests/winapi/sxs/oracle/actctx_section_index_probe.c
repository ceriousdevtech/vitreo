// How a string section is indexed as its element count grows: sorted list
// or hash table, and how many buckets.
#include <windows.h>
#include <stdio.h>
#include <string.h>
int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    WCHAR dir[MAX_PATH], path[MAX_PATH]; GetTempPathW(MAX_PATH, dir); wsprintfW(path, L"%svitreo_sweep.manifest", dir);
    int last_flags = -1, last_buckets = -2;
    for (int n = 1; n <= 400; ++n) {
        FILE* f = _wfopen(path, L"wb");
        fprintf(f, "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\"><assemblyIdentity type=\"win32\" name=\"Vitreo.Sweep\" version=\"1.0.0.0\"/>");
        for (int i = 0; i < n; ++i) fprintf(f, "<file name=\"f%d.dll\"/>", i);
        fprintf(f, "</assembly>"); fclose(f);
        ACTCTXW a = {sizeof a}; a.lpSource = path; HANDLE h = CreateActCtxW(&a);
        if (h == INVALID_HANDLE_VALUE) { printf("n=%d CreateActCtx gle=%lu\n", n, GetLastError()); break; }
        ULONG_PTR cookie; ActivateActCtx(h, &cookie);
        ACTCTX_SECTION_KEYED_DATA k = {sizeof k};
        if (FindActCtxSectionStringW(0, NULL, ACTIVATION_CONTEXT_SECTION_DLL_REDIRECTION, L"f0.dll", &k)) {
            const ULONG* s = (const ULONG*)k.lpSectionBase;
            int buckets = s[8] ? (int)*(const ULONG*)((const BYTE*)s + s[8]) : -1;
            int sorted = 1; const ULONG* e = (const ULONG*)((const BYTE*)s + s[6]);
            for (ULONG i = 1; i < s[5]; ++i) if (e[i * 6] < e[(i - 1) * 6]) sorted = 0;
            if ((int)s[4] != last_flags || buckets != last_buckets) {
                printf("n=%d flags=%lu buckets=%d elements_sorted_by_key=%d search_after_data=%d\n", n, s[4], buckets, sorted, s[8] ? s[8] + 8 + (ULONG)buckets * 8 + s[5] * 4 == k.ulSectionTotalLength : -1);
                last_flags = (int)s[4]; last_buckets = buckets; }
            if (n == 5) { const BYTE* b = (const BYTE*)s + s[8]; ULONG bc = *(const ULONG*)b, bo = *(const ULONG*)(b + 4);
                for (ULONG i = 0; i < bc; ++i) { const ULONG* bk = (const ULONG*)((const BYTE*)s + bo + i * 8); printf("  n=5 bucket[%lu] chain=%lu:", i, bk[0]);
                    for (ULONG c = 0; c < bk[0]; ++c) { ULONG eo = *(const ULONG*)((const BYTE*)s + bk[1] + c * 4); const ULONG* el = (const ULONG*)((const BYTE*)s + eo); printf(" key%%bc=%lu(el#%lu)", el[0] % bc, (eo - s[6]) / 24); } printf("\n"); } }
        }
        DeactivateActCtx(0, cookie); ReleaseActCtx(h);
    }
    DeleteFileW(path);
    return 0;
}
