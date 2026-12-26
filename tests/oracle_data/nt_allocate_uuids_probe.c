// SPDX-License-Identifier: LGPL-2.1-only
// nt_allocate_uuids_probe: NtAllocateUuids status, block time against the
// system time, Range, Sequence and Seed, and a NULL Seed; then the
// UuidCreateSequential clock sequence and node to tie the two together.
//
// x86_64-w64-mingw32-gcc -O0 -static -o probe.exe nt_allocate_uuids_probe.c -lrpcrt4
#include <windows.h>
#include <rpc.h>
#include <stdio.h>
typedef LONG (NTAPI *AllocFn)(ULARGE_INTEGER*, PULONG, PULONG, PUCHAR);
int main(void){
  setvbuf(stdout,0,_IONBF,0);
  AllocFn f=(AllocFn)GetProcAddress(GetModuleHandleA("ntdll.dll"),"NtAllocateUuids");
  for(int i=0;i<4;i++){
    ULARGE_INTEGER t={0}; ULONG range=0xdead, seq=0xdead; UCHAR seed[6]={0};
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    LONG st=f(&t,&range,&seq,seed);
    unsigned long long now=((unsigned long long)ft.dwHighDateTime<<32|ft.dwLowDateTime)+0x146BF33E42C000ULL;
    printf("st=%08lx time_minus_now=%lld range=%lu seq=%08lx seed=%02x%02x%02x%02x%02x%02x\n",st,(long long)(t.QuadPart-now),range,seq,seed[0],seed[1],seed[2],seed[3],seed[4],seed[5]);
    Sleep(i==1?1200:5);
  }
  ULARGE_INTEGER t; ULONG r,s;
  printf("null_seed st=%08lx\n", f(&t,&r,&s,NULL));
  UUID u; UuidCreateSequential(&u);
  printf("uuid clock_seq=%04x node=%02x%02x%02x%02x%02x%02x\n",((u.Data4[0]&0x3f)<<8)|u.Data4[1],u.Data4[2],u.Data4[3],u.Data4[4],u.Data4[5],u.Data4[6],u.Data4[7]);
  return 0;}
