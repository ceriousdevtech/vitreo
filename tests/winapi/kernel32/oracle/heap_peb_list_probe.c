// SPDX-License-Identifier: LGPL-2.1-only
// What a process reads directly about its heaps, without a heap API call:
// the _HEAP SegmentSignature, and PEB NumberOfHeaps / MaximumNumberOfHeaps /
// ProcessHeaps. Offsets are found by value so one source serves x86 and x64.
// Build: {i686,x86_64}-w64-mingw32-gcc -O1 heap_peb_list_probe.c
#include <windows.h>
#include <stdio.h>
#include <intrin.h>

static unsigned char* peb(void) {
#ifdef _WIN64
    return (unsigned char*)__readgsqword(0x60);
#else
    return (unsigned char*)__readfsdword(0x30);
#endif
}

static int signature_offset(HANDLE heap) {
    for (int off = 0; off < 0x40; off += 4)
        if (*(unsigned*)((unsigned char*)heap + off) == 0xFFEEFFEEu) return off;
    return -1;
}

static void list(const char* label, unsigned count_off) {
    unsigned char* p = peb();
    unsigned count = *(unsigned*)(p + count_off);
    unsigned maximum = *(unsigned*)(p + count_off + 4);
    void** heaps = *(void***)(p + count_off + 8);
    HANDLE api[256];
    DWORD n = GetProcessHeaps(256, api);
    int same = heaps != NULL && n == count;
    for (DWORD i = 0; same && i < n; ++i) same = heaps[i] == api[i];
    printf("%s count_delta=%d maximum=%u array=%d matches_GetProcessHeaps=%d first_is_process_heap=%d\n",
           label, (int)count, maximum, heaps != NULL, same,
           heaps != NULL && heaps[0] == GetProcessHeap());
}

int main(void) {
    unsigned char* p = peb();
    HANDLE process = GetProcessHeap();
    printf("pointer=%u process_heap_signature_offset=0x%x\n", (unsigned)sizeof(void*),
           signature_offset(process));
    // NumberOfHeaps: the DWORD followed by MaximumNumberOfHeaps and a pointer
    // to an array whose first entry is the process heap.
    unsigned count_off = 0;
    for (unsigned off = 0x40; off < 0x140; off += 4) {
        void** heaps = *(void***)(p + off + 8);
        MEMORY_BASIC_INFORMATION info;
        if (*(unsigned*)(p + off) == 0 || *(unsigned*)(p + off) > 64) continue;
        if (*(unsigned*)(p + off + 4) < *(unsigned*)(p + off)) continue;
        if (!VirtualQuery(heaps, &info, sizeof info) || info.State != MEM_COMMIT) continue;
        if (heaps[0] != process) continue;
        count_off = off;
        break;
    }
    printf("peb_number_of_heaps_offset=0x%x\n", count_off);
    if (count_off == 0) return 1;
    unsigned base = *(unsigned*)(p + count_off);
    unsigned base_max = *(unsigned*)(p + count_off + 4);
    printf("initial maximum=%u\n", base_max);
    HANDLE created[40];
    for (int i = 0; i < 40; ++i) {
        created[i] = HeapCreate(i & 1 ? HEAP_NO_SERIALIZE : 0, 0, 0);
        unsigned count = *(unsigned*)(p + count_off);
        unsigned maximum = *(unsigned*)(p + count_off + 4);
        void** heaps = *(void***)(p + count_off + 8);
        if (i < 3 || maximum != base_max) {
            printf("create%d count_delta=%d maximum=%u last_is_new=%d signature_offset=0x%x\n", i,
                   (int)(count - base), maximum, heaps[count - 1] == created[i],
                   signature_offset(created[i]));
            base_max = maximum;
        }
    }
    HeapDestroy(created[0]);
    {
        unsigned count = *(unsigned*)(p + count_off);
        void** heaps = *(void***)(p + count_off + 8);
        int found = 0;
        for (unsigned i = 0; i < count; ++i) found |= heaps[i] == created[0];
        printf("destroy_first count_delta=%d maximum=%u still_listed=%d slot_after_base_is_second=%d\n",
               (int)(count - base), *(unsigned*)(p + count_off + 4), found, heaps[base] == created[1]);
    }
    for (int i = 1; i < 40; ++i) HeapDestroy(created[i]);
    printf("destroy_all count_delta=%d maximum=%u\n", (int)(*(unsigned*)(p + count_off) - base),
           *(unsigned*)(p + count_off + 4));
    (void)list;
    return 0;
}
