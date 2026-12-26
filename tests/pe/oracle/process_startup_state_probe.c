// SPDX-License-Identifier: LGPL-2.1-only
// process_startup_state_probe: what a freshly started process finds in its
// PEB and RTL_USER_PROCESS_PARAMETERS, for several ways a parent can start
// it, and whether its image was relocated. Prints contract only.
#include <windows.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN64
#define PEB_PTR ((BYTE*)__readgsqword(0x60))
enum { P_CROSS = 0x50, P_APISET = 0x68, P_SESSION = 0x2C0, P_SHIM = 0x2D8, P_APPCOMPAT = 0x2E0, P_ACTCTX = 0x2F8, P_SYSACTCTX = 0x308,
       P_PARAMS = 0x20, P_IMAGEBASE = 0x10,
       Q_CONSOLE = 0x10, Q_CONFLAGS = 0x18, Q_STDIN = 0x20, Q_CURDIR = 0x38, Q_CURDIRH = 0x48, Q_DLLPATH = 0x50, Q_IMAGE = 0x60, Q_CMD = 0x70,
       Q_X = 0x88, Q_TITLE = 0xB0, Q_DESKTOP = 0xC0, Q_SHELL = 0xD0, Q_RUNTIME = 0xE0, Q_PGID = 0x410, Q_LOADERTHREADS = 0x414, PTR = 8 };
#else
#define PEB_PTR ((BYTE*)__readfsdword(0x30))
enum { P_CROSS = 0x28, P_APISET = 0x38, P_SESSION = 0x1D4, P_SHIM = 0x1E8, P_APPCOMPAT = 0x1EC, P_ACTCTX = 0x1F8, P_SYSACTCTX = 0x200,
       P_PARAMS = 0x10, P_IMAGEBASE = 0x08,
       Q_CONSOLE = 0x10, Q_CONFLAGS = 0x14, Q_STDIN = 0x18, Q_CURDIR = 0x24, Q_CURDIRH = 0x2C, Q_DLLPATH = 0x30, Q_IMAGE = 0x38, Q_CMD = 0x40,
       Q_X = 0x4C, Q_TITLE = 0x70, Q_DESKTOP = 0x78, Q_SHELL = 0x80, Q_RUNTIME = 0x88, Q_PGID = 0x290, Q_LOADERTHREADS = 0x294, PTR = 4 };
#endif

static ULONG_PTR ptr_at(const BYTE* p) { return *(const ULONG_PTR*)p; }
static void ustr(const char* name, const BYTE* at, int show) {
    USHORT len = *(const USHORT*)at, max = *(const USHORT*)(at + 2);
    const WCHAR* buf = (const WCHAR*)ptr_at(at + PTR);
    WCHAR w[300] = {0};
    if (buf && len < sizeof w - 2) memcpy(w, buf, len);
    if (show) printf("  %s len=%u max=%u '%ls'\n", name, len, max, w);
    else printf("  %s len_nonzero=%d max_minus_len=%d buffer=%s\n", name, len != 0, max - len, buf ? "set" : "NULL");
}
static LONG CALLBACK veh(EXCEPTION_POINTERS* e) { (void)e; return EXCEPTION_CONTINUE_SEARCH; }

