// SPDX-License-Identifier: LGPL-2.1-only
// perflib_v2_consumer_probe: the PerfLib V2 consumer contract
// (PerfOpenQueryHandle / PerfAddCounters / PerfQueryCounterData /
// PerfDeleteCounters / PerfQueryCounterInfo / PerfCloseQueryHandle) for a
// counter set nobody registered, plus NtQuerySystemInformation class 0x91.
// Prints contract only: statuses, sizes and structure fields, never machine
// data values.
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    GUID CounterSetGuid;
    ULONG Status;
    ULONG Size;
    ULONG CounterId;
    ULONG InstanceId;
    ULONG Index;
    ULONG Reserved;
} PCI;
typedef struct {
    ULONG dwTotalSize;
    ULONG dwNumCounters;
    LONGLONG PerfTimeStamp;
    LONGLONG PerfTime100NSec;
    LONGLONG PerfFreq;
    SYSTEMTIME SystemTime;
} PDH_;
typedef struct {
    ULONG dwStatus;
    ULONG dwType;
    ULONG dwSize;
    ULONG Reserved;
} PCHDR;

ULONG WINAPI PerfOpenQueryHandle(LPCWSTR, HANDLE*);
ULONG WINAPI PerfCloseQueryHandle(HANDLE);
ULONG WINAPI PerfAddCounters(HANDLE, PCI*, DWORD);
ULONG WINAPI PerfDeleteCounters(HANDLE, PCI*, DWORD);
ULONG WINAPI PerfQueryCounterInfo(HANDLE, PCI*, DWORD, DWORD*);
ULONG WINAPI PerfQueryCounterData(HANDLE, PDH_*, DWORD, DWORD*);
LONG WINAPI NtQuerySystemInformation(ULONG, PVOID, ULONG, PULONG);

static const GUID kNobody = {0x5f3c1b2a, 0x9d47, 0x4e61, {0x8a, 0x10, 0x3b, 0x7c, 0x55, 0x21, 0x9e, 0x04}};

