// API-completion slice E, kernel32.dll (x86 and x64): DelayLoadFailureHook,
// GetSystemTimeAdjustment, the WER registration family (flags, files, memory
// blocks, excluded blocks, app-local dumps), console screen buffers
// (CreateConsoleScreenBuffer, SetConsoleActiveScreenBuffer,
// Write/ReadConsoleOutputA/W), DnsHostnameToComputerNameA/W,
// EnumSystemLanguageGroupsA/W, GetApplicationRestartSettings /
// UnregisterApplicationRestart, GetProcessIoCounters, GetUserDefaultGeoName,
// K32EnumPageFilesA/W, K32QueryWorkingSet, QueryIdleProcessorCycleTime(Ex)
// and the _lcreat/_lwrite/_hwrite OpenFile-era file calls.
//
//   i686-w64-mingw32-gcc   -O0 -o m1e_k32_32.exe m1e_kernel32_probe.c
//   x86_64-w64-mingw32-gcc -O0 -o m1e_k32_64.exe m1e_kernel32_probe.c
//   scp -4 m1e_k32_32.exe m1e_k32_64.exe winoracle:C:/vprobe/
//   ssh -4 winoracle 'C:\vprobe\m1e_k32_32.exe' | tr -d '\r' > ../../../oracle_data/m1e_kernel32_probe32.expected
//   ssh -4 winoracle 'C:\vprobe\m1e_k32_64.exe' | tr -d '\r' > ../../../oracle_data/m1e_kernel32_probe64.expected
//
// Rows (tab-separated, numbers hex). Every call presets last error to 0x5a5a
// (so 5a5a = untouched).
//   b <sizeof(void*)>
//   p <name> <1 exported | 0 not>
//   <tag> <case> <values...>          one row per measured call, see below.
// Rows whose tag starts with '~' hold machine- or time-dependent values; the
// test checks their shape/invariants, not the literal numbers.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define TMP "C:\\vprobe\\m1e_tmp"

static HMODULE k32;
static FARPROC get(const char* n) { return GetProcAddress(k32, n); }
static void pre(void) { SetLastError(0x5a5a); }
static void wstr(const WCHAR* s) {
    if (!s) { printf("-"); return; }
    if (!*s) { printf("\"\""); return; }
    for (; *s; ++s) {
        if (*s > 0x20 && *s < 0x7f && *s != '\\') printf("%c", (char)*s);
        else printf("\\u%04x", *s);
    }
}
static void astr(const char* s) {
    if (!s) { printf("-"); return; }
    if (!*s) { printf("\"\""); return; }
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c > 0x20 && c < 0x7f && c != '\\') printf("%c", c);
        else printf("\\x%02x", c);
    }
}

static const char* names[] = {
    "DelayLoadFailureHook", "GetSystemTimeAdjustment", "SetSystemTimeAdjustment",
    "WerSetFlags", "WerGetFlags", "WerRegisterFile", "WerUnregisterFile",
    "WerRegisterMemoryBlock", "WerUnregisterMemoryBlock",
    "WerRegisterExcludedMemoryBlock", "WerUnregisterExcludedMemoryBlock",
    "WerRegisterAppLocalDump", "WerUnregisterAppLocalDump",
    "CreateConsoleScreenBuffer", "SetConsoleActiveScreenBuffer",
    "WriteConsoleOutputW", "WriteConsoleOutputA", "ReadConsoleOutputW", "ReadConsoleOutputA",
    "DnsHostnameToComputerNameW", "DnsHostnameToComputerNameA",
    "EnumSystemLanguageGroupsW", "EnumSystemLanguageGroupsA",
    "GetApplicationRestartSettings", "UnregisterApplicationRestart",
    "GetProcessIoCounters", "GetUserDefaultGeoName",
    "K32EnumPageFilesW", "K32EnumPageFilesA", "K32QueryWorkingSet",
    "QueryIdleProcessorCycleTime", "QueryIdleProcessorCycleTimeEx",
    "_lwrite", "_lcreat", "_hwrite", 0
};

// ---------------------------------------------------------------- types
typedef FARPROC (WINAPI *DelayHookFn)(LPCSTR, LPCSTR);
typedef BOOL (WINAPI *GetSTAFn)(PDWORD, PDWORD, PBOOL);
typedef HRESULT (WINAPI *WerSetFlagsFn)(DWORD);
typedef HRESULT (WINAPI *WerGetFlagsFn)(HANDLE, PDWORD);
typedef HRESULT (WINAPI *WerRegFileFn)(PCWSTR, int, DWORD);
typedef HRESULT (WINAPI *WerUnregFileFn)(PCWSTR);
typedef HRESULT (WINAPI *WerRegMemFn)(PVOID, DWORD);
typedef HRESULT (WINAPI *WerUnregMemFn)(PVOID);
typedef HRESULT (WINAPI *WerRegLocalFn)(PCWSTR);
typedef HRESULT (WINAPI *WerUnregLocalFn)(void);
typedef HANDLE (WINAPI *CCSBFn)(DWORD, DWORD, const SECURITY_ATTRIBUTES*, DWORD, LPVOID);
typedef BOOL (WINAPI *SCASBFn)(HANDLE);
typedef BOOL (WINAPI *WCOWFn)(HANDLE, const CHAR_INFO*, COORD, COORD, PSMALL_RECT);
typedef BOOL (WINAPI *DnsWFn)(LPCWSTR, LPWSTR, LPDWORD);
typedef BOOL (WINAPI *DnsAFn)(LPCSTR, LPSTR, LPDWORD);
typedef BOOL (CALLBACK *LgrpProcW)(DWORD, LPWSTR, LPWSTR, DWORD, LONG_PTR);
typedef BOOL (CALLBACK *LgrpProcA)(DWORD, LPSTR, LPSTR, DWORD, LONG_PTR);
typedef BOOL (WINAPI *EnumLgrpWFn)(LgrpProcW, DWORD, LONG_PTR);
typedef BOOL (WINAPI *EnumLgrpAFn)(LgrpProcA, DWORD, LONG_PTR);
typedef HRESULT (WINAPI *RegRestartFn)(PCWSTR, DWORD);
typedef HRESULT (WINAPI *GetRestartFn)(HANDLE, PWSTR, PDWORD, PDWORD);
typedef HRESULT (WINAPI *UnregRestartFn)(void);
typedef BOOL (WINAPI *GetIoFn)(HANDLE, PIO_COUNTERS);
typedef int (WINAPI *GeoNameFn)(LPWSTR, int);
typedef struct { DWORD cb, Reserved; SIZE_T TotalSize, TotalInUse, PeakUsage; } PFINFO;
typedef BOOL (CALLBACK *PfCbW)(LPVOID, PFINFO*, LPCWSTR);
typedef BOOL (CALLBACK *PfCbA)(LPVOID, PFINFO*, LPCSTR);
typedef BOOL (WINAPI *EnumPfWFn)(PfCbW, LPVOID);
typedef BOOL (WINAPI *EnumPfAFn)(PfCbA, LPVOID);
typedef BOOL (WINAPI *QwsFn)(HANDLE, PVOID, DWORD);
typedef BOOL (WINAPI *QipFn)(PULONG, PULONG64);
typedef BOOL (WINAPI *QipExFn)(USHORT, PULONG, PULONG64);
typedef UINT (WINAPI *LwriteFn)(HFILE, LPCCH, UINT);
typedef long (WINAPI *HwriteFn)(HFILE, LPCCH, long);
typedef HFILE (WINAPI *LcreatFn)(LPCSTR, int);