static int child(const char* tag) {
    BYTE* peb = PEB_PTR;
    BYTE* pp = (BYTE*)ptr_at(peb + P_PARAMS);
    printf("[%s]\n", tag);
    printf("  PEB BitField=0x%02x CrossProcessFlags=0x%lx SessionId_nonzero=%d\n", peb[3], *(ULONG*)(peb + P_CROSS), *(ULONG*)(peb + P_SESSION) != 0);
    printf("  PEB ApiSetMap=%s pShimData=%s AppCompatInfo=%s ActivationContextData=%s SystemDefaultActivationContextData=%s\n",
           ptr_at(peb + P_APISET) ? "set" : "NULL", ptr_at(peb + P_SHIM) ? "set" : "NULL", ptr_at(peb + P_APPCOMPAT) ? "set" : "NULL",
           ptr_at(peb + P_ACTCTX) ? "set" : "NULL", ptr_at(peb + P_SYSACTCTX) ? "set" : "NULL");
    if (ptr_at(peb + P_APISET)) {
        const ULONG* a = (const ULONG*)ptr_at(peb + P_APISET);
        printf("  ApiSetMap Version=%lu Size_nonzero=%d Flags=0x%lx Count_nonzero=%d EntryOffset=%lu HashOffset_nonzero=%d HashFactor=%lu\n", a[0], a[1] != 0,
               a[2], a[3] != 0, a[4], a[5] != 0, a[6]);
        MEMORY_BASIC_INFORMATION mbi; VirtualQuery(a, &mbi, sizeof mbi);
        printf("  ApiSetMap region Type=0x%lx Protect=0x%lx at_allocation_base=%d\n", mbi.Type, mbi.Protect, mbi.AllocationBase == (PVOID)a);
    }
    HMODULE self = GetModuleHandleW(NULL);
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)((BYTE*)self + ((IMAGE_DOS_HEADER*)self)->e_lfanew);
    WCHAR path[MAX_PATH]; GetModuleFileNameW(NULL, path, MAX_PATH);
    ULONGLONG disk_base = 0; HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) { BYTE hdr[1024]; DWORD got = 0; ReadFile(f, hdr, sizeof hdr, &got, NULL); CloseHandle(f);
        const IMAGE_NT_HEADERS* dn = (const IMAGE_NT_HEADERS*)(hdr + ((IMAGE_DOS_HEADER*)hdr)->e_lfanew); disk_base = dn->OptionalHeader.ImageBase; }
    printf("  image dynamicbase=%d relocs_stripped=%d loaded_at_file_base=%d header_imagebase_is_load_base=%d peb_imagebase_is_load_base=%d\n",
           (nt->OptionalHeader.DllCharacteristics & 0x40) != 0, (nt->FileHeader.Characteristics & 1) != 0, (ULONGLONG)(ULONG_PTR)self == disk_base,
           (ULONGLONG)nt->OptionalHeader.ImageBase == (ULONGLONG)(ULONG_PTR)self, ptr_at(peb + P_IMAGEBASE) == (ULONG_PTR)self);
#ifdef _WIN64
    printf("  image base range: above_4GB=%d top16=0x%04x\n", (ULONG_PTR)self > 0xFFFFFFFFull, (unsigned)((ULONG_PTR)self >> 32));
#else
    printf("  image base range: below_2GB=%d\n", (ULONG_PTR)self < 0x80000000u);