static void query(const char* label, HANDLE q) {
    DWORD need = 0xdeadbeef;
    SetLastError(0x1234);
    ULONG rc = PerfQueryCounterData(q, NULL, 0, &need);
    printf("%s size-call rc=%lu need=%lu gle=%lu\n", label, rc, need, GetLastError());
    BYTE buf[4096];
    memset(buf, 0xCC, sizeof buf);
    DWORD need2 = 0xdeadbeef;
    rc = PerfQueryCounterData(q, (PDH_*)buf, sizeof buf, &need2);
    PDH_* h = (PDH_*)buf;
    printf("%s full rc=%lu need=%lu total=%lu counters=%lu freq_nonzero=%d stamp_nonzero=%d time_nonzero=%d year_ok=%d\n",
           label, rc, need2, h->dwTotalSize, h->dwNumCounters, h->PerfFreq != 0 && h->PerfFreq != (LONGLONG)0xCCCCCCCCCCCCCCCCLL,
           h->PerfTimeStamp != 0 && h->PerfTimeStamp != (LONGLONG)0xCCCCCCCCCCCCCCCCLL,
           h->PerfTime100NSec != 0 && h->PerfTime100NSec != (LONGLONG)0xCCCCCCCCCCCCCCCCLL,
           h->SystemTime.wYear >= 2024 && h->SystemTime.wYear < 2100);
    if (rc == 0 && h->dwTotalSize <= sizeof buf) {
        DWORD at = sizeof(PDH_);
        for (ULONG i = 0; i < h->dwNumCounters && at + sizeof(PCHDR) <= h->dwTotalSize; ++i) {
            PCHDR* c = (PCHDR*)(buf + at);
            printf("%s   counter[%lu] status=%lu type=%lu size=%lu reserved=%lu\n", label, i, c->dwStatus, c->dwType,
                   c->dwSize, c->Reserved);
            if (c->dwSize < sizeof(PCHDR)) break;
            at += c->dwSize;
        }
        if (need2 < sizeof buf) printf("%s   byte_after_total=0x%02x\n", label, buf[h->dwTotalSize < sizeof buf ? h->dwTotalSize : 0]);
    }
    rc = PerfQueryCounterData(q, (PDH_*)buf, 8, &need2);
    printf("%s small(8) rc=%lu need=%lu\n", label, rc, need2);
    rc = PerfQueryCounterData(q, (PDH_*)buf, sizeof buf, NULL);
    printf("%s null-need rc=%lu\n", label, rc);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("bits=%d\n", (int)(sizeof(void*) * 8));
    HANDLE q = (HANDLE)(ULONG_PTR)0x1111;
    SetLastError(0x1234);
    ULONG rc = PerfOpenQueryHandle(NULL, &q);
    printf("Open(NULL) rc=%lu handle_set=%d gle=%lu\n", rc, q != NULL && q != (HANDLE)(ULONG_PTR)0x1111, GetLastError());
    rc = PerfOpenQueryHandle(NULL, NULL);
    printf("Open(NULL,NULL) rc=%lu\n", rc);
    HANDLE q2 = NULL;
    rc = PerfOpenQueryHandle(L"", &q2);
    printf("Open(\"\") rc=%lu handle_set=%d\n", rc, q2 != NULL);
    if (q2) printf("Close(q2) rc=%lu\n", PerfCloseQueryHandle(q2));

    query("empty", q);

    struct {
        PCI id;
        WCHAR name[4];
    } one;
    memset(&one, 0, sizeof one);
    one.id.CounterSetGuid = kNobody;
    one.id.Status = 0x7777;
    one.id.Size = sizeof(PCI) + 2 * sizeof(WCHAR);
    one.id.CounterId = 0xFFFFFFFFu;
    one.id.InstanceId = 0xFFFFFFFFu;
    one.name[0] = L'*';
    rc = PerfAddCounters(q, &one.id, sizeof(PCI) + 2 * sizeof(WCHAR));
    printf("Add(unknown set, wildcard) rc=%lu status=%lu size=%lu index=%lu\n", rc, one.id.Status, one.id.Size,
           one.id.Index);
    query("after-unknown", q);

    DWORD need = 0xdeadbeef;
    rc = PerfQueryCounterInfo(q, NULL, 0, &need);
    printf("Info size-call rc=%lu need=%lu\n", rc, need);

    PCI bare;
    memset(&bare, 0, sizeof bare);
    bare.CounterSetGuid = kNobody;
    bare.Size = sizeof(PCI);
    bare.CounterId = 1;
    bare.InstanceId = 0xFFFFFFFFu;
    bare.Status = 0x7777;
    rc = PerfAddCounters(q, &bare, sizeof bare);
    printf("Add(unknown set, id 1, no name) rc=%lu status=%lu\n", rc, bare.Status);
    bare.Size = 8;
    bare.Status = 0x7777;
    rc = PerfAddCounters(q, &bare, sizeof bare);
    printf("Add(size 8) rc=%lu status=%lu\n", rc, bare.Status);
    rc = PerfAddCounters(q, NULL, 0);
    printf("Add(NULL,0) rc=%lu\n", rc);
    rc = PerfAddCounters(q, &bare, 4);
    printf("Add(cb 4) rc=%lu\n", rc);
    bare.Size = sizeof(PCI);
    bare.Status = 0x7777;
    rc = PerfDeleteCounters(q, &bare, sizeof bare);
    printf("Delete(unknown) rc=%lu status=%lu\n", rc, bare.Status);

    {
        // Two identifiers in one call: a valid one, then one whose Size is
        // too small. Does the first get its status?
        PCI pair[2];
        memset(pair, 0, sizeof pair);
        pair[0].CounterSetGuid = kNobody; pair[0].Size = sizeof(PCI); pair[0].CounterId = 1;
        pair[0].InstanceId = 0xFFFFFFFFu; pair[0].Status = 0x7777;
        pair[1] = pair[0]; pair[1].Size = 8;
        rc = PerfAddCounters(q, pair, sizeof pair);
        printf("Add(valid, size 8) rc=%lu status0=%lu status1=%lu\n", rc, pair[0].Status, pair[1].Status);
        pair[1].Size = sizeof(PCI); pair[0].Status = pair[1].Status = 0x7777;
        rc = PerfAddCounters(q, pair, sizeof pair);
        printf("Add(valid, valid) rc=%lu status0=%lu status1=%lu\n", rc, pair[0].Status, pair[1].Status);
        pair[0].Status = pair[1].Status = 0x7777;
        rc = PerfAddCounters(q, pair, sizeof(PCI) + 8);
        printf("Add(valid, truncated) rc=%lu status0=%lu status1=%lu\n", rc, pair[0].Status, pair[1].Status);
        pair[0].Size = sizeof(PCI) + 6; pair[0].Status = 0x7777;
        rc = PerfAddCounters(q, pair, sizeof pair);
        printf("Add(size 46 unaligned) rc=%lu status0=%lu\n", rc, pair[0].Status);
        BYTE info[256]; memset(info, 0xCC, sizeof info); DWORD n = 0xdeadbeef;
        rc = PerfQueryCounterInfo(q, (PCI*)info, sizeof info, &n);
        printf("Info(buffer) rc=%lu need=%lu byte0=0x%02x\n", rc, n, info[0]);
        rc = PerfQueryCounterInfo(q, (PCI*)info, sizeof info, NULL);
        printf("Info(null need) rc=%lu\n", rc);
        rc = PerfDeleteCounters(q, NULL, 0);
        printf("Delete(NULL,0) rc=%lu\n", rc);
        HANDLE fresh = NULL;
        PerfOpenQueryHandle(NULL, &fresh);
        pair[0].Size = sizeof(PCI); pair[0].Status = 0x7777;
        rc = PerfDeleteCounters(fresh, pair, sizeof(PCI));
        printf("fresh Delete(unknown) rc=%lu status=%lu\n", rc, pair[0].Status);
        query("fresh-after-delete", fresh);
        PerfCloseQueryHandle(fresh);
    }
    rc = PerfAddCounters(NULL, &bare, sizeof bare);
    printf("Add(NULL handle) rc=%lu\n", rc);
    // A handle value PerfOpenQueryHandle did not return is dereferenced
    // (access violation on Windows 11), so it is not probed.
    printf("Close rc=%lu\n", PerfCloseQueryHandle(q));
    printf("Close(NULL) rc=%lu\n", PerfCloseQueryHandle(NULL));

    // SystemSecureBootInformation
    for (ULONG len = 0; len <= 4; ++len) {
        BYTE b[8];
        memset(b, 0xCC, sizeof b);
        ULONG ret = 0xdeadbeef;
        LONG st = NtQuerySystemInformation(0x91, b, len, &ret);
        printf("NtQSI(0x91,len=%lu) st=0x%08lx ret=%lu b0_bool=%d b1_bool=%d b2=0x%02x\n", len, (unsigned long)st, ret,
               b[0] <= 1, b[1] <= 1, b[2]);
    }
    {
        ULONG ret = 0xdeadbeef;
        LONG st = NtQuerySystemInformation(0x91, NULL, 2, &ret);
        printf("NtQSI(0x91,NULL,2) st=0x%08lx ret=%lu\n", (unsigned long)st, ret);
        BYTE b[2];
        st = NtQuerySystemInformation(0x91, b, 2, NULL);
        printf("NtQSI(0x91,buf,2,NULL) st=0x%08lx\n", (unsigned long)st);
    }
    // BuildLab registry values exist?
    HKEY k;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ, &k) == 0) {
        const char* names[] = {"BuildLab", "BuildLabEx", "BuildBranch"};
        for (int i = 0; i < 3; ++i) {
            DWORD type = 0, cb = 0;
            LONG r = RegQueryValueExA(k, names[i], NULL, &type, NULL, &cb);
            printf("reg %s rc=%ld type=%lu nonempty=%d\n", names[i], r, type, cb > 1);
        }
        RegCloseKey(k);
    }
    return 0;
}