// ---------------------------------------------------------------- DelayLoadFailureHook
// Each case runs in a child (the probe re-run as "<exe> dl <case>"): for a
// (dll, proc) pair kernelbase has no stub for, Windows raises a
// noncontinuable exception, which the child's vectored handler reports
// before exiting.
static const struct { const char* dll; const char* proc; } dl_cases[] = {
    {"m1e_nosuch.dll", "NoSuchProc"},
    {"kernel32.dll", "NoSuchProc"},
    {"user32.dll", "MessageBoxW"},
    {"shell32.dll", "ShellExecuteW"},
    {0, "NoSuchProc"},
    {"m1e_nosuch.dll", 0},
};
static int dl_case;
static LONG CALLBACK dl_veh(EXCEPTION_POINTERS* p) {
    EXCEPTION_RECORD* r = p->ExceptionRecord;
    printf("dlhook_exc\t%d\t%lx\t%lx\t%lx", dl_case, r->ExceptionCode, r->ExceptionFlags,
           r->NumberParameters);
    for (DWORD i = 0; i < r->NumberParameters && i < 2; ++i) {
        const void* want = i == 0 ? (const void*)dl_cases[dl_case].dll : (const void*)dl_cases[dl_case].proc;
        printf("\t%s", (const void*)r->ExceptionInformation[i] == want ? "arg" :
                       r->ExceptionInformation[i] == 0 ? "0" : "other");
    }
    printf("\n");
    fflush(stdout);
    ExitProcess(0);
    return EXCEPTION_CONTINUE_SEARCH;
}
static void delay_hook_child(int i) {
    DelayHookFn f = (DelayHookFn)get("DelayLoadFailureHook");
    dl_case = i;
    AddVectoredExceptionHandler(1, dl_veh);
    pre();
    FARPROC r = f(dl_cases[i].dll, dl_cases[i].proc);
    DWORD e = GetLastError();
    HMODULE owner = 0; char mod[MAX_PATH] = "-";
    if (r && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCSTR)r, &owner)) {
        char full[MAX_PATH]; GetModuleFileNameA(owner, full, MAX_PATH);
        char* base = strrchr(full, '\\'); strcpy(mod, base ? base + 1 : full);
        CharLowerA(mod);
    }
    // Call the returned stub with no arguments (it stands in for the import
    // that failed) and see what it returns and sets.
    ULONG_PTR ret = 0; DWORD e2 = 0;
    if (r) {
        pre();
        ret = (ULONG_PTR)((ULONG_PTR (WINAPI *)(void))r)();
        e2 = GetLastError();
    }
    printf("dlhook\t%d\t%d\t%lx\t%s\t%llx\t%lx\n", i, r != 0, e, mod, (unsigned long long)ret, e2);
    fflush(stdout);
}
static void probe_delay_hook(const char* self) {
    if (!get("DelayLoadFailureHook")) return;
    for (int i = 0; i < (int)(sizeof dl_cases / sizeof dl_cases[0]); ++i) {
        char cmd[MAX_PATH + 32];
        sprintf(cmd, "\"%s\" dl %d", self, i);
        STARTUPINFOA si; memset(&si, 0, sizeof si); si.cb = sizeof si;
        PROCESS_INFORMATION pi;
        fflush(stdout);
        if (CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 20000);
            DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
            printf("dlhook_child\t%d\t%lx\n", i, code);
            CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        }
    }
}

// ---------------------------------------------------------------- GetSystemTimeAdjustment
static void probe_time_adjustment(void) {
    GetSTAFn f = (GetSTAFn)get("GetSystemTimeAdjustment");
    if (!f) return;
    DWORD adj = 0x11111111, inc = 0x22222222; BOOL dis = 0x33333333;
    pre();
    BOOL ok = f(&adj, &inc, &dis);
    // ~: the values are the machine's clock interrupt period.
    printf("~sta\t%d\t%lx\t%lx\t%lx\t%x\n", ok, GetLastError(), adj, inc, dis);
    ULONG minr, maxr, cur;
    typedef LONG (NTAPI *QtrFn)(PULONG, PULONG, PULONG);
    QtrFn q = (QtrFn)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryTimerResolution");
    if (q && q(&maxr, &minr, &cur) == 0)
        printf("~sta_vs_timer\t%d\t%d\n", inc == maxr, inc == cur);
}

// ---------------------------------------------------------------- WER
static void probe_wer(void) {
    WerSetFlagsFn sf = (WerSetFlagsFn)get("WerSetFlags");
    WerGetFlagsFn gf = (WerGetFlagsFn)get("WerGetFlags");
    if (sf && gf) {
        DWORD v = 0xdeadbeef; pre();
        HRESULT hr = gf(GetCurrentProcess(), &v);
        printf("wergetflags\tinitial\t%lx\t%lx\t%lx\n", hr, v, GetLastError());
        static const DWORD set[] = {1, 2, 4, 8, 0xf, 0x10, 0x20, 0x80000000u, 0xffffffffu, 0};
        for (int i = 0; i < (int)(sizeof set / sizeof set[0]); ++i) {
            pre(); HRESULT h1 = sf(set[i]); DWORD e1 = GetLastError();
            v = 0xdeadbeef; HRESULT h2 = gf(GetCurrentProcess(), &v);
            printf("wersetflags\t%lx\t%lx\t%lx\t%lx\t%lx\n", set[i], h1, e1, h2, v);
        }
        v = 0xdeadbeef; pre(); hr = gf(NULL, &v);
        printf("wergetflags\tnullproc\t%lx\t%lx\t%lx\n", hr, v, GetLastError());
        v = 0xdeadbeef; pre(); hr = gf((HANDLE)(ULONG_PTR)0x1234, &v);
        printf("wergetflags\tbadhandle\t%lx\t%lx\t%lx\n", hr, v, GetLastError());
        pre(); hr = gf(GetCurrentProcess(), NULL);
        printf("wergetflags\tnullout\t%lx\t-\t%lx\n", hr, GetLastError());
        HANDLE other = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                   GetCurrentProcessId());
        v = 0xdeadbeef; pre(); hr = gf(other, &v);
        printf("wergetflags\tlimitedhandle\t%lx\t%lx\t%lx\n", hr, v, GetLastError());
        CloseHandle(other);
        other = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE,
                            GetCurrentProcessId());
        sf(4);
        v = 0xdeadbeef; pre(); hr = gf(other, &v);
        printf("wergetflags\tvmreadhandle\t%lx\t%lx\t%lx\n", hr, v, GetLastError());
        sf(0);
        CloseHandle(other);
    }

    WerRegFileFn rf = (WerRegFileFn)get("WerRegisterFile");
    WerUnregFileFn uf = (WerUnregFileFn)get("WerUnregisterFile");
    if (rf && uf) {
        static const struct { const WCHAR* path; int type; DWORD flags; } c[] = {
            {L"C:\\vprobe\\m1e_a.txt", 1, 0},      // WerRegFileTypeUserDocument
            {L"C:\\vprobe\\m1e_a.txt", 1, 0},      // duplicate
            {L"C:\\vprobe\\m1e_A.TXT", 1, 0},      // case-differing duplicate
            {L"C:\\vprobe\\m1e_b.txt", 2, 0},      // WerRegFileTypeOther
            {L"C:\\vprobe\\m1e_c.txt", 0, 0},
            {L"C:\\vprobe\\m1e_d.txt", 3, 0},      // WerRegFileTypeMax
            {L"C:\\vprobe\\m1e_e.txt", 4, 0},
            {L"C:\\vprobe\\m1e_f.txt", 1, 1},      // WER_FILE_DELETE_WHEN_DONE
            {L"C:\\vprobe\\m1e_g.txt", 1, 2},      // WER_FILE_ANONYMOUS_DATA
            {L"C:\\vprobe\\m1e_h.txt", 1, 3},
            {L"C:\\vprobe\\m1e_i.txt", 1, 4},
            {L"C:\\vprobe\\m1e_j.txt", 1, 0x80000000u},
            {L"relative.txt", 1, 0},
            {L"", 1, 0},
            {NULL, 1, 0},
        };
        for (int i = 0; i < (int)(sizeof c / sizeof c[0]); ++i) {
            pre(); HRESULT hr = rf(c[i].path, c[i].type, c[i].flags);
            printf("werregfile\t%d\t%lx\t%lx\n", i, hr, GetLastError());
        }
        WCHAR longp[600]; wcscpy(longp, L"C:\\vprobe\\");
        for (int i = 10; i < 300; ++i) longp[i] = L'x';
        longp[300] = 0;
        pre(); HRESULT hr = rf(longp, 1, 0);
        printf("werregfile\tlong300\t%lx\t%lx\n", hr, GetLastError());
        longp[259] = 0;
        pre(); hr = rf(longp, 1, 0);
        printf("werregfile\tlong259\t%lx\t%lx\n", hr, GetLastError());
        longp[259] = L'x'; longp[260] = 0;
        pre(); hr = rf(longp, 1, 0);
        printf("werregfile\tlong260\t%lx\t%lx\n", hr, GetLastError());
        longp[259] = 0; uf(longp); longp[259] = L'x'; uf(longp);
        longp[300] = 0; uf(longp);
        static const WCHAR* un[] = {L"C:\\vprobe\\m1e_a.txt", L"C:\\vprobe\\m1e_a.txt",
                                    L"C:\\vprobe\\m1e_A.TXT", L"C:\\vprobe\\never.txt",
                                    L"", NULL};
        for (int i = 0; i < (int)(sizeof un / sizeof un[0]); ++i) {
            pre(); hr = uf(un[i]);
            printf("werunregfile\t%d\t%lx\t%lx\n", i, hr, GetLastError());
        }
        for (int i = 0; i < (int)(sizeof c / sizeof c[0]); ++i) if (c[i].path) uf(c[i].path);
        // Capacity: register distinct names until one fails.
        WCHAR nm[64]; int n = 0; HRESULT last = 0;
        for (n = 0; n < 2000; ++n) {
            swprintf(nm, 64, L"C:\\vprobe\\cap%04d.txt", n);
            last = rf(nm, 1, 0);
            if (FAILED(last)) break;
        }
        printf("werregfile\tcapacity\t%x\t%lx\n", n, last);
        for (int i = 0; i < n; ++i) { swprintf(nm, 64, L"C:\\vprobe\\cap%04d.txt", i); uf(nm); }
    }

    WerRegMemFn rm = (WerRegMemFn)get("WerRegisterMemoryBlock");
    WerUnregMemFn um = (WerUnregMemFn)get("WerUnregisterMemoryBlock");
    WerRegMemFn rx = (WerRegMemFn)get("WerRegisterExcludedMemoryBlock");
    WerUnregMemFn ux = (WerUnregMemFn)get("WerUnregisterExcludedMemoryBlock");
    static char blk[0x30000];
    for (int which = 0; which < 2; ++which) {
        WerRegMemFn r = which ? rx : rm; WerUnregMemFn u = which ? ux : um;
        const char* tag = which ? "werregexcl" : "werregmem";
        const char* utag = which ? "werunregexcl" : "werunregmem";
        if (!r || !u) continue;
        static const struct { int off; DWORD size; } c[] = {
            {0, 0x10}, {0, 0x10}, {0, 0x20}, {0x10, 0x10}, {0x100, 0},
            {0x200, 0xffff}, {0x10200, 0x10000}, {0x20200, 0x10001}, {-1, 0x10},
        };
        for (int i = 0; i < (int)(sizeof c / sizeof c[0]); ++i) {
            void* p = c[i].off < 0 ? NULL : blk + c[i].off;
            pre(); HRESULT hr = r(p, c[i].size);
            printf("%s\t%d\t%lx\t%lx\n", tag, i, hr, GetLastError());
        }
        static const int uo[] = {0, 0, 0x10, 0x100, 0x200, 0x10200, 0x20200, 0x5000, -1};
        for (int i = 0; i < (int)(sizeof uo / sizeof uo[0]); ++i) {
            void* p = uo[i] < 0 ? NULL : blk + uo[i];
            pre(); HRESULT hr = u(p);
            printf("%s\t%d\t%lx\t%lx\n", utag, i, hr, GetLastError());
        }
        int n; HRESULT last = 0;
        for (n = 0; n < 2000; ++n) { last = r(blk + n * 4, 4); if (FAILED(last)) break; }
        printf("%s\tcapacity\t%x\t%lx\n", tag, n, last);
        for (int i = 0; i < n; ++i) u(blk + i * 4);
    }
    if (rm && rx) {
        // Do the two lists share one capacity / one namespace?
        pre(); HRESULT h1 = rm(blk, 0x10); HRESULT h2 = rx(blk, 0x10);
        HRESULT h3 = um(blk); HRESULT h4 = um(blk); HRESULT h5 = ux(blk);
        printf("wermemcross\t%lx\t%lx\t%lx\t%lx\t%lx\n", h1, h2, h3, h4, h5);
    }

    WerRegLocalFn rl = (WerRegLocalFn)get("WerRegisterAppLocalDump");
    WerUnregLocalFn ul = (WerUnregLocalFn)get("WerUnregisterAppLocalDump");
    if (rl && ul) {
        pre(); HRESULT hr = ul();
        printf("werunreglocal\tnone\t%lx\t%lx\n", hr, GetLastError());
        static const WCHAR* c[] = {L"m1e\\dumps", L"m1e\\dumps", L"other", L"",
                                   L"C:\\abs\\path", L"..\\up"};  // NULL faults on Windows
        for (int i = 0; i < (int)(sizeof c / sizeof c[0]); ++i) {
            pre(); hr = rl(c[i]);
            HRESULT u1 = 0x5a5a;
            DWORD e = GetLastError();
            if (SUCCEEDED(hr)) u1 = ul();
            printf("werreglocal\t%d\t%lx\t%lx\t%lx\n", i, hr, e, u1);
        }
        WCHAR longp[400]; for (int i = 0; i < 300; ++i) longp[i] = L'a'; longp[300] = 0;
        pre(); hr = rl(longp);
        printf("werreglocal\tlong300\t%lx\t%lx\n", hr, GetLastError());
        if (SUCCEEDED(hr)) ul();
        static const int lens[] = {1, 63, 64, 200, 259, 260};
        for (int k = 0; k < 6; ++k) {
            for (int i = 0; i < lens[k]; ++i) longp[i] = L'a';
            longp[lens[k]] = 0;
            pre(); hr = rl(longp);
            printf("werreglocal\tlen\t%x\t%lx\t%lx\n", lens[k], hr, GetLastError());
            if (SUCCEEDED(hr)) ul();
        }
        static const WCHAR* dots[] = {L"a..b", L"x\\..", L"x/../y", L"..", L".\\x", L"x\\.\\y",
                                      L"\\\\server\\share", L"x:y", L"a\\..b"};
        for (int k = 0; k < (int)(sizeof dots / sizeof dots[0]); ++k) {
            pre(); hr = rl(dots[k]);
            printf("werreglocal\tpath\t%d\t%lx\t%lx\n", k, hr, GetLastError());
            if (SUCCEEDED(hr)) ul();
        }
        pre(); rl(L"x"); hr = rl(L"y");
        printf("werreglocal\tsecond\t%lx\t%lx\t%lx\n", hr, GetLastError(), ul());
        pre(); hr = ul();
        printf("werunreglocal\tafter\t%lx\t%lx\n", hr, GetLastError());
    }
}