#endif
    printf("  PP MaximumLength==Length %d Flags=0x%lx DebugFlags=0x%lx ConsoleHandle=%s ConsoleFlags=0x%lx\n", *(ULONG*)pp == *(ULONG*)(pp + 4),
           *(ULONG*)(pp + 8), *(ULONG*)(pp + 0xC), ptr_at(pp + Q_CONSOLE) ? "set" : "NULL", *(ULONG*)(pp + Q_CONFLAGS));
    printf("  PP StdIn=%s StdOut=%s StdErr=%s CurDirHandle=%s\n", ptr_at(pp + Q_STDIN) ? "set" : "NULL", ptr_at(pp + Q_STDIN + PTR) ? "set" : "NULL",
           ptr_at(pp + Q_STDIN + 2 * PTR) ? "set" : "NULL", ptr_at(pp + Q_CURDIRH) ? "set" : "NULL");
    ustr("CurrentDirectory", pp + Q_CURDIR, 0);
    printf("  CurrentDirectory max=%u\n", *(USHORT*)(pp + Q_CURDIR + 2));
    ustr("DllPath", pp + Q_DLLPATH, 0);
    ustr("ImagePathName", pp + Q_IMAGE, 0);
    ustr("CommandLine", pp + Q_CMD, 0);
    { const BYTE* t = pp + Q_TITLE; const BYTE* i = pp + Q_IMAGE; USHORT tl = *(USHORT*)t, il = *(USHORT*)i;
      const WCHAR* tb = (const WCHAR*)ptr_at(t + PTR); const WCHAR* ib = (const WCHAR*)ptr_at(i + PTR);
      printf("  WindowTitle equals_image_path=%d max_minus_len=%d\n", tl == il && tb && ib && !memcmp(tb, ib, tl), *(USHORT*)(t + 2) - tl); }
    { const BYTE* t = pp + Q_TITLE; USHORT tl = *(USHORT*)t; const WCHAR* tb = (const WCHAR*)ptr_at(t + PTR); WCHAR w[64] = {0};
      if (tb && tl < 100) memcpy(w, tb, tl); if (tl < 100) printf("  WindowTitle short='%ls'\n", w); }
    ustr("DesktopInfo", pp + Q_DESKTOP, 1);
    ustr("ShellInfo", pp + Q_SHELL, 1);
    ustr("RuntimeData", pp + Q_RUNTIME, 0);
    const ULONG* g = (const ULONG*)(pp + Q_X);
    printf("  PP X=%lu Y=%lu CX=%lu CY=%lu CharsX=%lu CharsY=%lu Fill=%lu WindowFlags=0x%lx ShowWindowFlags=%lu\n", g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], g[8]);
    STARTUPINFOW si; GetStartupInfoW(&si);
    printf("  GetStartupInfoW desktop='%ls' title_is_image=%d flags=0x%lx show=%u\n", si.lpDesktop ? si.lpDesktop : L"(null)",
           si.lpTitle && !lstrcmpiW(si.lpTitle, path), si.dwFlags, si.wShowWindow);
    PVOID h1 = AddVectoredExceptionHandler(1, veh);
    printf("  after AddVectoredExceptionHandler CrossProcessFlags=0x%lx\n", *(ULONG*)(peb + P_CROSS));
    PVOID h2 = AddVectoredContinueHandler(1, veh);
    printf("  after AddVectoredContinueHandler CrossProcessFlags=0x%lx\n", *(ULONG*)(peb + P_CROSS));
    RemoveVectoredExceptionHandler(h1);
    printf("  after RemoveVectoredExceptionHandler CrossProcessFlags=0x%lx\n", *(ULONG*)(peb + P_CROSS));
    RemoveVectoredContinueHandler(h2);
    printf("  after RemoveVectoredContinueHandler CrossProcessFlags=0x%lx\n", *(ULONG*)(peb + P_CROSS));
    DWORD sid = 0xdead; BOOL ok = ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    printf("  ProcessIdToSessionId ok=%d equals_peb=%d\n", ok, sid == *(ULONG*)(peb + P_SESSION));
    fflush(stdout);
    return 0;
}

static void run(const WCHAR* self, const char* tag, STARTUPINFOW* si, DWORD flags, const WCHAR* cwd) {
    WCHAR cmd[MAX_PATH + 64]; wsprintfW(cmd, L"\"%s\" child %hs", self, tag);
    PROCESS_INFORMATION pi = {0};
    if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, flags, NULL, cwd, si, &pi)) { printf("[%s] CreateProcess gle=%lu\n", tag, GetLastError()); return; }
    WaitForSingleObject(pi.hProcess, 10000); CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 2 && !strcmp(argv[1], "child")) return child(argv[2]);
    printf("bits=%d\n", (int)(sizeof(void*) * 8));
    WCHAR self[MAX_PATH]; GetModuleFileNameW(NULL, self, MAX_PATH);
    child("parent-itself");
    STARTUPINFOW si = {sizeof si};
    run(self, "default", &si, 0, NULL);
    STARTUPINFOW t = {sizeof t}; WCHAR title[] = L"My Title"; WCHAR desk[] = L"WinSta0\\Default"; t.lpTitle = title; t.lpDesktop = desk;
    run(self, "title+desktop", &t, 0, NULL);
    STARTUPINFOW w = {sizeof w}; w.dwFlags = STARTF_USESHOWWINDOW | STARTF_USEPOSITION | STARTF_USESIZE | STARTF_USEFILLATTRIBUTE | STARTF_USECOUNTCHARS;
    w.wShowWindow = SW_SHOWMINNOACTIVE; w.dwX = 11; w.dwY = 22; w.dwXSize = 333; w.dwYSize = 444; w.dwFillAttribute = 0x1F; w.dwXCountChars = 90; w.dwYCountChars = 30;
    run(self, "showwindow+pos", &w, 0, NULL);
    STARTUPINFOW n = {sizeof n};
    run(self, "create_no_window", &n, CREATE_NO_WINDOW, NULL);
    run(self, "detached", &n, DETACHED_PROCESS, NULL);
    run(self, "new_group", &n, CREATE_NEW_PROCESS_GROUP, NULL);
    WCHAR sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
    run(self, "cwd=system32", &n, 0, sys);
    return 0;
}
