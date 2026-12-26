/* In-process replay shim for tools/oracle_probe/bcrypt_ecdh_probe.c.
 *
 * Only bcrypt_ecdh_probe_replay.cpp sees this directory, and it is compiled
 * with -fshort-wchar so L"" literals are UTF-16 like on Windows. stdio and
 * the wide-string helpers are redirected to replay implementations in
 * test_bcrypt_ecc.cpp (host libc assumes a 4-byte wchar_t). */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef int32_t NTSTATUS;
typedef uint32_t ULONG;
typedef uint32_t DWORD;
typedef int BOOL;
typedef unsigned char UCHAR;
typedef UCHAR* PUCHAR;
typedef void* PVOID;
typedef void VOID;
typedef uintptr_t ULONG_PTR;
typedef const wchar_t* LPCWSTR;
typedef wchar_t* LPWSTR;

#ifdef __cplusplus
extern "C" {
#endif
int bcrypt_probe_printf(const char* fmt, ...);
int bcrypt_probe_snprintf(char* out, size_t size, const char* fmt, ...);
size_t bcrypt_probe_wcslen(const wchar_t* s);
int bcrypt_probe_wcscmp(const wchar_t* a, const wchar_t* b);
#ifdef __cplusplus
}
#endif

#undef printf
#undef snprintf
#undef setvbuf
#define printf bcrypt_probe_printf
#define snprintf bcrypt_probe_snprintf
#define wcslen bcrypt_probe_wcslen
#define wcscmp bcrypt_probe_wcscmp
#define setvbuf(stream, buf, mode, size) ((void)0)
#define main bcrypt_ecdh_probe_main