// ---------------------------------------------------------------- console
static void dump_sbi(const char* tag, HANDLE h) {
    CONSOLE_SCREEN_BUFFER_INFO i; memset(&i, 0xcc, sizeof i);
    pre(); BOOL ok = GetConsoleScreenBufferInfo(h, &i);
    printf("%s\t%d\t%lx\t%x\t%x\t%x\t%x\t%x\t%x\t%x\t%x\t%x\t%x\t%x\n", tag, ok, GetLastError(),
           i.dwSize.X, i.dwSize.Y, i.dwCursorPosition.X, i.dwCursorPosition.Y, i.wAttributes,
           i.srWindow.Left, i.srWindow.Top, i.srWindow.Right, i.srWindow.Bottom,
           i.dwMaximumWindowSize.X, i.dwMaximumWindowSize.Y);
}

static void probe_console(void) {
    CCSBFn create = (CCSBFn)get("CreateConsoleScreenBuffer");
    SCASBFn active = (SCASBFn)get("SetConsoleActiveScreenBuffer");
    WCOWFn wow = (WCOWFn)get("WriteConsoleOutputW");
    WCOWFn woa = (WCOWFn)get("WriteConsoleOutputA");
    WCOWFn row = (WCOWFn)get("ReadConsoleOutputW");
    WCOWFn roa = (WCOWFn)get("ReadConsoleOutputA");
    if (!create) return;

    pre();
    HANDLE h = create(GENERIC_READ | GENERIC_WRITE, 0, NULL, CONSOLE_TEXTMODE_BUFFER, NULL);
    printf("ccsb\tbefore_alloc\t%d\t%lx\n", h != INVALID_HANDLE_VALUE, GetLastError());
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    // The ssh session gives the probe no console of its own; make one (hidden
    // conhost) so the console rows measure a console, then size it so the
    // buffer rows do not depend on the host terminal.
    FreeConsole();
    AllocConsole();
    HANDLE out = CreateFileA("CONOUT$", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    HANDLE in = CreateFileA("CONIN$", GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    COORD big = {80, 300};
    SetConsoleScreenBufferSize(out, big);
    SMALL_RECT win = {0, 0, 79, 24};
    SetConsoleWindowInfo(out, TRUE, &win);
    SetConsoleTextAttribute(out, 0x1e);
    COORD c0 = {3, 4}; SetConsoleCursorPosition(out, c0);
    dump_sbi("~sbi_conout", out);

    static const struct { DWORD access, share, flags; } cc[] = {
        {GENERIC_READ | GENERIC_WRITE, 0, 1},
        {GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, 1},
        {GENERIC_WRITE, 0, 1},
        {GENERIC_READ, 0, 1},
        {0, 0, 1},
        {GENERIC_READ | GENERIC_WRITE, 0, 0},
        // (flags 2, CONSOLE_GRAPHICS_BUFFER, with NULL data faults on Windows)
        {GENERIC_READ | GENERIC_WRITE, 0, 4},
        {GENERIC_ALL, 0, 1},
        {0x12345678, 0, 1},
        {GENERIC_READ | GENERIC_WRITE, 0x10, 1},
    };
    for (int i = 0; i < (int)(sizeof cc / sizeof cc[0]); ++i) {
        pre(); HANDLE b = create(cc[i].access, cc[i].share, NULL, cc[i].flags, NULL);
        DWORD e = GetLastError();
        DWORD mode = 0xdeadbeef; BOOL mok = 0;
        if (b != INVALID_HANDLE_VALUE) { mok = GetConsoleMode(b, &mode); }
        DWORD ft = b != INVALID_HANDLE_VALUE ? GetFileType(b) : 0xff;
        printf("ccsb\t%d\t%d\t%lx\t%d\t%lx\t%lx\n", i, b != INVALID_HANDLE_VALUE, e, mok, mode, ft);
        if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
    }
    {
        int dummy = 0;
        pre(); HANDLE b = create(GENERIC_READ | GENERIC_WRITE, 0, NULL, 1, &dummy);
        printf("ccsb\tdata\t%d\t%lx\n", b != INVALID_HANDLE_VALUE, GetLastError());
        if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
        SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
        pre(); b = create(GENERIC_READ | GENERIC_WRITE, 0, &sa, 1, NULL);
        DWORD fl = 0; GetHandleInformation(b, &fl);
        printf("ccsb\tinherit\t%d\t%lx\t%lx\n", b != INVALID_HANDLE_VALUE, GetLastError(), fl);
        if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
    }

    HANDLE nb = create(GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, 1, NULL);
    // A new buffer takes its size from the window, the current attributes,
    // cursor at the origin (Learn: "same size as the console window").
    dump_sbi("~sbi_new", nb);
    CONSOLE_CURSOR_INFO ci; pre(); BOOL ok = GetConsoleCursorInfo(nb, &ci);
    printf("cursorinfo_new\t%d\t%lx\t%lx\t%d\n", ok, GetLastError(), ci.dwSize, ci.bVisible);

    // Cursor position and writes are per buffer.
    COORD c1 = {5, 6}; SetConsoleCursorPosition(nb, c1);
    DWORD n = 0; pre(); ok = WriteConsoleW(nb, L"ab", 2, &n, NULL);
    printf("writeconsole_new\t%d\t%lx\t%lx\n", ok, GetLastError(), n);
    WCHAR rd[8] = {0}; COORD c2 = {5, 6}; DWORD nr = 0;
    ReadConsoleOutputCharacterW(nb, rd, 4, c2, &nr);
    printf("readchars_new\t%lx\t%04x\t%04x\t%04x\t%04x\n", nr, rd[0], rd[1], rd[2], rd[3]);
    WCHAR rdo[4] = {0}; ReadConsoleOutputCharacterW(out, rdo, 2, c2, &nr);
    printf("readchars_conout\t%lx\t%04x\t%04x\n", nr, rdo[0], rdo[1]);
    dump_sbi("~sbi_conout_after", out);
    dump_sbi("~sbi_new_after", nb);

    // SetConsoleActiveScreenBuffer
    const struct { const char* name; HANDLE h; } ac[] = {
        {"new", nb}, {"same", nb}, {"conout", out}, {"conin", in},
        {"null", NULL}, {"invalid", INVALID_HANDLE_VALUE}, {"bogus", (HANDLE)(ULONG_PTR)0x1234},
    };
    for (int i = 0; i < (int)(sizeof ac / sizeof ac[0]); ++i) {
        pre(); ok = active(ac[i].h);
        printf("scasb\t%s\t%d\t%lx\n", ac[i].name, ok, GetLastError());
    }
    {
        HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
        pre(); ok = active(ev);
        printf("scasb\tevent\t%d\t%lx\n", ok, GetLastError());
        CloseHandle(ev);
    }
    // After switching to the new buffer, CONOUT$ names it; the std handle
    // keeps naming the buffer it named.
    active(nb);
    HANDLE co2 = CreateFileA("CONOUT$", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    CONSOLE_SCREEN_BUFFER_INFO s1, s2;
    GetConsoleScreenBufferInfo(co2, &s1); GetConsoleScreenBufferInfo(nb, &s2);
    printf("conout_follows_active\t%d\n",
           s1.dwCursorPosition.X == s2.dwCursorPosition.X && s1.dwCursorPosition.Y == s2.dwCursorPosition.Y);
    CloseHandle(co2);
    active(out);

    // WriteConsoleOutputW
    CHAR_INFO cells[12];
    for (int i = 0; i < 12; ++i) { cells[i].Char.UnicodeChar = (WCHAR)(L'A' + i); cells[i].Attributes = (WORD)(0x10 + i); }
    static const struct { short bx, by, cx, cy, l, t, r, b; } wc[] = {
        {4, 3, 0, 0, 1, 1, 4, 3},     // whole 4x3 into (1,1)
        {4, 3, 1, 1, 10, 10, 12, 11}, // from (1,1) of the source
        {4, 3, 0, 0, 78, 0, 81, 2},   // clipped at the right edge
        {4, 3, 0, 0, -2, -1, 1, 1},   // clipped at the left/top
        {4, 3, 3, 2, 0, 0, 3, 2},     // source origin at the last cell
        {4, 3, 4, 0, 0, 0, 3, 2},     // source origin past the right
        {4, 3, 0, 0, 5, 5, 4, 5},     // Left > Right
        {4, 3, 0, 0, 5, 5, 5, 4},     // Top > Bottom
        {4, 3, 0, 0, 100, 0, 103, 2}, // entirely off the buffer
        {0, 0, 0, 0, 0, 0, 3, 2},     // zero buffer size
        {4, 3, 0, 0, 0, 299, 3, 301}, // clipped at the bottom
    };
    for (int i = 0; i < (int)(sizeof wc / sizeof wc[0]); ++i) {
        COORD bs = {wc[i].bx, wc[i].by}, bc = {wc[i].cx, wc[i].cy};
        SMALL_RECT r = {wc[i].l, wc[i].t, wc[i].r, wc[i].b};
        pre(); ok = wow(nb, cells, bs, bc, &r);
        printf("wcow\t%d\t%d\t%lx\t%d\t%d\t%d\t%d\n", i, ok, GetLastError(), r.Left, r.Top, r.Right, r.Bottom);
    }
    // Read back what case 0 wrote: 6x5 around (0,0).
    {
        CHAR_INFO back[30]; memset(back, 0xee, sizeof back);
        COORD bs = {6, 5}, bc = {0, 0}; SMALL_RECT r = {0, 0, 5, 4};
        pre(); ok = row(nb, back, bs, bc, &r);
        printf("rcow\tgrid\t%d\t%lx\t%d\t%d\t%d\t%d", ok, GetLastError(), r.Left, r.Top, r.Right, r.Bottom);
        for (int i = 0; i < 30; ++i) printf("\t%04x:%04x", back[i].Char.UnicodeChar, back[i].Attributes);
        printf("\n");
        // Clipped read: request past the right edge.
        memset(back, 0xee, sizeof back);
        SMALL_RECT r2 = {77, 0, 82, 0}; COORD bs2 = {6, 1};
        pre(); ok = row(nb, back, bs2, bc, &r2);
        printf("rcow\tclip\t%d\t%lx\t%d\t%d\t%d\t%d", ok, GetLastError(), r2.Left, r2.Top, r2.Right, r2.Bottom);
        for (int i = 0; i < 6; ++i) printf("\t%04x:%04x", back[i].Char.UnicodeChar, back[i].Attributes);
        printf("\n");
        SMALL_RECT r3 = {5, 5, 4, 5};
        pre(); ok = row(nb, back, bs2, bc, &r3);
        printf("rcow\tinverted\t%d\t%lx\t%d\t%d\t%d\t%d\n", ok, GetLastError(), r3.Left, r3.Top, r3.Right, r3.Bottom);
        SMALL_RECT r4 = {0, 0, 1, 0};
        pre(); ok = row(in, back, bs2, bc, &r4);
        printf("rcow\tconin\t%d\t%lx\n", ok, GetLastError());
    }
    // A / W conversions through the output code page (437 on winoracle).
    {
        SetConsoleOutputCP(437);
        CHAR_INFO ac2[4];
        ac2[0].Char.AsciiChar = 'x'; ac2[0].Attributes = 7;
        ac2[1].Char.AsciiChar = (CHAR)0x82; ac2[1].Attributes = 7;  // e-acute in 437
        ac2[2].Char.AsciiChar = (CHAR)0xdb; ac2[2].Attributes = 7;  // full block
        ac2[3].Char.AsciiChar = 0; ac2[3].Attributes = 7;
        COORD bs = {4, 1}, bc = {0, 0}; SMALL_RECT r = {0, 20, 3, 20};
        pre(); ok = woa(nb, ac2, bs, bc, &r);
        printf("wcoa\t437\t%d\t%lx\t%d\t%d\t%d\t%d\n", ok, GetLastError(), r.Left, r.Top, r.Right, r.Bottom);
        CHAR_INFO back[4]; SMALL_RECT r2 = {0, 20, 3, 20};
        row(nb, back, bs, bc, &r2);
        printf("rcow\tafter_wcoa\t%04x\t%04x\t%04x\t%04x\n", back[0].Char.UnicodeChar,
               back[1].Char.UnicodeChar, back[2].Char.UnicodeChar, back[3].Char.UnicodeChar);
        CHAR_INFO w2[3]; w2[0].Char.UnicodeChar = 0x00e9; w2[1].Char.UnicodeChar = 0x4e2d;
        w2[2].Char.UnicodeChar = 0x2588;
        for (int i = 0; i < 3; ++i) w2[i].Attributes = 7;
        COORD bs3 = {3, 1}; SMALL_RECT r3 = {0, 21, 2, 21};
        wow(nb, w2, bs3, bc, &r3);
        CHAR_INFO ab[3]; memset(ab, 0xee, sizeof ab); SMALL_RECT r4 = {0, 21, 2, 21};
        pre(); ok = roa(nb, ab, bs3, bc, &r4);
        printf("rcoa\t437\t%d\t%lx\t%04x\t%04x\t%04x\n", ok, GetLastError(),
               (unsigned short)ab[0].Char.UnicodeChar, (unsigned short)ab[1].Char.UnicodeChar,
               (unsigned short)ab[2].Char.UnicodeChar);
    }
    // Writes into the hidden buffer leave the active one alone.
    {
        CHAR_INFO back[4]; COORD bs = {4, 1}, bc = {0, 0}; SMALL_RECT r = {1, 1, 4, 1};
        row(out, back, bs, bc, &r);
        printf("rcow\tconout_untouched\t%04x\t%04x\n", back[0].Char.UnicodeChar, back[0].Attributes);
    }
    // Handle errors.
    {
        COORD bs = {1, 1}, bc = {0, 0}; SMALL_RECT r = {0, 0, 0, 0};
        pre(); ok = wow(in, cells, bs, bc, &r);
        printf("wcow\tconin\t%d\t%lx\n", ok, GetLastError());
        pre(); ok = wow(NULL, cells, bs, bc, &r);
        printf("wcow\tnull\t%d\t%lx\n", ok, GetLastError());
        HANDLE ro = create(GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, 1, NULL);
        pre(); ok = wow(ro, cells, bs, bc, &r);
        printf("wcow\treadonly\t%d\t%lx\n", ok, GetLastError());
        CHAR_INFO b1; pre(); ok = row(ro, &b1, bs, bc, &r);
        printf("rcow\treadonly\t%d\t%lx\n", ok, GetLastError());
        CloseHandle(ro);
        HANDLE wo = create(GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, 1, NULL);
        pre(); ok = row(wo, &b1, bs, bc, &r);
        printf("rcow\twriteonly\t%d\t%lx\n", ok, GetLastError());
        CloseHandle(wo);
    }
    // Closing the active buffer: the console falls back to... measure.
    active(nb);
    pre(); ok = CloseHandle(nb);
    printf("close_active\t%d\t%lx\n", ok, GetLastError());
    HANDLE co3 = CreateFileA("CONOUT$", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    CONSOLE_SCREEN_BUFFER_INFO s3; ok = GetConsoleScreenBufferInfo(co3, &s3);
    printf("conout_after_close_active\t%d\t%d\t%d\t%x\n", co3 != INVALID_HANDLE_VALUE, ok,
           s3.dwCursorPosition.X == 3 && s3.dwCursorPosition.Y == 4, s3.wAttributes);
    if (co3 != INVALID_HANDLE_VALUE) CloseHandle(co3);
    active(out);
    CloseHandle(out); CloseHandle(in);
    FreeConsole();
}

// ---------------------------------------------------------------- DnsHostnameToComputerName
static void probe_dns(void) {
    DnsWFn w = (DnsWFn)get("DnsHostnameToComputerNameW");
    DnsAFn a = (DnsAFn)get("DnsHostnameToComputerNameA");
    static const WCHAR* names_w[] = {
        L"my-host.example.com", L"averyveryverylonghostname", L"short", L"Mixed.Case",
        L"a_b", L"a b", L"x.", L".lead", L"", L"exactly15chars1", L"sixteen16chars16",
        L"\u00fcber.de", L"123", L"a*b?c", L"dots.in.many.parts",
    };
    for (int i = 0; i < (int)(sizeof names_w / sizeof names_w[0]); ++i) {
        static const DWORD sizes[] = {32, 16, 0};
        for (int s = 0; s < 3; ++s) {
            WCHAR buf[40]; for (int k = 0; k < 40; ++k) buf[k] = L'#';
            DWORD sz = sizes[s];
            pre(); BOOL ok = w(names_w[i], buf, &sz);
            DWORD e = GetLastError();
            printf("dnsw\t%d\t%lx\t%d\t%lx\t%lx\t", i, sizes[s], ok, e, sz);
            if (ok) wstr(buf); else printf("%04x", buf[0]);
            printf("\n");
        }
    }
    // Tight sizes around the result length for one name.
    for (DWORD s = 5; s <= 9; ++s) {
        WCHAR buf[40]; for (int k = 0; k < 40; ++k) buf[k] = L'#';
        DWORD sz = s; pre(); BOOL ok = w(L"my-host.example.com", buf, &sz);
        printf("dnsw\ttight\t%lx\t%d\t%lx\t%lx\t%04x\t%04x\n", s, ok, GetLastError(), sz, buf[0], buf[s < 40 ? s - 1 : 0]);
    }
    { DWORD sz = 32; WCHAR buf[40]; pre(); BOOL ok = w(NULL, buf, &sz);
      printf("dnsw\tnullname\t%d\t%lx\t%lx\n", ok, GetLastError(), sz); }
    { DWORD sz = 0; pre(); BOOL ok = w(L"abc", NULL, &sz);
      printf("dnsw\tnullbuf0\t%d\t%lx\t%lx\n", ok, GetLastError(), sz); }
    // (A NULL buffer with a nonzero size, and a NULL size pointer, fault.)
    static const char* names_a[] = {"my-host.example.com", "averyveryverylonghostname",
                                    "Mixed.Case", "\xfc" "ber", ""};
    for (int i = 0; i < (int)(sizeof names_a / sizeof names_a[0]); ++i) {
        static const DWORD sizes[] = {32, 4, 0};
        for (int s = 0; s < 3; ++s) {
            char buf[40]; memset(buf, '#', sizeof buf);
            DWORD sz = sizes[s];
            pre(); BOOL ok = a(names_a[i], buf, &sz);
            DWORD e = GetLastError();
            printf("dnsa\t%d\t%lx\t%d\t%lx\t%lx\t", i, sizes[s], ok, e, sz);
            if (ok) astr(buf); else printf("%02x%02x%02x%02x%02x", (unsigned char)buf[0],
                                           (unsigned char)buf[1], (unsigned char)buf[2],
                                           (unsigned char)buf[3], (unsigned char)buf[4]);
            printf("\n");
        }
    }
    { DWORD sz = 32; char buf[40]; pre(); BOOL ok = a(NULL, buf, &sz);
      printf("dnsa\tnullname\t%d\t%lx\t%lx\n", ok, GetLastError(), sz); }
}

// ---------------------------------------------------------------- EnumSystemLanguageGroups
static int lg_count; static int lg_stop;
static BOOL CALLBACK lgw(DWORD id, LPWSTR s, LPWSTR name, DWORD fl, LONG_PTR lp) {
    ++lg_count;
    printf("lgrpw\t%lx\t%lx\t", (DWORD)lp, id); wstr(s); printf("\t"); wstr(name);
    printf("\t%lx\n", fl);
    return lg_stop ? lg_count < lg_stop : TRUE;
}
static BOOL CALLBACK lga(DWORD id, LPSTR s, LPSTR name, DWORD fl, LONG_PTR lp) {
    ++lg_count;
    printf("lgrpa\t%lx\t%lx\t", (DWORD)lp, id); astr(s); printf("\t"); astr(name);
    printf("\t%lx\n", fl);
    return TRUE;
}
static void probe_lgrp(void) {
    EnumLgrpWFn w = (EnumLgrpWFn)get("EnumSystemLanguageGroupsW");
    EnumLgrpAFn a = (EnumLgrpAFn)get("EnumSystemLanguageGroupsA");
    static const DWORD fl[] = {1, 2, 0, 3, 4, 0x80000000u};
    for (int i = 0; i < 6; ++i) {
        lg_count = 0; pre(); BOOL ok = w(lgw, fl[i], 0x100 + i);
        printf("lgrpw_ret\t%lx\t%d\t%lx\t%x\n", fl[i], ok, GetLastError(), lg_count);
    }
    lg_count = 0; lg_stop = 3; pre(); BOOL ok = w(lgw, 2, 0x200);
    printf("lgrpw_ret\tstop3\t%d\t%lx\t%x\n", ok, GetLastError(), lg_count);
    lg_stop = 0;
    pre(); ok = w(NULL, 1, 0);
    printf("lgrpw_ret\tnullproc\t%d\t%lx\n", ok, GetLastError());
    lg_count = 0; pre(); ok = a(lga, 2, 0x300);
    printf("lgrpa_ret\t2\t%d\t%lx\t%x\n", ok, GetLastError(), lg_count);
    pre(); ok = a(NULL, 1, 0);
    printf("lgrpa_ret\tnullproc\t%d\t%lx\n", ok, GetLastError());
    lg_count = 0; pre(); ok = a(lga, 0, 0x301);
    printf("lgrpa_ret\t0\t%d\t%lx\t%x\n", ok, GetLastError(), lg_count);
}

// ---------------------------------------------------------------- restart
static void probe_restart(void) {
    GetRestartFn g = (GetRestartFn)get("GetApplicationRestartSettings");
    UnregRestartFn u = (UnregRestartFn)get("UnregisterApplicationRestart");
    RegRestartFn r = (RegRestartFn)get("RegisterApplicationRestart");
    WCHAR buf[64]; DWORD sz, fl; HRESULT hr;
    sz = 64; fl = 0x77; pre(); hr = g(GetCurrentProcess(), buf, &sz, &fl);
    printf("getrestart\tnone\t%lx\t%lx\t%lx\t%lx\n", hr, GetLastError(), sz, fl);
    sz = 0; fl = 0x77; pre(); hr = g(GetCurrentProcess(), NULL, &sz, &fl);
    printf("getrestart\tnone_null\t%lx\t%lx\t%lx\t%lx\n", hr, GetLastError(), sz, fl);
    pre(); hr = u();
    printf("unregrestart\tnone\t%lx\t%lx\n", hr, GetLastError());
    pre(); hr = g(GetCurrentProcess(), buf, NULL, &fl);
    printf("getrestart\tnullsize\t%lx\t%lx\n", hr, GetLastError());
    sz = 64; pre(); hr = g(NULL, buf, &sz, &fl);
    printf("getrestart\tnullproc\t%lx\t%lx\t%lx\n", hr, GetLastError(), sz);
    sz = 64; pre(); hr = g(GetCurrentProcess(), buf, &sz, NULL);
    printf("getrestart\tnullflags\t%lx\t%lx\t%lx\n", hr, GetLastError(), sz);
    // With a registration (Windows records it; reported for reference).
    pre(); hr = r(L"/restarted", 0);
    printf("regrestart\tbasic\t%lx\t%lx\n", hr, GetLastError());
    sz = 64; fl = 0x77; memset(buf, 0, sizeof buf); pre(); hr = g(GetCurrentProcess(), buf, &sz, &fl);
    printf("getrestart\tregistered\t%lx\t%lx\t%lx\t%lx\t", hr, GetLastError(), sz, fl); wstr(buf); printf("\n");
    sz = 0; pre(); hr = g(GetCurrentProcess(), NULL, &sz, &fl);
    printf("getrestart\tregistered_null\t%lx\t%lx\t%lx\n", hr, GetLastError(), sz);
    sz = 3; pre(); hr = g(GetCurrentProcess(), buf, &sz, &fl);
    printf("getrestart\tregistered_small\t%lx\t%lx\t%lx\n", hr, GetLastError(), sz);
    pre(); hr = u();
    printf("unregrestart\tregistered\t%lx\t%lx\n", hr, GetLastError());
    sz = 64; pre(); hr = g(GetCurrentProcess(), buf, &sz, &fl);
    printf("getrestart\tafter_unreg\t%lx\t%lx\t%lx\n", hr, GetLastError(), sz);
}

// ---------------------------------------------------------------- IO counters
static void probe_io(void) {
    GetIoFn f = (GetIoFn)get("GetProcessIoCounters");
    IO_COUNTERS a, b; memset(&a, 0, sizeof a);
    pre(); BOOL ok = f(GetCurrentProcess(), &a);
    printf("~io\tself\t%d\t%lx\t%llx\t%llx\t%llx\t%llx\t%llx\t%llx\n", ok, GetLastError(),
           a.ReadOperationCount, a.WriteOperationCount, a.OtherOperationCount,
           a.ReadTransferCount, a.WriteTransferCount, a.OtherTransferCount);
    CreateDirectoryA(TMP, NULL);
    char data[100]; memset(data, 'x', sizeof data); DWORD n;
    // Deltas captured around each single call.
    {
        HANDLE h2 = CreateFileA(TMP "\\io2.bin", GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        IO_COUNTERS x, y;
        f(GetCurrentProcess(), &x); WriteFile(h2, data, 100, &n, NULL); f(GetCurrentProcess(), &y);
        printf("io\twrite100\t%llx\t%llx\t%llx\t%llx\t%llx\t%llx\n",
               y.ReadOperationCount - x.ReadOperationCount, y.WriteOperationCount - x.WriteOperationCount,
               y.OtherOperationCount - x.OtherOperationCount, y.ReadTransferCount - x.ReadTransferCount,
               y.WriteTransferCount - x.WriteTransferCount, y.OtherTransferCount - x.OtherTransferCount);
        SetFilePointer(h2, 0, NULL, FILE_BEGIN);
        f(GetCurrentProcess(), &x); ReadFile(h2, data, 60, &n, NULL); f(GetCurrentProcess(), &y);
        printf("io\tread60\t%llx\t%llx\t%llx\t%llx\t%llx\t%llx\n",
               y.ReadOperationCount - x.ReadOperationCount, y.WriteOperationCount - x.WriteOperationCount,
               y.OtherOperationCount - x.OtherOperationCount, y.ReadTransferCount - x.ReadTransferCount,
               y.WriteTransferCount - x.WriteTransferCount, y.OtherTransferCount - x.OtherTransferCount);
        f(GetCurrentProcess(), &x); ReadFile(h2, data, 60, &n, NULL); f(GetCurrentProcess(), &y);
        printf("io\tread_eof_partial\t%lx\t%llx\t%llx\t%llx\t%llx\t%llx\t%llx\n", n,
               y.ReadOperationCount - x.ReadOperationCount, y.WriteOperationCount - x.WriteOperationCount,
               y.OtherOperationCount - x.OtherOperationCount, y.ReadTransferCount - x.ReadTransferCount,
               y.WriteTransferCount - x.WriteTransferCount, y.OtherTransferCount - x.OtherTransferCount);
        f(GetCurrentProcess(), &x); ReadFile(h2, data, 60, &n, NULL); f(GetCurrentProcess(), &y);
        printf("io\tread_at_eof\t%lx\t%llx\t%llx\t%llx\t%llx\t%llx\t%llx\n", n,
               y.ReadOperationCount - x.ReadOperationCount, y.WriteOperationCount - x.WriteOperationCount,
               y.OtherOperationCount - x.OtherOperationCount, y.ReadTransferCount - x.ReadTransferCount,
               y.WriteTransferCount - x.WriteTransferCount, y.OtherTransferCount - x.OtherTransferCount);
        f(GetCurrentProcess(), &x); WriteFile(h2, data, 0, &n, NULL); f(GetCurrentProcess(), &y);
        printf("io\twrite0\t%llx\t%llx\t%llx\t%llx\t%llx\t%llx\n",
               y.ReadOperationCount - x.ReadOperationCount, y.WriteOperationCount - x.WriteOperationCount,
               y.OtherOperationCount - x.OtherOperationCount, y.ReadTransferCount - x.ReadTransferCount,
               y.WriteTransferCount - x.WriteTransferCount, y.OtherTransferCount - x.OtherTransferCount);
        f(GetCurrentProcess(), &x); DeviceIoControl(h2, 0x90000 /*FSCTL? arbitrary*/, NULL, 0, NULL, 0, &n, NULL); f(GetCurrentProcess(), &y);
        printf("io\tioctl\t%llx\t%llx\t%llx\t%llx\t%llx\t%llx\n",
               y.ReadOperationCount - x.ReadOperationCount, y.WriteOperationCount - x.WriteOperationCount,
               y.OtherOperationCount - x.OtherOperationCount, y.ReadTransferCount - x.ReadTransferCount,
               y.WriteTransferCount - x.WriteTransferCount, y.OtherTransferCount - x.OtherTransferCount);
        CloseHandle(h2); DeleteFileA(TMP "\\io2.bin");
        HANDLE rp, wp; CreatePipe(&rp, &wp, NULL, 0);
        f(GetCurrentProcess(), &x); WriteFile(wp, data, 10, &n, NULL); f(GetCurrentProcess(), &y);
        printf("io\tpipewrite10\t%llx\t%llx\t%llx\t%llx\t%llx\t%llx\n",
               y.ReadOperationCount - x.ReadOperationCount, y.WriteOperationCount - x.WriteOperationCount,
               y.OtherOperationCount - x.OtherOperationCount, y.ReadTransferCount - x.ReadTransferCount,
               y.WriteTransferCount - x.WriteTransferCount, y.OtherTransferCount - x.OtherTransferCount);
        CloseHandle(rp); CloseHandle(wp);
    }
    pre(); ok = f(NULL, &b);
    printf("io\tnullproc\t%d\t%lx\n", ok, GetLastError());
    pre(); ok = f((HANDLE)(ULONG_PTR)0x1234, &b);
    printf("io\tbadhandle\t%d\t%lx\n", ok, GetLastError());
    HANDLE lim = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId());
    pre(); ok = f(lim, &b);
    printf("io\tlimited\t%d\t%lx\n", ok, GetLastError());
    CloseHandle(lim);
    HANDLE th = GetCurrentThread();
    pre(); ok = f(th, &b);
    printf("io\tthreadhandle\t%d\t%lx\n", ok, GetLastError());
}

// ---------------------------------------------------------------- GetUserDefaultGeoName
static void probe_geo(void) {
    GeoNameFn f = (GeoNameFn)get("GetUserDefaultGeoName");
    WCHAR buf[16];
    for (int i = 0; i < 16; ++i) buf[i] = L'#';
    pre(); int r = f(buf, 16);
    printf("~geoname\tfull\t%x\t%lx\t", r, GetLastError()); wstr(buf); printf("\n");
    int need = r;
    pre(); r = f(NULL, 0);
    printf("geoname\tquery\t%d\t%lx\n", r == need, GetLastError());
    for (int s = need - 1; s >= 0 && s >= need - 2; --s) {
        for (int i = 0; i < 16; ++i) buf[i] = L'#';
        pre(); r = f(buf, s);
        printf("geoname\tsmall\t%d\t%x\t%lx\t%04x\n", need - s, r, GetLastError(), buf[0]);
    }
    pre(); r = f(NULL, 16);
    printf("geoname\tnullbuf\t%x\t%lx\n", r, GetLastError());
    pre(); r = f(buf, -1);
    printf("geoname\tnegative\t%x\t%lx\n", r, GetLastError());
    pre(); r = f(buf, need);
    printf("geoname\texact\t%d\t%lx\n", r == need, GetLastError());
    // Consistency with GetUserGeoID/GetGeoInfo(GEO_ISO2).
    GEOID id = GetUserGeoID(GEOCLASS_NATION);
    WCHAR iso[8] = {0}; GetGeoInfoW(id, GEO_ISO2, iso, 8, 0);
    f(buf, 16);
    printf("geoname\tmatches_iso2\t%d\n", lstrcmpW(iso, buf) == 0);
}

// ---------------------------------------------------------------- page files
static int pf_count;
static BOOL CALLBACK pfw(LPVOID ctx, PFINFO* i, LPCWSTR name) {
    ++pf_count;
    printf("~pagefilew\t%lx\t%lx\t%lx\t%d\t%d\t", (DWORD)(ULONG_PTR)ctx, i->cb, i->Reserved,
           i->TotalSize >= i->TotalInUse, i->PeakUsage >= i->TotalInUse);
    wstr(name); printf("\n");
    return TRUE;
}
static BOOL CALLBACK pfa(LPVOID ctx, PFINFO* i, LPCSTR name) {
    ++pf_count;
    printf("~pagefilea\t%lx\t%lx\t%lx\t", (DWORD)(ULONG_PTR)ctx, i->cb, i->Reserved);
    astr(name); printf("\n");
    return FALSE;
}
static void probe_pagefiles(void) {
    EnumPfWFn w = (EnumPfWFn)get("K32EnumPageFilesW");
    EnumPfAFn a = (EnumPfAFn)get("K32EnumPageFilesA");
    pf_count = 0; pre(); BOOL ok = w(pfw, (LPVOID)0x1234);
    printf("~pagefilew_ret\t%d\t%lx\t%x\n", ok, GetLastError(), pf_count);
    pf_count = 0; pre(); ok = a(pfa, (LPVOID)0x4321);
    printf("~pagefilea_ret\t%d\t%lx\t%x\n", ok, GetLastError(), pf_count);
    // (A NULL callback faults on Windows.)
}

// ---------------------------------------------------------------- working set
static volatile int ws_static = 1;
static void probe_ws(void) {
    QwsFn f = (QwsFn)get("K32QueryWorkingSet");
    const DWORD ps = sizeof(ULONG_PTR);
    ULONG_PTR small[4] = {0x1111, 0x2222, 0x3333, 0x4444};
    pre(); BOOL ok = f(GetCurrentProcess(), small, sizeof small);
    printf("~qws\tsmall\t%d\t%lx\t%d\t%llx\n", ok, GetLastError(), small[0] > 3,
           (unsigned long long)small[1]);
    ULONG_PTR one = 0x5555;
    pre(); ok = f(GetCurrentProcess(), &one, ps);
    printf("~qws\tcountonly\t%d\t%lx\t%d\n", ok, GetLastError(), one > 3);
    char tiny[4] = {1, 2, 3, 4};
    pre(); ok = f(GetCurrentProcess(), tiny, ps - 1);
    printf("qws\ttoosmall\t%d\t%lx\t%02x%02x%02x\n", ok, GetLastError(), tiny[0], tiny[1], tiny[2]);
    pre(); ok = f(GetCurrentProcess(), NULL, 0);
    printf("qws\tnull0\t%d\t%lx\n", ok, GetLastError());
    pre(); ok = f(NULL, small, sizeof small);
    printf("qws\tnullproc\t%d\t%lx\n", ok, GetLastError());
    HANDLE lim = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId());
    pre(); ok = f(lim, small, sizeof small);
    printf("qws\tlimited\t%d\t%lx\n", ok, GetLastError());
    CloseHandle(lim);
    lim = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, GetCurrentProcessId());
    pre(); ok = f(lim, small, sizeof small);
    printf("qws\tquery_no_vmread\t%d\t%lx\n", ok, GetLastError());
    CloseHandle(lim);
    SIZE_T cap = 1 << 22;
    ULONG_PTR* big = (ULONG_PTR*)VirtualAlloc(NULL, cap, MEM_COMMIT, PAGE_READWRITE);
    ws_static = 2;
    pre(); ok = f(GetCurrentProcess(), big, (DWORD)cap);
    DWORD e = GetLastError();
    ULONG_PTR n = big[0];
    // Look up a few known pages: this function's code, ws_static, the stack,
    // the big buffer itself, a kernel32 code page.
    ULONG_PTR targets[5] = {(ULONG_PTR)&probe_ws, (ULONG_PTR)&ws_static, (ULONG_PTR)&cap,
                            (ULONG_PTR)big, (ULONG_PTR)GetProcAddress(k32, "GetTickCount")};
    int sorted = 1;
    for (ULONG_PTR i = 2; i <= n && i < cap / ps; ++i)
        if ((big[i] >> 12) < (big[i - 1] >> 12)) { sorted = 0; break; }
    printf("~qws\tfull\t%d\t%lx\t%d\t%d\n", ok, e, n > 10, sorted);
    for (int t = 0; t < 5; ++t) {
        ULONG_PTR page = targets[t] >> 12, found = 0;
        for (ULONG_PTR i = 1; i <= n && i < cap / ps; ++i)
            if ((big[i] >> 12) == page) { found = big[i] & 0xfff; break; }
        // flags: Protection 0-4, ShareCount 5-7, Shared 8, Reserved 9-11
        printf("qws\tpage\t%d\t%d\t%llx\t%llx\t%llx\n", t, found != 0,
               (unsigned long long)(found & 0x1f), (unsigned long long)((found >> 8) & 1),
               (unsigned long long)((found >> 9) & 7));
    }
    VirtualFree(big, 0, MEM_RELEASE);
}

// ---------------------------------------------------------------- idle cycle time
static void probe_idle(void) {
    QipFn f = (QipFn)get("QueryIdleProcessorCycleTime");
    QipExFn fx = (QipExFn)get("QueryIdleProcessorCycleTimeEx");
    SYSTEM_INFO si; GetSystemInfo(&si);
    DWORD ncpu = si.dwNumberOfProcessors;
    ULONG64 v[256]; ULONG len;
    len = sizeof v; pre(); BOOL ok = f(&len, v);
    printf("idle\tfull\t%d\t%lx\t%d\t%d\n", ok, GetLastError(), len == ncpu * 8, v[0] != 0);
    len = 0; pre(); ok = f(&len, NULL);
    printf("idle\tquery\t%d\t%lx\t%d\n", ok, GetLastError(), len == ncpu * 8);
    len = 8; v[0] = 0x77; v[1] = 0x88; pre(); ok = f(&len, v);
    printf("idle\tone\t%d\t%lx\t%d\t%d\t%llx\n", ok, GetLastError(), len == ncpu * 8, v[0] != 0x77,
           v[1]);
    len = 0; pre(); ok = f(&len, v);
    printf("idle\tzero_withbuf\t%d\t%lx\t%d\n", ok, GetLastError(), len == ncpu * 8);
    len = ncpu * 8 + 5; pre(); ok = f(&len, v);
    printf("idle\toversize\t%d\t%lx\t%d\n", ok, GetLastError(), len == ncpu * 8);
    len = 12; pre(); ok = f(&len, v);
    printf("idle\tunaligned12\t%d\t%lx\t%d\n", ok, GetLastError(), len == ncpu * 8);
    len = sizeof v; pre(); ok = f(&len, v);
    ULONG64 a0 = v[0]; Sleep(50); len = sizeof v; f(&len, v);
    printf("idle\tmonotonic\t%d\t%d\n", ok, v[0] >= a0);
    len = sizeof v; pre(); ok = fx(0, &len, v);
    printf("idleex\tgroup0\t%d\t%lx\t%d\n", ok, GetLastError(), len == ncpu * 8);
    len = sizeof v; pre(); ok = fx(1, &len, v);
    printf("idleex\tgroup1\t%d\t%lx\t%lx\n", ok, GetLastError(), len);
    len = sizeof v; pre(); ok = fx(0xffff, &len, v);
    printf("idleex\tgroupffff\t%d\t%lx\t%lx\n", ok, GetLastError(), len);
    len = 0; pre(); ok = fx(0, &len, NULL);
    printf("idleex\tquery\t%d\t%lx\t%d\n", ok, GetLastError(), len == ncpu * 8);
    // (A NULL length pointer faults on Windows; not called.)
}

// ---------------------------------------------------------------- _lcreat/_lwrite/_hwrite
static void probe_lfile(void) {
    LcreatFn cr = (LcreatFn)get("_lcreat");
    LwriteFn lw = (LwriteFn)get("_lwrite");
    HwriteFn hw = (HwriteFn)get("_hwrite");
    CreateDirectoryA(TMP, NULL);
    const char* p = TMP "\\lf.bin";
    DeleteFileA(p);
    pre(); HFILE h = cr(p, 0);
    printf("lcreat\tnew\t%d\t%lx\t%lx\n", h != HFILE_ERROR, GetLastError(), GetFileAttributesA(p));
    pre(); UINT n = lw(h, "hello world", 11);
    printf("lwrite\t11\t%x\t%lx\n", n, GetLastError());
    pre(); long ln = hw(h, "ABCDEF", 6);
    printf("hwrite\t6\t%lx\t%lx\n", ln, GetLastError());
    _llseek(h, 4, 0);
    pre(); n = lw(h, "", 0);
    printf("lwrite\ttruncate0\t%x\t%lx\t%lx\n", n, GetLastError(), GetFileSize((HANDLE)(ULONG_PTR)h, NULL));
    _llseek(h, 2, 0);
    pre(); ln = hw(h, "", 0);
    printf("hwrite\ttruncate0\t%lx\t%lx\t%lx\n", ln, GetLastError(), GetFileSize((HANDLE)(ULONG_PTR)h, NULL));
    pre(); n = lw(h, NULL, 3);
    printf("lwrite\tnullbuf\t%x\t%lx\n", n, GetLastError());
    // HFILE is the Win32 handle: WriteFile/ReadFile on it work.
    DWORD w = 0; BOOL ok = WriteFile((HANDLE)(ULONG_PTR)h, "zz", 2, &w, NULL);
    printf("lcreat\tis_win32_handle\t%d\t%lx\t%lx\n", ok, w, GetFileSize((HANDLE)(ULONG_PTR)h, NULL));
    _lclose(h);
    HANDLE fh = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    char rd[16] = {0}; DWORD r = 0; ReadFile(fh, rd, 15, &r, NULL); CloseHandle(fh);
    printf("lfile\tcontent\t%lx\t", r); astr(rd); printf("\n");
    // _lwrite on a CreateFile handle.
    HANDLE wh = CreateFileA(p, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    pre(); n = lw((HFILE)(ULONG_PTR)wh, "Q", 1);
    printf("lwrite\tcreatefile_handle\t%x\t%lx\n", n, GetLastError());
    CloseHandle(wh);
    // _lcreat truncates an existing file and applies attributes.
    static const int attrs[] = {0, 1, 2, 4, 6, 0x20, 0x80, 0x100};
    for (int i = 0; i < (int)(sizeof attrs / sizeof attrs[0]); ++i) {
        char q[64]; sprintf(q, TMP "\\la%d.bin", i);
        SetFileAttributesA(q, FILE_ATTRIBUTE_NORMAL); DeleteFileA(q);
        pre(); HFILE hh = cr(q, attrs[i]);
        DWORD e = GetLastError();
        UINT wn = hh != HFILE_ERROR ? lw(hh, "x", 1) : 0xdead;
        if (hh != HFILE_ERROR) _lclose(hh);
        printf("lcreat\tattr\t%x\t%d\t%lx\t%lx\t%x\n", attrs[i], hh != HFILE_ERROR, e, GetFileAttributesA(q), wn);
        SetFileAttributesA(q, FILE_ATTRIBUTE_NORMAL); DeleteFileA(q);
    }
    pre(); h = cr(p, 0);
    printf("lcreat\texisting\t%d\t%lx\t%lx\n", h != HFILE_ERROR, GetLastError(), GetFileSize((HANDLE)(ULONG_PTR)h, NULL));
    // Exclusive: a second open of the same file while _lcreat's handle is open.
    HANDLE again = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    printf("lcreat\tshare_read\t%d\t%lx\n", again != INVALID_HANDLE_VALUE, GetLastError());
    if (again != INVALID_HANDLE_VALUE) CloseHandle(again);
    _lclose(h);
    pre(); h = cr(TMP "\\nodir\\x.bin", 0);
    printf("lcreat\tnodir\t%lx\t%lx\n", (DWORD)h, GetLastError());
    pre(); h = cr(NULL, 0);
    printf("lcreat\tnull\t%lx\t%lx\n", (DWORD)h, GetLastError());
    pre(); n = lw(HFILE_ERROR, "x", 1);
    printf("lwrite\tbadhandle\t%x\t%lx\n", n, GetLastError());
    pre(); n = lw(0, "x", 1);
    printf("lwrite\tnullhandle\t%x\t%lx\n", n, GetLastError());
    pre(); ln = hw(HFILE_ERROR, "x", 1);
    printf("hwrite\tbadhandle\t%lx\t%lx\n", ln, GetLastError());
    // Readonly handle.
    HFILE ro = _lopen(p, OF_READ);
    pre(); n = lw(ro, "x", 1);
    printf("lwrite\treadonly\t%x\t%lx\n", n, GetLastError());
    _lclose(ro);
    // _lopen modes (OF_READ/OF_WRITE/OF_READWRITE | OF_SHARE_*), _lread,
    // _llseek, _hread and _lclose on the same Win32 handles.
    {
        HANDLE fh2 = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        DWORD w2; WriteFile(fh2, "0123456789", 10, &w2, NULL); CloseHandle(fh2);
        static const int modes[] = {0, 1, 2, 3, 0x10, 0x20, 0x30, 0x40, 0x50, 0x12, 0x42};
        for (int i = 0; i < (int)(sizeof modes / sizeof modes[0]); ++i) {
            pre(); HFILE lh = _lopen(p, modes[i]);
            DWORD e = GetLastError();
            char rb[4] = {0}; pre(); UINT rn = lh != HFILE_ERROR ? _lread(lh, rb, 3) : 0xdead;
            DWORD re = GetLastError();
            pre(); UINT wn = lh != HFILE_ERROR ? lw(lh, "w", 1) : 0xdead;
            DWORD we = GetLastError();
            // A second open while this one is held: what the share mode denies.
            HANDLE o1 = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            HANDLE o2 = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            printf("lopen\t%x\t%d\t%lx\t%x\t%lx\t%x\t%lx\t%d\t%d\n", modes[i], lh != HFILE_ERROR, e,
                   rn, re, wn, we, o1 != INVALID_HANDLE_VALUE, o2 != INVALID_HANDLE_VALUE);
            if (o1 != INVALID_HANDLE_VALUE) CloseHandle(o1);
            if (o2 != INVALID_HANDLE_VALUE) CloseHandle(o2);
            if (lh != HFILE_ERROR) _lclose(lh);
        }
        HFILE lh = _lopen(p, 2);
        pre(); LONG pos = _llseek(lh, 3, 0); printf("llseek\tbegin3\t%lx\t%lx\n", pos, GetLastError());
        pre(); pos = _llseek(lh, 2, 1); printf("llseek\tcur2\t%lx\t%lx\n", pos, GetLastError());
        pre(); pos = _llseek(lh, -1, 2); printf("llseek\tendm1\t%lx\t%lx\n", pos, GetLastError());
        pre(); pos = _llseek(lh, -20, 0); printf("llseek\tnegative\t%lx\t%lx\n", pos, GetLastError());
        pre(); pos = _llseek(lh, 0, 3); printf("llseek\torigin3\t%lx\t%lx\n", pos, GetLastError());
        pre(); pos = _llseek(lh, 100, 0); printf("llseek\tpast_end\t%lx\t%lx\n", pos, GetLastError());
        char rb[16] = {0};
        pre(); UINT rn = _lread(lh, rb, 4); printf("lread\tat_past_end\t%x\t%lx\n", rn, GetLastError());
        _llseek(lh, 0, 0);
        pre(); rn = _lread(lh, rb, 0); printf("lread\tzero\t%x\t%lx\n", rn, GetLastError());
        pre(); rn = _lread(lh, NULL, 3); printf("lread\tnullbuf\t%x\t%lx\n", rn, GetLastError());
        pre(); long hn = _hread(lh, rb, 15); printf("hread\t15\t%lx\t%lx\t", hn, GetLastError()); astr(rb); printf("\n");
        pre(); int cl = _lclose(lh); printf("lclose\topen\t%x\t%lx\n", cl, GetLastError());
        pre(); cl = _lclose(lh); printf("lclose\tagain\t%x\t%lx\n", cl, GetLastError());
        pre(); cl = _lclose(HFILE_ERROR); printf("lclose\tbad\t%x\t%lx\n", cl, GetLastError());
        pre(); rn = _lread(HFILE_ERROR, rb, 1); printf("lread\tbad\t%x\t%lx\n", rn, GetLastError());
        pre(); pos = _llseek(HFILE_ERROR, 0, 0); printf("llseek\tbad\t%lx\t%lx\n", pos, GetLastError());
        pre(); lh = _lopen(TMP "\\nosuch.bin", 0); printf("lopen\tmissing\t%lx\t%lx\n", (DWORD)lh, GetLastError());
    }
    DeleteFileA(p);
    RemoveDirectoryA(TMP);
}

int main(int argc, char** argv) {
    k32 = GetModuleHandleA("kernel32.dll");
    if (argc == 3 && !strcmp(argv[1], "dl")) { delay_hook_child(atoi(argv[2])); return 0; }
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    printf("b\t%d\n", (int)sizeof(void*));
    for (int i = 0; names[i]; ++i) printf("p\t%s\t%d\n", names[i], get(names[i]) != 0);
    char self[MAX_PATH]; GetModuleFileNameA(NULL, self, MAX_PATH);
    probe_delay_hook(self);
    probe_time_adjustment();
    probe_wer();
    probe_dns();
    probe_lgrp();
    probe_restart();
    probe_geo();
    probe_pagefiles();
    probe_ws();
    probe_idle();
    probe_lfile();
    probe_io();
    fflush(stdout);
    probe_console();
    fflush(stdout);
    return 0;
}
