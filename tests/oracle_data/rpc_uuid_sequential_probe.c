// SPDX-License-Identifier: LGPL-2.1-only
// rpc_uuid_sequential_probe: the shape of UuidCreateSequential's result.
// Records the status, the version/variant fields, how the 60-bit timestamp
// relates to GetSystemTimePreciseAsFileTime, how the clock sequence and the
// timestamp move between consecutive calls, and which adapter (if any) the
// node field names: its position in GetAdaptersInfo / GetAdaptersAddresses
// order and that adapter's type, status and description.
//
// x86_64-w64-mingw32-gcc -O0 -static -o probe.exe rpc_uuid_sequential_probe.c -lrpcrt4 -liphlpapi
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <rpc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>

static jmp_buf g_jb;
static volatile DWORD g_fault_code;
static LONG CALLBACK null_handler(EXCEPTION_POINTERS* e) {
    g_fault_code = e->ExceptionRecord->ExceptionCode;
    longjmp(g_jb, 1);
}

static unsigned long long uuid_time(const UUID* u) {
    return ((unsigned long long)(u->Data3 & 0x0FFF) << 48) |
           ((unsigned long long)u->Data2 << 32) | u->Data1;
}

static unsigned clock_seq(const UUID* u) {
    return ((unsigned)(u->Data4[0] & 0x3F) << 8) | u->Data4[1];
}

static void print_mac(const char* tag, const unsigned char* m, unsigned len) {
    printf("%s", tag);
    for (unsigned i = 0; i < len; ++i) printf("%02x", m[i]);
}

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    printf("ptr=%u\n", (unsigned)sizeof(void*));

    // A NULL Uuid: does the call fault or return a status? A vectored
    // handler records the fault code and resumes past the call.
    AddVectoredExceptionHandler(1, null_handler);
    if (setjmp(g_jb) == 0) {
        RPC_STATUS ns = UuidCreateSequential(NULL);
        printf("null_arg status=%ld\n", (long)ns);
    } else {
        printf("null_arg faulted code=%08lx\n", g_fault_code);
    }
    RemoveVectoredExceptionHandler(null_handler);

    UUID u[8];
    RPC_STATUS st[8];
    FILETIME before, after;
    GetSystemTimePreciseAsFileTime(&before);
    for (int i = 0; i < 8; ++i) st[i] = UuidCreateSequential(&u[i]);
    GetSystemTimePreciseAsFileTime(&after);

    // 100 ns intervals between 1582-10-15 and 1601-01-01.
    const unsigned long long kGregorianToFiletime = 0x146BF33E42C000ULL;
    const unsigned long long b = (((unsigned long long)before.dwHighDateTime << 32) | before.dwLowDateTime) + kGregorianToFiletime;
    const unsigned long long a = (((unsigned long long)after.dwHighDateTime << 32) | after.dwLowDateTime) + kGregorianToFiletime;

    printf("status0=%ld all_same_status=%d\n", (long)st[0],
           st[1] == st[0] && st[7] == st[0]);
    printf("version=%u variant_bits=%x\n", (unsigned)(u[0].Data3 >> 12),
           (unsigned)(u[0].Data4[0] >> 6));
    const unsigned long long t0 = uuid_time(&u[0]);
    printf("time_in_window=%d time_minus_before_ms=%lld after_minus_time_ms=%lld\n",
           t0 >= b - 20000000ULL && t0 <= a + 20000000ULL,
           (long long)(t0 - b) / 10000, (long long)(a - t0) / 10000);
    int strictly_increasing = 1, all_step_one = 1, seq_same = 1, node_same = 1;
    for (int i = 1; i < 8; ++i) {
        const unsigned long long ti = uuid_time(&u[i]), tp = uuid_time(&u[i - 1]);
        if (ti <= tp) strictly_increasing = 0;
        if (ti != tp + 1) all_step_one = 0;
        if (clock_seq(&u[i]) != clock_seq(&u[0])) seq_same = 0;
        if (memcmp(&u[i].Data4[2], &u[0].Data4[2], 6) != 0) node_same = 0;
    }
    printf("time_strictly_increasing=%d time_step_all_one=%d clock_seq_same=%d node_same=%d\n",
           strictly_increasing, all_step_one, seq_same, node_same);
    printf("raw t0-before=%lld after-before=%lld clock_seq=%04x\n",
           (long long)(t0 - b), (long long)(a - b), clock_seq(&u[0]));
    printf("node_multicast_bit=%u\n", (unsigned)(u[0].Data4[2] & 1));
    print_mac("node=", &u[0].Data4[2], 6);
    printf("\n");

    // Sleep, then call again: is the clock sequence stable across time, and
    // does the timestamp follow wall time again?
    Sleep(50);
    UUID late;
    FILETIME lt;
    UuidCreateSequential(&late);
    GetSystemTimePreciseAsFileTime(&lt);
    const unsigned long long lnow = (((unsigned long long)lt.dwHighDateTime << 32) | lt.dwLowDateTime) + kGregorianToFiletime;
    printf("late raw now-time=%lld time-t7=%lld\n", (long long)(lnow - uuid_time(&late)),
           (long long)(uuid_time(&late) - uuid_time(&u[7])));
    printf("late clock_seq_same=%d late_time_near_now=%d\n",
           clock_seq(&late) == clock_seq(&u[0]),
           uuid_time(&late) + 20000000ULL >= lnow && uuid_time(&late) <= lnow + 20000000ULL);

    // Which adapter is the node?
    ULONG len = 0;
    GetAdaptersInfo(NULL, &len);
    IP_ADAPTER_INFO* info = (IP_ADAPTER_INFO*)malloc(len ? len : 1);
    int gai_pos = -1, gai_count = 0;
    if (GetAdaptersInfo(info, &len) == NO_ERROR) {
        for (IP_ADAPTER_INFO* p = info; p; p = p->Next, ++gai_count) {
            printf("gai[%d] type=%u addrlen=%u", gai_count, (unsigned)p->Type, (unsigned)p->AddressLength);
            print_mac(" mac=", p->Address, p->AddressLength);
            printf(" is_node=%d\n", p->AddressLength == 6 && memcmp(p->Address, &u[0].Data4[2], 6) == 0);
            if (gai_pos < 0 && p->AddressLength == 6 && memcmp(p->Address, &u[0].Data4[2], 6) == 0) gai_pos = gai_count;
        }
    }
    printf("gai_count=%d node_gai_pos=%d\n", gai_count, gai_pos);

    len = 0;
    GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_ALL_INTERFACES, NULL, NULL, &len);
    IP_ADAPTER_ADDRESSES* aa = (IP_ADAPTER_ADDRESSES*)malloc(len ? len : 1);
    if (GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_ALL_INTERFACES, NULL, aa, &len) == NO_ERROR) {
        int i = 0;
        for (IP_ADAPTER_ADDRESSES* p = aa; p; p = p->Next, ++i) {
            printf("gaa[%d] iftype=%lu oper=%d ifindex=%lu addrlen=%lu", i, (unsigned long)p->IfType,
                   (int)p->OperStatus, (unsigned long)p->IfIndex, (unsigned long)p->PhysicalAddressLength);
            print_mac(" mac=", p->PhysicalAddress, p->PhysicalAddressLength);
            printf(" is_node=%d\n", p->PhysicalAddressLength == 6 &&
                   memcmp(p->PhysicalAddress, &u[0].Data4[2], 6) == 0);
        }
    }
    return 0;
}
