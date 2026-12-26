/* Helper DLL for ldr_modules_probe. Built without the CRT so it has no TLS
 * directory unless WITH_TLS is defined. DllMain appends "<reason><name>,"
 * to the LDRMOD_LOG environment variable (P attach, D detach, T thread
 * attach, t thread detach) so the probe can observe entry-point calls.
 *   x64: x86_64-w64-mingw32-gcc -O0 -shared -nostdlib -e DllMain [-DWITH_TLS|-DFAIL_INIT]
 *        -o ldrmod.dll ldr_modules_dll.c ldr_modules_dll.def -lkernel32
 *   x86: i686-w64-mingw32-gcc ... -e _DllMain@12 ... */
#include <windows.h>

static char g_name[64];

static void log_reason(char reason) {
    char buf[2048];
    DWORD n = GetEnvironmentVariableA("LDRMOD_LOG", buf, sizeof buf - 80);
    if (n >= sizeof buf - 80) n = 0;
    buf[n] = reason;
    buf[n + 1] = 0;
    lstrcatA(buf, g_name);
    lstrcatA(buf, ",");
    SetEnvironmentVariableA("LDRMOD_LOG", buf);
}

#ifdef WITH_TLS
ULONG _tls_index = 0;
char tls_start __attribute__((section(".tls$AAA"))) = 0;
char tls_end __attribute__((section(".tls$ZZZ"))) = 0;
const IMAGE_TLS_DIRECTORY _tls_used __attribute__((section(".rdata$T"))) = {
    (ULONG_PTR)&tls_start, (ULONG_PTR)&tls_end, (ULONG_PTR)&_tls_index, 0, 0, 0};
#endif

#ifdef BAD_IMPORT
__declspec(dllimport) void __cdecl LdrModNoSuchFunction(void);
#endif
#ifdef MISSING_DLL
__declspec(dllimport) void __cdecl LdrModAbsentFunction(void);
#endif

__declspec(dllexport) LONG ProbeFunc(void) { return 0x1234; }
__declspec(dllexport) LONG ProbeData = 7;
__declspec(dllexport) LONG ProbeNoName(void) { return 5; }
__declspec(dllexport) LONG ProbeOther(void) {
#ifdef BAD_IMPORT
    LdrModNoSuchFunction();
#endif
#ifdef MISSING_DLL
    LdrModAbsentFunction();
#endif
    return 3;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        char path[MAX_PATH];
        DWORD n = GetModuleFileNameA(inst, path, MAX_PATH);
        DWORD start = 0;
        for (DWORD i = 0; i < n; i++) if (path[i] == '\\') start = i + 1;
        lstrcpynA(g_name, path + start, sizeof g_name);
        log_reason('P');
#ifdef FAIL_INIT
        return FALSE;
#endif
    } else if (reason == DLL_PROCESS_DETACH) {
        log_reason('D');
    } else if (reason == DLL_THREAD_ATTACH) {
        log_reason('T');
    } else if (reason == DLL_THREAD_DETACH) {
        log_reason('t');
    }
    return TRUE;
}
