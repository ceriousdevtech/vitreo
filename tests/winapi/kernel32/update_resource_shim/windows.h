/* In-process replay shim for tools/oracle_probe/update_resource_probe.c.
 *
 * Only update_resource_probe_replay.cpp sees this directory; it is compiled
 * with -fshort-wchar so L"" literals are UTF-16 as on Windows. Every Win32
 * call the probe makes is forwarded to test_update_resource.cpp (urshim_*),
 * which runs it against Vitreo's VFS and kernel32 thunks. */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef uint32_t DWORD;
typedef int32_t LONG;
typedef int BOOL;
typedef uint16_t WORD;
typedef void VOID;
typedef void* LPVOID;
typedef void* HANDLE;
typedef uintptr_t ULONG_PTR;
typedef wchar_t WCHAR;
typedef const wchar_t* LPCWSTR;
typedef wchar_t* LPWSTR;
typedef const char* LPCSTR;
typedef char* LPSTR;
typedef struct { LONG left, top, right, bottom; } RECT;

#define WINAPI
#define TRUE 1
#define FALSE 0
#define MAX_PATH 260
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define FILE_SHARE_READ 0x1u
#define FILE_SHARE_WRITE 0x2u
#define CREATE_ALWAYS 2u
#define OPEN_EXISTING 3u
#define FILE_ATTRIBUTE_READONLY 0x1u
#define FILE_ATTRIBUTE_NORMAL 0x80u
#define MAKEINTRESOURCEW(i) ((LPWSTR)(ULONG_PTR)((WORD)(i)))
#define MAKEINTRESOURCEA(i) ((LPSTR)(ULONG_PTR)((WORD)(i)))

HANDLE urshim_CreateFileW(LPCWSTR name, DWORD access, DWORD share, void* sa, DWORD disp, DWORD flags, HANDLE tmpl);
BOOL urshim_WriteFile(HANDLE h, const void* data, DWORD n, DWORD* written, void* ov);
BOOL urshim_ReadFile(HANDLE h, void* data, DWORD n, DWORD* got, void* ov);
BOOL urshim_CloseHandle(HANDLE h);
BOOL urshim_SetFileAttributesW(LPCWSTR name, DWORD attrs);
BOOL urshim_CreateDirectoryW(LPCWSTR name, void* sa);
DWORD urshim_GetTempPathW(DWORD n, LPWSTR buf);
void urshim_SetLastError(DWORD e);
DWORD urshim_GetLastError(void);
LPWSTR urshim_GetCommandLineW(void);
HANDLE urshim_BeginUpdateResourceW(LPCWSTR name, BOOL del);
HANDLE urshim_BeginUpdateResourceA(LPCSTR name, BOOL del);
BOOL urshim_UpdateResourceW(HANDLE h, LPCWSTR type, LPCWSTR name, WORD lang, const void* data, DWORD cb);
BOOL urshim_UpdateResourceA(HANDLE h, LPCSTR type, LPCSTR name, WORD lang, const void* data, DWORD cb);
BOOL urshim_EndUpdateResourceW(HANDLE h, BOOL discard);
BOOL urshim_EndUpdateResourceA(HANDLE h, BOOL discard);

#define CreateFileW urshim_CreateFileW
#define WriteFile urshim_WriteFile
#define ReadFile urshim_ReadFile
#define CloseHandle urshim_CloseHandle
#define SetFileAttributesW urshim_SetFileAttributesW
#define CreateDirectoryW urshim_CreateDirectoryW
#define GetTempPathW urshim_GetTempPathW
#define SetLastError urshim_SetLastError
#define GetLastError urshim_GetLastError
#define GetCommandLineW urshim_GetCommandLineW
#define BeginUpdateResourceW urshim_BeginUpdateResourceW
#define BeginUpdateResourceA urshim_BeginUpdateResourceA
#define UpdateResourceW urshim_UpdateResourceW
#define UpdateResourceA urshim_UpdateResourceA
#define EndUpdateResourceW urshim_EndUpdateResourceW
#define EndUpdateResourceA urshim_EndUpdateResourceA
#define ExitProcess(code) ((void)(code))

static inline int lstrlenA(const char* s) { int n = 0; while (s[n]) ++n; return n; }
static inline char* lstrcpyA(char* d, const char* s) { int i = 0; while ((d[i] = s[i]) != 0) ++i; return d; }
/* uint16_t, not wchar_t: the optimizer turns a wchar_t copy loop into a
 * call to libc wcscpy, which assumes the host's 4-byte wchar_t. */
static inline wchar_t* lstrcpyW(wchar_t* d, const wchar_t* s) {
    uint16_t* dd = (uint16_t*)d; const uint16_t* ss = (const uint16_t*)s;
    int i = 0; while ((dd[i] = ss[i]) != 0) ++i; return d;
}
static inline wchar_t* lstrcatW(wchar_t* d, const wchar_t* s) {
    const uint16_t* dd = (const uint16_t*)d; int n = 0; while (dd[n]) ++n; lstrcpyW(d + n, s); return d;
}
