/* Oracle probe: ntdll loader module natives (LdrGetDllHandle* / LdrAddRefDll /
 * LdrUnloadDll / LdrFindEntryForAddress / LdrEnumerateLoadedModules /
 * LdrDisableThreadCalloutsForDll / Ldr*DllDirectory* / LdrGetDllPath /
 * LdrGetProcedureAddress* / LdrQueryProcessModuleInformation / LdrLoadDll).
 *
 * Layout on winoracle (C:\Users\Public\ldrmod\<arch>\):
 *   ldr_modules_probe.exe, ldrmod.dll, ldrmod2.dll, ldrmod3.dll (copies),
 *   ldrmod_res.dll (copy), ldrmod_tls.dll, ldrmod_fail.dll, ldrmod_badimp.dll,
 *   ldrmod_missing.dll, bad.dll (text), sub\ldrsub.dll, sub\ldrsub2.dll,
 *   sub2\ldrsub3.dll (copies of ldrmod.dll).
 * Build: x86_64-w64-mingw32-gcc -O0 -static / i686-w64-mingw32-gcc -O0 -static.
 * "probe.exe fault N" runs fault case N alone under a vectored handler; the
 * main run spawns one child per case. Pointers are never printed raw: only
 * relations (equal, inside, delta) so the expected file is machine-neutral. */
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#ifdef _WIN64
enum { O_BASE = 0x30, O_SIZE = 0x40, O_FULL = 0x48, O_NAME = 0x58, O_FLAGS = 0x68, O_OBSLC = 0x6C, O_TLS = 0x6E,
       O_DDAG = 0x98, D_LOADCOUNT = 0x18, PEB_LDR = 0x18, LDR_LOAD = 0x10, LDR_INIT = 0x30, L_INIT = 0x20 };
#define PEB_PTR() ((uint8_t*)__readgsqword(0x60))
#define ARCH "x64"
#else
enum { O_BASE = 0x18, O_SIZE = 0x20, O_FULL = 0x24, O_NAME = 0x2C, O_FLAGS = 0x34, O_OBSLC = 0x38, O_TLS = 0x3A,
       O_DDAG = 0x50, D_LOADCOUNT = 0x0C, PEB_LDR = 0x0C, LDR_LOAD = 0x0C, LDR_INIT = 0x1C, L_INIT = 0x10 };
#define PEB_PTR() ((uint8_t*)__readfsdword(0x30))
#define ARCH "x86"
#endif
#define RD(T, p, o) (*(T*)((uint8_t*)(p) + (o)))

typedef NTSTATUS (NTAPI *GetDllHandle_t)(PWSTR, PULONG, PUNICODE_STRING, PVOID*);
typedef NTSTATUS (NTAPI *GetDllHandleEx_t)(ULONG, PWSTR, PULONG, PUNICODE_STRING, PVOID*);
typedef NTSTATUS (NTAPI *GetDllHandleByMapping_t)(PVOID, PVOID*);
typedef NTSTATUS (NTAPI *GetDllHandleByName_t)(PUNICODE_STRING, PUNICODE_STRING, PVOID*);
typedef NTSTATUS (NTAPI *GetDllFullName_t)(PVOID, PUNICODE_STRING);
typedef NTSTATUS (NTAPI *AddRefDll_t)(ULONG, PVOID);
typedef NTSTATUS (NTAPI *UnloadDll_t)(PVOID);
typedef NTSTATUS (NTAPI *FindEntryForAddress_t)(PVOID, PVOID*);
typedef VOID (NTAPI *EnumCb)(PVOID, PVOID, PBOOLEAN);
typedef NTSTATUS (NTAPI *EnumerateLoadedModules_t)(ULONG, EnumCb, PVOID);
typedef NTSTATUS (NTAPI *DisableThreadCallouts_t)(PVOID);
typedef NTSTATUS (NTAPI *GetDllDirectory_t)(PUNICODE_STRING);
typedef NTSTATUS (NTAPI *SetDllDirectory_t)(PUNICODE_STRING);
typedef NTSTATUS (NTAPI *AddDllDirectory_t)(PUNICODE_STRING, PVOID*);
typedef NTSTATUS (NTAPI *RemoveDllDirectory_t)(PVOID);
typedef NTSTATUS (NTAPI *SetDefaultDllDirectories_t)(ULONG);
typedef NTSTATUS (NTAPI *GetDllPath_t)(PCWSTR, ULONG, PWSTR*, PWSTR*);
typedef VOID (NTAPI *ReleasePath_t)(PWSTR);
typedef NTSTATUS (NTAPI *GetProcedureAddress_t)(PVOID, PANSI_STRING, ULONG, PVOID*);
typedef NTSTATUS (NTAPI *GetProcedureAddressEx_t)(PVOID, PANSI_STRING, ULONG, PVOID*, ULONG);
typedef NTSTATUS (NTAPI *GetProcedureAddressForCaller_t)(PVOID, PANSI_STRING, ULONG, PVOID*, ULONG, PVOID*);
typedef NTSTATUS (NTAPI *QueryProcessModuleInformation_t)(PVOID, ULONG, PULONG);
typedef NTSTATUS (NTAPI *LoadDll_t)(PWSTR, PULONG, PUNICODE_STRING, PVOID*);

static GetDllHandle_t pGetDllHandle;
static GetDllHandleEx_t pGetDllHandleEx;
static GetDllHandleByMapping_t pByMapping;
static GetDllHandleByName_t pByName;
static GetDllFullName_t pFullName;
static AddRefDll_t pAddRef;
static UnloadDll_t pUnload;
static FindEntryForAddress_t pFindEntry;
static EnumerateLoadedModules_t pEnum;
static DisableThreadCallouts_t pDisable;
static GetDllDirectory_t pGetDir;
static SetDllDirectory_t pSetDir;
static AddDllDirectory_t pAddDir;
static RemoveDllDirectory_t pRemoveDir;
static SetDefaultDllDirectories_t pSetDefault;
static GetDllPath_t pGetDllPath;
static ReleasePath_t pReleasePath;
static GetProcedureAddress_t pGPA;
static GetProcedureAddressEx_t pGPAEx;
static GetProcedureAddressForCaller_t pGPAFC;
static QueryProcessModuleInformation_t pQuery;
static LoadDll_t pLoad;

static HMODULE ntdll;
static WCHAR dir[MAX_PATH];  /* C:\Users\Public\ldrmod\<arch> */
static char dirA[MAX_PATH];

static void resolve(int quiet) {
    ntdll = GetModuleHandleA("ntdll.dll");
#define R(v, n) v = (void*)GetProcAddress(ntdll, n); if (!quiet) printf("export %s=%d\n", n, v != NULL)
    R(pGetDllHandle, "LdrGetDllHandle");
    R(pGetDllHandleEx, "LdrGetDllHandleEx");
    R(pByMapping, "LdrGetDllHandleByMapping");
    R(pByName, "LdrGetDllHandleByName");
    R(pFullName, "LdrGetDllFullName");
    R(pAddRef, "LdrAddRefDll");
    R(pUnload, "LdrUnloadDll");
    R(pFindEntry, "LdrFindEntryForAddress");
    R(pEnum, "LdrEnumerateLoadedModules");
    R(pDisable, "LdrDisableThreadCalloutsForDll");
    R(pGetDir, "LdrGetDllDirectory");
    R(pSetDir, "LdrSetDllDirectory");
    R(pAddDir, "LdrAddDllDirectory");
    R(pRemoveDir, "LdrRemoveDllDirectory");
    R(pSetDefault, "LdrSetDefaultDllDirectories");
    R(pGetDllPath, "LdrGetDllPath");
    R(pReleasePath, "RtlReleasePath");
    R(pGPA, "LdrGetProcedureAddress");
    R(pGPAEx, "LdrGetProcedureAddressEx");
    R(pGPAFC, "LdrGetProcedureAddressForCaller");
    R(pQuery, "LdrQueryProcessModuleInformation");
    R(pLoad, "LdrLoadDll");
#undef R
}

static void us_init(UNICODE_STRING* us, const WCHAR* s) {
    us->Buffer = (PWSTR)s;
    us->Length = (USHORT)(lstrlenW(s) * 2);
    us->MaximumLength = (USHORT)(us->Length + 2);
}
static void as_init(ANSI_STRING* as, const char* s) {
    as->Buffer = (PCHAR)s;
    as->Length = (USHORT)strlen(s);
    as->MaximumLength = (USHORT)(as->Length + 1);
}
static void path_of(WCHAR* out, const WCHAR* leaf) {
    lstrcpyW(out, dir);
    lstrcatW(out, L"\\");
    lstrcatW(out, leaf);
}

static uint8_t* ldr_data(void) { return (uint8_t*)(uintptr_t)RD(uintptr_t, PEB_PTR(), PEB_LDR); }
/* Entry whose DllBase is @base, from the PEB load-order list. */
static uint8_t* peb_entry(void* base) {
    uint8_t* head = ldr_data() + LDR_LOAD;
    for (uint8_t* l = (uint8_t*)RD(uintptr_t, head, 0); l != head; l = (uint8_t*)RD(uintptr_t, l, 0))
        if ((void*)RD(uintptr_t, l, O_BASE) == base) return l;
    return NULL;
}
static int peb_count(void) {
    uint8_t* head = ldr_data() + LDR_LOAD; int n = 0;
    for (uint8_t* l = (uint8_t*)RD(uintptr_t, head, 0); l != head; l = (uint8_t*)RD(uintptr_t, l, 0)) n++;
    return n;
}
static long load_count(void* base) {
    uint8_t* e = peb_entry(base);
    if (!e) return -999;
    uint8_t* node = (uint8_t*)RD(uintptr_t, e, O_DDAG);
    return node ? (long)RD(LONG, node, D_LOADCOUNT) : -998;
}
static unsigned obsolete_count(void* base) {
    uint8_t* e = peb_entry(base);
    return e ? RD(USHORT, e, O_OBSLC) : 0xDEAD;
}
static unsigned entry_flags(void* base) {
    uint8_t* e = peb_entry(base);
    return e ? RD(ULONG, e, O_FLAGS) : 0xDEADu;
}

/* Describe a handle relative to the known modules. */
static void* g_known[16];
static const char* g_known_name[16];
static int g_nknown;
static void know(const char* name, void* base) { g_known[g_nknown] = base; g_known_name[g_nknown++] = name; }
static const char* hname(void* h) {
    static char buf[64];
    if (h == NULL) return "NULL";
    if (h == (void*)(uintptr_t)0x1234) return "sentinel";
    for (int i = 0; i < g_nknown; i++) if (g_known[i] == h) return g_known_name[i];
    for (int i = 0; i < g_nknown; i++)
        if ((uintptr_t)h > (uintptr_t)g_known[i] && (uintptr_t)h - (uintptr_t)g_known[i] < 0x100000) {
            sprintf(buf, "%s+0x%lx", g_known_name[i], (unsigned long)((uintptr_t)h - (uintptr_t)g_known[i]));
            return buf;
        }
    return "other";
}

static char* log_take(void) {
    static char buf[2048];
    DWORD n = GetEnvironmentVariableA("LDRMOD_LOG", buf, sizeof buf);
    if (n == 0 || n >= sizeof buf) buf[0] = 0;
    SetEnvironmentVariableA("LDRMOD_LOG", "");
    return buf;
}

/* Replace machine-specific prefixes in a path string. */
static void sanitize(const WCHAR* in, char* out, int cap) {
    WCHAR win[MAX_PATH], prof[MAX_PATH];
    GetWindowsDirectoryW(win, MAX_PATH);
    GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH);
    int o = 0;
    for (int i = 0; in[i] && o < cap - 16;) {
        int lw = lstrlenW(dir), lwin = lstrlenW(win), lp = lstrlenW(prof);
        if (CompareStringOrdinal(in + i, lw, dir, lw, TRUE) == CSTR_EQUAL) { o += sprintf(out + o, "<dir>"); i += lw; continue; }
        if (CompareStringOrdinal(in + i, lwin, win, lwin, TRUE) == CSTR_EQUAL) { o += sprintf(out + o, "<win>"); i += lwin; continue; }
        if (lp && CompareStringOrdinal(in + i, lp, prof, lp, TRUE) == CSTR_EQUAL) { o += sprintf(out + o, "<profile>"); i += lp; continue; }
        out[o++] = in[i] < 0x80 ? (char)in[i] : '?';
        i++;
    }
    out[o] = 0;
}
static void sanitize_n(const WCHAR* in, int n, char* out, int cap) {
    WCHAR tmp[1024]; if (n > 1023) n = 1023;
    memcpy(tmp, in, n * 2); tmp[n] = 0; sanitize(tmp, out, cap);
}

static long heap_offset(void* p);
static void* g_hmod;
/* ---- fault cases (one per child process) --------------------------------- */
static int g_case;
static LONG CALLBACK veh(EXCEPTION_POINTERS* e) {
    printf("fault %d code=0x%08lx\n", g_case, (unsigned long)e->ExceptionRecord->ExceptionCode);
    fflush(stdout);
    ExitProcess(0);
    return EXCEPTION_CONTINUE_SEARCH;
}
static VOID NTAPI count_cb(PVOID e, PVOID ctx, PBOOLEAN stop) { (void)e; (void)stop; (*(int*)ctx)++; }
static void run_fault_case(int id) {
    UNICODE_STRING us; ANSI_STRING as; PVOID h = (PVOID)0x1234, p = (PVOID)0x1234; NTSTATUS st = 0x7777;
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    WCHAR path[MAX_PATH]; path_of(path, L"ldrmod.dll");
    HMODULE mod = LoadLibraryW(path);
    us_init(&us, L"kernel32.dll"); as_init(&as, "ProbeFunc");
    PWSTR dp = (PWSTR)0x1234, sp = (PWSTR)0x1234; ULONG ret = 0x1234; static uint8_t buf[0x10000];
    int count = 0;
    know("exe", GetModuleHandleA(NULL)); know("ntdll", GetModuleHandleA("ntdll.dll")); know("kernel32", k32); know("ldrmod", mod);
    g_hmod = mod;
    g_case = id;
    AddVectoredExceptionHandler(1, veh);
    switch (id) {
    case 0: st = pGetDllHandle(NULL, NULL, NULL, &h); break;
    case 1: st = pGetDllHandle(NULL, NULL, &us, NULL); break;
    case 2: us_init(&us, L"ldrmod_notloaded.dll"); st = pGetDllHandle(NULL, NULL, &us, NULL); break;
    case 3: st = pGetDllHandleEx(0, NULL, NULL, &us, NULL); break;
    case 4: st = pByMapping(mod, NULL); break;
    case 5: us_init(&us, L"ldrmod.dll"); st = pByName(&us, NULL, NULL); break;
    case 6: st = pFullName(k32, NULL); break;
    case 7: st = pFindEntry(mod, NULL); break;
    case 8: st = pEnum(0, NULL, NULL); break;
    case 9: st = pGetDir(NULL); break;
    case 10: st = pSetDir(NULL); break;
    case 11: st = pAddDir(NULL, &p); break;
    case 12: us_init(&us, dir); st = pAddDir(&us, NULL); break;
    case 13: st = pRemoveDir((PVOID)(uintptr_t)0x12345678); break;
    case 14: st = pGetDllPath(L"x.dll", 0, NULL, &sp); break;
    case 15: st = pGetDllPath(L"x.dll", 0, &dp, NULL); break;
    case 16: st = pGetDllPath(NULL, 0, &dp, &sp); break;
    case 17: st = pGPA(mod, &as, 0, NULL); break;
    case 18: st = pGPA(NULL, &as, 0, &p); break;
    case 19: st = pGPA((PVOID)(uintptr_t)0x10000, &as, 0, &p); break;
    case 20: st = pGPAEx(mod, &as, 0, NULL, 0); break;
    case 21: st = pGPAFC(mod, &as, 0, &p, 0, NULL); break;
    case 22: st = pQuery(NULL, 0x10000, &ret); break;
    case 23: st = pQuery(buf, sizeof buf, NULL); break;
    case 24: st = pLoad(NULL, NULL, NULL, &h); break;
    case 25: us_init(&us, L"kernel32.dll"); st = pLoad(NULL, NULL, &us, NULL); break;
    case 26: st = pAddRef(0, (PVOID)(uintptr_t)0x10000); break;
    case 27: st = pUnload((PVOID)(uintptr_t)0x10000); break;
    case 28: st = pDisable((PVOID)(uintptr_t)0x10000); break;
    case 29: { WCHAR b[MAX_PATH]; us.Buffer = b; us.Length = 0; us.MaximumLength = sizeof b; st = pFullName((PVOID)(uintptr_t)0x10000, &us); } break;
    case 30: us.Buffer = NULL; us.Length = 4; us.MaximumLength = 4; st = pGetDllHandle(NULL, NULL, &us, &h); break;
    case 31: as.Buffer = NULL; as.Length = 4; as.MaximumLength = 4; st = pGPA(mod, &as, 0, &p); break;
    case 32: st = pByMapping(NULL, &h); break;
    case 33: { WCHAR b[MAX_PATH]; us.Buffer = b; us.Length = 0; us.MaximumLength = sizeof b; st = pFullName(NULL, &us);
               if (st == 0) { char s[600]; sanitize_n(b, us.Length / 2, s, sizeof s); printf("fault %d fullname=%s\n", id, s); } } break;
    case 34: st = pUnload(NULL); break;
    case 35: st = pAddRef(0, NULL); break;
    case 36: st = pDisable(NULL); break;
    case 37: st = pFindEntry(NULL, &p); break;
    case 38: st = pByName(NULL, NULL, &h); break;
    case 39: st = pEnum(0, count_cb, NULL); break;  /* NULL context passed through */
    case 40: st = pEnum(1, count_cb, &count); break;
    case 41: st = pGPAEx(NULL, &as, 0, &p, 0); break;
    case 42: st = pGPA(k32, NULL, 0, &p); break;                         /* ordinal 0 */
    case 43: st = pGPAFC(mod, &as, 0, &p, 0, (PVOID*)(uintptr_t)0x10); break;
    case 44: st = pGetDllHandleEx(0, NULL, NULL, NULL, &h); break;
    case 45: st = pByName(NULL, NULL, NULL); break;
    case 46: { UNICODE_STRING d; d.Buffer = NULL; d.Length = 8; d.MaximumLength = 8; st = pSetDir(&d); } break;
    case 47: { UNICODE_STRING d; d.Buffer = NULL; d.Length = 0; d.MaximumLength = 0; st = pGetDir(&d); printf("fault %d len=%u max=%u\n", id, d.Length, d.MaximumLength); } break;
    case 48: st = pQuery(NULL, 0, &ret); printf("fault %d ret=%lu\n", id, (unsigned long)ret); break;
    case 49: st = pUnload((uint8_t*)mod + 0x1000); break;
    case 50: st = pGetDllPath(L"x.dll", 0x80000000u, &dp, &sp); break;
    case 51: us_init(&us, dir); st = pAddDir(&us, &p); pRemoveDir(p); st = pRemoveDir(p); break;
    case 52: us_init(&us, dir); st = pAddDir(&us, &p); st = RemoveDllDirectory(p); printf("fault %d first ok=%ld\n", id, (long)st); SetLastError(0); st = RemoveDllDirectory(p); printf("fault %d second ok=%ld err=%lu\n", id, (long)st, GetLastError()); break;
    case 53: { PWSTR d2 = (PWSTR)0x1234; st = pGetDllPath(L"x.dll", LOAD_LIBRARY_SEARCH_USER_DIRS, &d2, &sp);
               printf("fault %d userdirs_empty status=0x%08lx dp=%s sp=%s\n", id, (unsigned long)st, d2 == NULL ? "NULL" : d2 == (PWSTR)0x1234 ? "sentinel" : "set", sp == NULL ? "NULL" : "set");
               if (st == 0 && d2) printf("fault %d heap_off=%ld\n", id, heap_offset(d2)); } break;
    case 55: st = pRemoveDir(NULL); break;
    case 56: st = pByMapping((PVOID)(uintptr_t)0x10000, &h); break;
    case 57: { /* LdrQueryProcessModuleInformation partial fills */
        static uint8_t q[0x20000]; ULONG need = 0; pQuery(q, 0, &need);
        size_t hdr = sizeof(void*), esz = sizeof(void*) * 3 + 272;
        ULONG sizes[] = {(ULONG)hdr, (ULONG)(hdr + esz - 1), (ULONG)(hdr + esz), (ULONG)(hdr + 2 * esz), need - 1};
        for (int i = 0; i < 5; i++) {
            memset(q, 0xCC, sizeof q); ret = 0x1234; st = pQuery(q, sizes[i], &ret);
            int filled = 0; for (int k = 0; k < 64; k++) if (RD(ULONG, q, hdr + k * esz + 3 * sizeof(void*)) != 0xCCCCCCCCu) filled = k + 1;
            printf("fault %d size=hdr+%ld status=0x%08lx ret_ok=%d count=0x%lx filled=%d\n", id, (long)sizes[i] - (long)hdr, (unsigned long)st, ret == need, (unsigned long)RD(ULONG, q, 0), filled);
        }
        st = 0; } break;
    case 58: { HMODULE lm = LoadLibraryW(path);
        for (int bit = 0; bit < 32; bit++) {
            ULONG f = 1u << bit; PWSTR d2 = (PWSTR)0x1234, s2 = (PWSTR)0x1234;
            if (f == LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR) continue;
            st = pGetDllPath(L"x.dll", f, &d2, &s2);
            long off = (st == 0 && d2 && d2 != (PWSTR)0x1234) ? heap_offset(d2) : -2;
            char sx[1024] = ""; if (off >= 0) sanitize(d2, sx, sizeof sx);
            printf("fault %d bit=0x%lx status=0x%08lx heap_off=%ld sp=%s path=%.80s\n", id, (unsigned long)f, (unsigned long)st, off, s2 == NULL ? "NULL" : s2 == (PWSTR)0x1234 ? "sentinel" : "set", sx);
        }
        (void)lm; st = 0; } break;
    case 59: { ULONG fl[] = {5, 6, 7, 0x10, 0x20, 0x40}; us_init(&us, L"ldrmod.dll");
        for (int i = 0; i < 6; i++) { h = (PVOID)0x1234; st = pGetDllHandleEx(fl[i], NULL, NULL, &us, &h);
            printf("fault %d exflags=0x%lx status=0x%08lx h=%s lc=%ld\n", id, (unsigned long)fl[i], (unsigned long)st, hname(h), load_count(mod)); }
        st = 0; } break;
    case 60: { const WCHAR* names[] = {L"ldrmod.dll..", L"ldrmod.dll ", L"ldrmod.DlL", L" ldrmod.dll", L"LdrMod"};
        for (int i = 0; i < 5; i++) { us_init(&us, names[i]); h = (PVOID)0x1234; st = pGetDllHandle(NULL, NULL, &us, &h);
            printf("fault %d name%d status=0x%08lx h=%s\n", id, i, (unsigned long)st, hname(h)); }
        st = 0; } break;
    case 61: { WCHAR other[MAX_PATH]; lstrcpyW(other, dir); 
        #ifdef _WIN64
        lstrcpyW(other + lstrlenW(other) - 3, L"x86\\ldrmod.dll");
        #else
        lstrcpyW(other + lstrlenW(other) - 3, L"x64\\ldrmod.dll");
        #endif
        us_init(&us, other); h = (PVOID)0x1234; st = pLoad(NULL, NULL, &us, &h);
        printf("fault %d wrong_arch status=0x%08lx h=%s\n", id, (unsigned long)st, hname(h));
        WCHAR mz[MAX_PATH]; path_of(mz, L"badmz.dll"); us_init(&us, mz); h = (PVOID)0x1234; st = pLoad(NULL, NULL, &us, &h);
        printf("fault %d bad_mz status=0x%08lx h=%s\n", id, (unsigned long)st, hname(h));
        st = 0; } break;
    case 62: { us_init(&us, L"kernel32.dll"); h = (PVOID)0x1234; st = pLoad(L"C:\\NoSuchDir", NULL, &us, &h);
        printf("fault %d k32_badpath status=0x%08lx h=%s\n", id, (unsigned long)st, hname(h));
        us_init(&us, L"version.dll"); h = (PVOID)0x1234; st = pLoad(L"C:\\NoSuchDir", NULL, &us, &h);
        printf("fault %d version_badpath status=0x%08lx h=%s\n", id, (unsigned long)st, hname(h));
        us_init(&us, L"ldrmod.dll"); h = (PVOID)0x1234; st = pLoad(L"C:\\NoSuchDir", NULL, &us, &h);
        printf("fault %d loaded_badpath status=0x%08lx h=%s\n", id, (unsigned long)st, hname(h));
        st = 0; } break;
    case 54: { PWSTR d2 = (PWSTR)0x1234; st = pGetDllPath(L"x.dll", 1, &d2, &sp); if (st == 0 && d2) printf("fault %d flag1 heap_off=%ld\n", id, heap_offset(d2)); } break;
    default: printf("fault %d unknown\n", id); return;
    }
    printf("fault %d status=0x%08lx h=%s p=%s count=%d\n", id, (unsigned long)st, hname(h), hname(p), count);
}
static void run_fault_children(const char* exe) {
    for (int id = 0; id <= 62; id++) {
        char cmd[MAX_PATH + 32]; STARTUPINFOA si; PROCESS_INFORMATION pi;
        sprintf(cmd, "\"%s\" fault %d", exe, id);
        memset(&si, 0, sizeof si); si.cb = sizeof si;
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) { printf("fault %d spawn failed\n", id); continue; }
        WaitForSingleObject(pi.hProcess, 20000);
        DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
        if (code != 0) printf("fault %d exit=0x%08lx\n", id, (unsigned long)code);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    }
}

/* ---- main matrix ---------------------------------------------------------- */
static void gdh(const char* label, const WCHAR* name) {
    UNICODE_STRING us; PVOID h = (PVOID)0x1234; us_init(&us, name);
    long before = load_count(g_hmod);
    NTSTATUS st = pGetDllHandle(NULL, NULL, &us, &h);
    printf("GetDllHandle %s status=0x%08lx h=%s ldrmod_lc_delta=%ld\n", label, (unsigned long)st, hname(h), load_count(g_hmod) - before);
}

static int g_cb_calls, g_cb_stop_at, g_cb_initial_stop_nonzero, g_cb_order_ok;
static uint8_t* g_cb_walk;
static void* g_cb_ctx_seen;
static VOID NTAPI enum_cb(PVOID entry, PVOID ctx, PBOOLEAN stop) {
    g_cb_ctx_seen = ctx;
    if (*stop) g_cb_initial_stop_nonzero++;
    if ((uint8_t*)entry != g_cb_walk) g_cb_order_ok = 0;
    g_cb_walk = (uint8_t*)RD(uintptr_t, g_cb_walk, 0);
    g_cb_calls++;
    if (g_cb_stop_at && g_cb_calls == g_cb_stop_at) *stop = TRUE;
}

static DWORD WINAPI nop_thread(LPVOID p) { (void)p; return 0; }
static void spawn_thread(void) {
    HANDLE t = CreateThread(NULL, 0, nop_thread, NULL, 0, NULL);
    WaitForSingleObject(t, INFINITE); CloseHandle(t);
}

/* Offset of p inside the process-heap busy block containing it, or -1. */
static long heap_offset(void* p) {
    PROCESS_HEAP_ENTRY e; e.lpData = NULL; long r = -1;
    HeapLock(GetProcessHeap());
    while (HeapWalk(GetProcessHeap(), &e)) {
        if ((e.wFlags & PROCESS_HEAP_ENTRY_BUSY) && (uint8_t*)p >= (uint8_t*)e.lpData && (uint8_t*)p < (uint8_t*)e.lpData + e.cbData) {
            r = (long)((uint8_t*)p - (uint8_t*)e.lpData); break;
        }
    }
    HeapUnlock(GetProcessHeap());
    return r;
}
static void print_path(const char* label, NTSTATUS st, PWSTR dp, PWSTR sp) {
    char s[4096];
    printf("GetDllPath %s status=0x%08lx", label, (unsigned long)st);
    if (st == 0 && dp && dp != (PWSTR)0x1234) {
        sanitize(dp, s, sizeof s);
        /* A string Windows returns outside any heap block is an empty result
           whose bytes are stale memory: record only that. */
        long off = heap_offset(dp);
        if (off < 0) printf(" heap_off=-1 path=<unowned>");
        else printf(" heap_off=%ld len=%d path=%s", off, lstrlenW(dp), s);
    } else {
        printf(" dp=%s", dp == NULL ? "NULL" : dp == (PWSTR)0x1234 ? "sentinel" : "set");
    }
    if (sp == NULL) printf(" sp=NULL");
    else if (sp == (PWSTR)0x1234) printf(" sp=sentinel");
    else { sanitize(sp, s, sizeof s); printf(" sp=%s", s); }
    printf("\n");
}
static void dllpath(const char* label, const WCHAR* name, ULONG flags) {
    PWSTR dp = (PWSTR)0x1234, sp = (PWSTR)0x1234;
    NTSTATUS st = pGetDllPath(name, flags, &dp, &sp);
    print_path(label, st, dp, sp);
    if (st == 0 && pReleasePath) {
        pReleasePath(dp);
        if (sp && sp != (PWSTR)0x1234) pReleasePath(sp);
    }
}

static void gpa_case(const char* label, void* mod, const char* name, int name_len, ULONG ord) {
    ANSI_STRING as; PVOID p = (PVOID)0x1234;
    if (name) { as_init(&as, name); if (name_len >= 0) as.Length = (USHORT)name_len; }
    NTSTATUS st = pGPA(mod, name ? &as : NULL, ord, &p);
    printf("GPA %s status=0x%08lx p=%s\n", label, (unsigned long)st, hname(p));
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    GetModuleFileNameW(NULL, dir, MAX_PATH);
    *wcsrchr(dir, L'\\') = 0;
    WideCharToMultiByte(CP_ACP, 0, dir, -1, dirA, MAX_PATH, NULL, NULL);
    if (argc >= 3 && strcmp(argv[1], "fault") == 0) {
        resolve(1);
        run_fault_case(atoi(argv[2]));
        return 0;
    }
    printf("arch=%s\n", ARCH);
    resolve(0);

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    HMODULE exe = GetModuleHandleA(NULL);
    know("exe", exe); know("ntdll", ntdll); know("kernel32", k32); know("kernelbase", kb);

    WCHAR p_mod[MAX_PATH], p_mod2[MAX_PATH], p_mod3[MAX_PATH], p_res[MAX_PATH], p_tls[MAX_PATH], p_sub[MAX_PATH];
    path_of(p_mod, L"ldrmod.dll"); path_of(p_mod2, L"ldrmod2.dll"); path_of(p_mod3, L"ldrmod3.dll");
    path_of(p_res, L"ldrmod_res.dll"); path_of(p_tls, L"ldrmod_tls.dll"); path_of(p_sub, L"sub");
    SetEnvironmentVariableA("LDRMOD_LOG", "");
    HMODULE mod = LoadLibraryW(p_mod);
    g_hmod = mod; know("ldrmod", mod);
    printf("load ldrmod ok=%d log=%s lc=%ld obsolete=%u\n", mod != NULL, log_take(), load_count(mod), obsolete_count(mod));
    printf("static lc kernel32=%ld ntdll=%ld exe=%ld\n", load_count(k32), load_count(ntdll), load_count(exe));

    /* --- LdrGetDllHandle name forms --- */
    WCHAR k32path[MAX_PATH]; GetModuleFileNameW(k32, k32path, MAX_PATH);
    WCHAR k32lower[MAX_PATH]; lstrcpyW(k32lower, k32path); CharLowerW(k32lower);
    WCHAR wrongdir[MAX_PATH]; lstrcpyW(wrongdir, L"C:\\NoSuchDir\\ldrmod.dll");
    WCHAR modslash[MAX_PATH]; lstrcpyW(modslash, p_mod); for (WCHAR* c = modslash; *c; c++) if (*c == L'\\') *c = L'/';
    WCHAR moddot[MAX_PATH]; path_of(moddot, L".\\ldrmod.dll");
    WCHAR exename[MAX_PATH]; GetModuleFileNameW(NULL, exename, MAX_PATH);
    const WCHAR* exebase = wcsrchr(exename, L'\\') + 1;
    WCHAR exenoext[MAX_PATH]; lstrcpyW(exenoext, exebase); *wcsrchr(exenoext, L'.') = 0;
    gdh("base", L"ldrmod.dll");
    gdh("noext", L"ldrmod");
    gdh("upper", L"LDRMOD.DLL");
    gdh("fullpath", p_mod);
    gdh("fullpath_slash", modslash);
    gdh("fullpath_dotdir", moddot);
    gdh("wrongdir", wrongdir);
    gdh("trailing_dot", L"ldrmod.dll.");
    gdh("noext_dot", L"ldrmod.");
    gdh("wrong_ext", L"ldrmod.exe");
    gdh("relative_sub", L"sub\\ldrmod.dll");
    gdh("relative_dot", L".\\ldrmod.dll");
    gdh("k32", L"kernel32");
    gdh("k32_dll", L"kernel32.dll");
    gdh("k32_upper", L"KERNEL32.DLL");
    gdh("k32_path", k32path);
    gdh("k32_path_lower", k32lower);
    gdh("k32_system32", L"C:\\Windows\\System32\\kernel32.dll");
    gdh("k32_syswow64", L"C:\\Windows\\SysWOW64\\kernel32.dll");
    gdh("ntdll", L"ntdll");
    gdh("apiset", L"api-ms-win-core-synch-l1-2-0.dll");
    gdh("apiset_noext", L"api-ms-win-core-synch-l1-2-0");
    gdh("apiset_missing", L"api-ms-win-core-nosuch-l1-1-0.dll");
    gdh("exe_base", exebase);
    gdh("exe_noext", exenoext);
    gdh("notloaded", L"ldrmod_notloaded.dll");
    gdh("notloaded_noext", L"ldrmod_notloaded");
    gdh("notloaded_path", L"C:\\NoSuchDir\\ldrmod_notloaded.dll");
    gdh("empty", L"");
    gdh("space", L" ");
    gdh("dot", L".");
    {   /* counted string: Length shorter than the NUL-terminated text */
        UNICODE_STRING us; PVOID h = (PVOID)0x1234; us_init(&us, L"ldrmod.dllXYZ"); us.Length = 10 * 2;
        NTSTATUS st = pGetDllHandle(NULL, NULL, &us, &h);
        printf("GetDllHandle counted status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        us_init(&us, L"kernel32.dll"); us.Length = 3;
        h = (PVOID)0x1234; st = pGetDllHandle(NULL, NULL, &us, &h);
        printf("GetDllHandle odd_length status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        us_init(&us, L"kernel32.dll"); us.MaximumLength = 0;
        h = (PVOID)0x1234; st = pGetDllHandle(NULL, NULL, &us, &h);
        printf("GetDllHandle max_zero status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        ULONG chars = 0x2;
        us_init(&us, L"kernel32.dll"); h = (PVOID)0x1234;
        st = pGetDllHandle(NULL, &chars, &us, &h);
        printf("GetDllHandle chars2 status=0x%08lx h=%s chars=0x%lx\n", (unsigned long)st, hname(h), (unsigned long)chars);
        chars = 0xFFFFFFFF; h = (PVOID)0x1234;
        st = pGetDllHandle(NULL, &chars, &us, &h);
        printf("GetDllHandle charsff status=0x%08lx h=%s chars=0x%lx\n", (unsigned long)st, hname(h), (unsigned long)chars);
        h = (PVOID)0x1234; st = pGetDllHandle(L"C:\\NoSuchDir", NULL, &us, &h);
        printf("GetDllHandle dllpath status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        h = (PVOID)0x1234; st = pGetDllHandle((PWSTR)(uintptr_t)0x801, NULL, &us, &h);
        printf("GetDllHandle dllpath_flags status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        us_init(&us, L"ldrmod.dll"); h = (PVOID)0x1234; st = pGetDllHandle(L"C:\\NoSuchDir", NULL, &us, &h);
        printf("GetDllHandle dllpath_mod status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
    }

    /* --- LdrGetDllHandleEx flags and refcount --- */
    {
        ULONG flagset[] = {0, 1, 2, 3, 4, 8, 0x80000000u};
        for (unsigned i = 0; i < sizeof flagset / sizeof flagset[0]; i++) {
            UNICODE_STRING us; PVOID h = (PVOID)0x1234;
            void* target = flagset[i] & 2 ? NULL : mod;
            if (flagset[i] == 2) { HMODULE m2 = LoadLibraryW(p_mod2); know("ldrmod2", m2); target = m2; us_init(&us, L"ldrmod2.dll"); }
            else us_init(&us, L"ldrmod.dll");
            long before = target ? load_count(target) : 0;
            NTSTATUS st = pGetDllHandleEx(flagset[i], NULL, NULL, &us, &h);
            printf("GetDllHandleEx flags=0x%lx status=0x%08lx h=%s lc_before=%ld lc_after=%ld\n", (unsigned long)flagset[i],
                   (unsigned long)st, hname(h), before, target ? load_count(target) : 0);
            if (flagset[i] == 0 && st == 0) pUnload(mod);
        }
        UNICODE_STRING us; PVOID h = (PVOID)0x1234; us_init(&us, L"ldrmod_notloaded.dll");
        NTSTATUS st = pGetDllHandleEx(0, NULL, NULL, &us, &h);
        printf("GetDllHandleEx notloaded status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        h = (PVOID)0x1234; st = pGetDllHandleEx(0x10, NULL, NULL, &us, &h);
        printf("GetDllHandleEx notloaded_badflag status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        h = (PVOID)0x1234; st = pGetDllHandleEx(3, NULL, NULL, &us, &h);
        printf("GetDllHandleEx notloaded_flags3 status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        /* pinned module behaviour */
        HMODULE m2 = GetModuleHandleW(L"ldrmod2.dll");
        printf("pinned ldrmod2 lc=%ld flags=0x%lx\n", load_count(m2), (unsigned long)entry_flags(m2));
        st = pUnload(m2);
        printf("pinned unload status=0x%08lx still=%d lc=%ld log=%s\n", (unsigned long)st, GetModuleHandleW(L"ldrmod2.dll") != NULL, load_count(m2), log_take());
        st = pAddRef(0, m2);
        printf("pinned addref status=0x%08lx lc=%ld\n", (unsigned long)st, load_count(m2));
        st = pGetDllHandleEx(0, NULL, NULL, (us_init(&us, L"ldrmod2.dll"), &us), &h);
        printf("pinned getex0 status=0x%08lx lc=%ld\n", (unsigned long)st, load_count(m2));
        st = pGetDllHandleEx(2, NULL, NULL, &us, &h);
        printf("pinned getex_pin_again status=0x%08lx lc=%ld\n", (unsigned long)st, load_count(m2));
        st = pUnload(k32);
        printf("static unload kernel32 status=0x%08lx lc=%ld\n", (unsigned long)st, load_count(k32));
        st = pAddRef(0, k32);
        printf("static addref kernel32 status=0x%08lx lc=%ld\n", (unsigned long)st, load_count(k32));
    }

    /* --- LdrGetDllHandleByMapping --- */
    {
        PVOID h = (PVOID)0x1234; long before = load_count(mod);
        NTSTATUS st = pByMapping(mod, &h);
        printf("ByMapping base status=0x%08lx h=%s lc_delta=%ld\n", (unsigned long)st, hname(h), load_count(mod) - before);
        h = (PVOID)0x1234; st = pByMapping((uint8_t*)mod + 0x1000, &h);
        printf("ByMapping inside status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        void* heap = HeapAlloc(GetProcessHeap(), 0, 64);
        h = (PVOID)0x1234; st = pByMapping(heap, &h);
        printf("ByMapping heap status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        h = (PVOID)0x1234; st = pByMapping(k32, &h);
        printf("ByMapping k32 status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        h = (PVOID)0x1234; st = pByMapping(exe, &h);
        printf("ByMapping exe status=0x%08lx h=%s\n", (unsigned long)st, hname(h));
        HMODULE res = LoadLibraryExW(p_res, NULL, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
        void* resbase = (void*)((uintptr_t)res & ~(uintptr_t)3); know("ldrmod_res_image", resbase);
        h = (PVOID)0x1234; st = pByMapping(resbase, &h);
        printf("ByMapping image_resource tag=%d status=0x%08lx h=%s\n", (int)((uintptr_t)res & 3), (unsigned long)st, hname(h));
        { PVOID p = (PVOID)0x1234; ANSI_STRING as; as_init(&as, "ProbeFunc");
          st = pGPA(res, &as, 0, &p); printf("GPA image_resource_tagged status=0x%08lx p=%s\n", (unsigned long)st, hname(p));
          p = (PVOID)0x1234; st = pGPA(resbase, &as, 0, &p); printf("GPA image_resource_base status=0x%08lx p=%s\n", (unsigned long)st, hname(p));
          UNICODE_STRING us; us_init(&us, L"ldrmod_res.dll"); h = (PVOID)0x1234;
          st = pGetDllHandle(NULL, NULL, &us, &h); printf("GetDllHandle image_resource status=0x%08lx h=%s\n", (unsigned long)st, hname(h)); }
        FreeLibrary(res);
    }

    /* --- LdrGetDllHandleByName --- */
    {
        UNICODE_STRING b, f; PVOID h; NTSTATUS st; long before;
#define BN(label, bp, fp) h = (PVOID)0x1234; before = load_count(mod); st = pByName(bp, fp, &h); \
        printf("ByName %s status=0x%08lx h=%s lc_delta=%ld\n", label, (unsigned long)st, hname(h), load_count(mod) - before)
        us_init(&b, L"ldrmod.dll"); BN("base", &b, NULL);
        us_init(&b, L"LDRMOD.DLL"); BN("base_upper", &b, NULL);
        us_init(&b, L"ldrmod"); BN("base_noext", &b, NULL);
        us_init(&b, p_mod); BN("base_is_fullpath", &b, NULL);
        us_init(&f, p_mod); BN("full", NULL, &f);
        WCHAR up[MAX_PATH]; lstrcpyW(up, p_mod); CharUpperW(up); us_init(&f, up); BN("full_upper", NULL, &f);
        us_init(&f, L"ldrmod.dll"); BN("full_is_base", NULL, &f);
        us_init(&f, wrongdir); BN("full_wrongdir", NULL, &f);
        us_init(&b, L"ldrmod.dll"); us_init(&f, p_mod); BN("both", &b, &f);
        us_init(&b, L"ldrmod.dll"); us_init(&f, wrongdir); BN("both_mismatch_full", &b, &f);
        us_init(&b, L"kernel32.dll"); us_init(&f, p_mod); BN("both_mismatch_base", &b, &f);
        us_init(&b, L"kernel32.dll"); BN("k32", &b, NULL);
        us_init(&b, L"kernel32"); BN("k32_noext", &b, NULL);
        us_init(&b, L"api-ms-win-core-synch-l1-2-0.dll"); BN("apiset", &b, NULL);
        us_init(&b, L"ldrmod_notloaded.dll"); BN("notloaded", &b, NULL);
        us_init(&b, L""); BN("empty", &b, NULL);
#undef BN
    }

    /* --- LdrGetDllFullName --- */
    {
        WCHAR b[MAX_PATH]; UNICODE_STRING us; NTSTATUS st; char s[600];
        memset(b, 0xCC, sizeof b); us.Buffer = b; us.Length = 0x77; us.MaximumLength = sizeof b;
        st = pFullName(mod, &us); sanitize_n(b, us.Length / 2, s, sizeof s);
        printf("FullName mod status=0x%08lx len=%u max=%u nul=%d name=%s\n", (unsigned long)st, us.Length, us.MaximumLength, b[us.Length / 2] == 0, s);
        USHORT full = us.Length;
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = full;
        st = pFullName(mod, &us);
        printf("FullName exact_no_nul status=0x%08lx len=%u max=%u first=0x%x at_len=0x%x\n", (unsigned long)st, us.Length, us.MaximumLength, b[0], b[full / 2]);
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = full + 2;
        st = pFullName(mod, &us);
        printf("FullName exact_nul status=0x%08lx len=%u max=%u nul=%d\n", (unsigned long)st, us.Length, us.MaximumLength, b[full / 2] == 0);
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = 10;
        st = pFullName(mod, &us);
        printf("FullName small status=0x%08lx len=%u max=%u first=0x%x\n", (unsigned long)st, us.Length, us.MaximumLength, b[0]);
        us.Buffer = NULL; us.Length = 0x77; us.MaximumLength = 0;
        st = pFullName(mod, &us);
        printf("FullName nullbuf status=0x%08lx len=%u max=%u\n", (unsigned long)st, us.Length, us.MaximumLength);
        us.Buffer = b; us.Length = 0; us.MaximumLength = sizeof b; memset(b, 0xCC, sizeof b);
        st = pFullName((uint8_t*)mod + 0x1000, &us);
        printf("FullName inside status=0x%08lx len=%u\n", (unsigned long)st, us.Length);
        us.Length = 0; us.MaximumLength = sizeof b;
        st = pFullName(k32, &us); sanitize_n(b, us.Length / 2, s, sizeof s);
        printf("FullName k32 status=0x%08lx name=%s\n", (unsigned long)st, s);
        us.Length = 0; us.MaximumLength = sizeof b;
        st = pFullName(ntdll, &us); sanitize_n(b, us.Length / 2, s, sizeof s);
        printf("FullName ntdll status=0x%08lx name=%s\n", (unsigned long)st, s);
        us.Length = 0; us.MaximumLength = sizeof b;
        st = pFullName(exe, &us); sanitize_n(b, us.Length / 2, s, sizeof s);
        printf("FullName exe status=0x%08lx name=%s\n", (unsigned long)st, s);
        void* heap = HeapAlloc(GetProcessHeap(), 0, 64);
        us.Length = 0x77; us.MaximumLength = sizeof b;
        st = pFullName(heap, &us);
        printf("FullName heap status=0x%08lx len=%u\n", (unsigned long)st, us.Length);
    }

    /* --- LdrAddRefDll / LdrUnloadDll --- */
    {
        HMODULE m3 = LoadLibraryW(p_mod3); know("ldrmod3", m3); log_take();
        long lc = load_count(m3);
        NTSTATUS st = pAddRef(0, m3);
        printf("AddRef 0 status=0x%08lx lc %ld->%ld\n", (unsigned long)st, lc, load_count(m3));
        lc = load_count(m3); st = pAddRef(2, m3);
        printf("AddRef 2 status=0x%08lx lc %ld->%ld\n", (unsigned long)st, lc, load_count(m3));
        lc = load_count(m3); st = pAddRef(0x80000000u, m3);
        printf("AddRef 80000000 status=0x%08lx lc %ld->%ld\n", (unsigned long)st, lc, load_count(m3));
        lc = load_count(m3); st = pAddRef(0, (uint8_t*)m3 + 0x1000);
        printf("AddRef inside status=0x%08lx lc %ld->%ld\n", (unsigned long)st, lc, load_count(m3));
        void* heap = HeapAlloc(GetProcessHeap(), 0, 64);
        st = pAddRef(0, heap); printf("AddRef heap status=0x%08lx\n", (unsigned long)st);
        st = pAddRef(2, heap); printf("AddRef heap_badflag status=0x%08lx\n", (unsigned long)st);
        st = pUnload(heap); printf("Unload heap status=0x%08lx\n", (unsigned long)st);
        lc = load_count(m3); st = pUnload((uint8_t*)m3 + 0x1000);
        printf("Unload inside status=0x%08lx lc %ld->%ld\n", (unsigned long)st, lc, load_count(m3));
        lc = load_count(m3); st = pUnload(m3);
        printf("Unload 1 status=0x%08lx lc %ld->%ld log=%s\n", (unsigned long)st, lc, load_count(m3), log_take());
        lc = load_count(m3); st = pUnload(m3);
        printf("Unload 2 status=0x%08lx lc %ld->%ld still=%d log=%s\n", (unsigned long)st, lc, load_count(m3), GetModuleHandleW(L"ldrmod3.dll") != NULL, log_take());
        st = pUnload(m3);
        printf("Unload after_free status=0x%08lx\n", (unsigned long)st);
        st = pAddRef(0, m3);
        printf("AddRef after_free status=0x%08lx\n", (unsigned long)st);
        /* pin via AddRef */
        m3 = LoadLibraryW(p_mod3); g_known[g_nknown - 1] = m3; log_take();
        lc = load_count(m3); st = pAddRef(1, m3);
        printf("AddRef pin status=0x%08lx lc %ld->%ld obsolete=%u\n", (unsigned long)st, lc, load_count(m3), obsolete_count(m3));
        st = pUnload(m3); printf("Unload pinned1 status=0x%08lx lc=%ld\n", (unsigned long)st, load_count(m3));
        st = pUnload(m3); printf("Unload pinned2 status=0x%08lx lc=%ld still=%d log=%s\n", (unsigned long)st, load_count(m3), GetModuleHandleW(L"ldrmod3.dll") != NULL, log_take());
        st = pAddRef(3, m3); printf("AddRef pin_flags3 status=0x%08lx lc=%ld\n", (unsigned long)st, load_count(m3));
        /* LdrLoadDll refcount on a loaded module */
        UNICODE_STRING us; PVOID h = (PVOID)0x1234; us_init(&us, L"ldrmod.dll");
        lc = load_count(mod); st = pLoad(NULL, NULL, &us, &h);
        printf("LoadDll loaded status=0x%08lx h=%s lc %ld->%ld\n", (unsigned long)st, hname(h), lc, load_count(mod));
        pUnload(mod);
        printf("FreeLibrary ldrmod lc=%ld obsolete=%u\n", load_count(mod), obsolete_count(mod));
    }

    /* --- LdrFindEntryForAddress --- */
    {
        PVOID e = (PVOID)0x1234; NTSTATUS st;
        uint8_t* pe = peb_entry(mod); ULONG size = RD(ULONG, pe, O_SIZE);
        st = pFindEntry(mod, &e); printf("FindEntry base status=0x%08lx is_peb_entry=%d\n", (unsigned long)st, e == pe);
        e = (PVOID)0x1234; st = pFindEntry((uint8_t*)mod + 0x1000, &e); printf("FindEntry inside status=0x%08lx is_peb_entry=%d\n", (unsigned long)st, e == pe);
        e = (PVOID)0x1234; st = pFindEntry((uint8_t*)mod + size - 1, &e); printf("FindEntry last status=0x%08lx is_peb_entry=%d\n", (unsigned long)st, e == pe);
        e = (PVOID)0x1234; st = pFindEntry((uint8_t*)mod + size, &e); printf("FindEntry end status=0x%08lx is_peb_entry=%d e=%s\n", (unsigned long)st, e == pe, e == (PVOID)0x1234 ? "sentinel" : e == NULL ? "NULL" : e == peb_entry((uint8_t*)mod + size) ? "next_entry" : "other");
        void* heap = HeapAlloc(GetProcessHeap(), 0, 64);
        e = (PVOID)0x1234; st = pFindEntry(heap, &e); printf("FindEntry heap status=0x%08lx e=%s\n", (unsigned long)st, e == (PVOID)0x1234 ? "sentinel" : e == NULL ? "NULL" : "set");
        e = (PVOID)0x1234; st = pFindEntry((void*)GetProcAddress(k32, "GetTickCount"), &e); printf("FindEntry k32_func status=0x%08lx is_peb_entry=%d\n", (unsigned long)st, e == peb_entry(k32));
        e = (PVOID)0x1234; st = pFindEntry((void*)main, &e); printf("FindEntry exe_func status=0x%08lx is_peb_entry=%d\n", (unsigned long)st, e == peb_entry(exe));
        e = (PVOID)0x1234; st = pFindEntry(ntdll, &e); printf("FindEntry ntdll status=0x%08lx is_peb_entry=%d\n", (unsigned long)st, e == peb_entry(ntdll));
    }

    /* --- LdrEnumerateLoadedModules --- */
    {
        int ctx = 0; NTSTATUS st;
        g_cb_calls = 0; g_cb_stop_at = 0; g_cb_initial_stop_nonzero = 0; g_cb_order_ok = 1;
        g_cb_walk = (uint8_t*)RD(uintptr_t, ldr_data() + LDR_LOAD, 0);
        st = pEnum(0, enum_cb, &ctx);
        printf("Enum all status=0x%08lx calls=%d peb_count=%d load_order=%d initial_stop_nonzero=%d ctx_ok=%d\n", (unsigned long)st, g_cb_calls, peb_count(), g_cb_order_ok, g_cb_initial_stop_nonzero, g_cb_ctx_seen == &ctx);
        g_cb_calls = 0; g_cb_stop_at = 2; g_cb_order_ok = 1;
        g_cb_walk = (uint8_t*)RD(uintptr_t, ldr_data() + LDR_LOAD, 0);
        st = pEnum(0, enum_cb, &ctx);
        printf("Enum stop2 status=0x%08lx calls=%d\n", (unsigned long)st, g_cb_calls);
        g_cb_calls = 0; g_cb_stop_at = 1;
        g_cb_walk = (uint8_t*)RD(uintptr_t, ldr_data() + LDR_LOAD, 0);
        st = pEnum(0, enum_cb, &ctx);
        printf("Enum stop1 status=0x%08lx calls=%d\n", (unsigned long)st, g_cb_calls);
        g_cb_calls = 0; g_cb_stop_at = 0;
        g_cb_walk = (uint8_t*)RD(uintptr_t, ldr_data() + LDR_LOAD, 0);
        st = pEnum(2, enum_cb, &ctx);
        printf("Enum flags2 status=0x%08lx calls=%d\n", (unsigned long)st, g_cb_calls);
        g_cb_calls = 0;
        g_cb_walk = (uint8_t*)RD(uintptr_t, ldr_data() + LDR_LOAD, 0);
        st = pEnum(0x80000000u, enum_cb, &ctx);
        printf("Enum flags80000000 status=0x%08lx calls=%d\n", (unsigned long)st, g_cb_calls);
    }

    /* --- LdrDisableThreadCalloutsForDll --- */
    {
        log_take(); spawn_thread();
        printf("thread baseline log=%s\n", log_take());
        unsigned f0 = entry_flags(mod);
        NTSTATUS st = pDisable(mod);
        printf("Disable ldrmod status=0x%08lx flags_added=0x%lx\n", (unsigned long)st, (unsigned long)(entry_flags(mod) & ~f0));
        spawn_thread();
        printf("Disable ldrmod thread log=%s\n", log_take());
        st = pDisable(mod);
        printf("Disable ldrmod again status=0x%08lx\n", (unsigned long)st);
        HMODULE tls = LoadLibraryW(p_tls); know("ldrmod_tls", tls);
        printf("load tls ok=%d log=%s tlsindex=0x%x\n", tls != NULL, log_take(), peb_entry(tls) ? RD(USHORT, peb_entry(tls), O_TLS) : 0xDEAD);
        f0 = entry_flags(tls);
        st = pDisable(tls);
        printf("Disable tls status=0x%08lx flags_added=0x%lx\n", (unsigned long)st, (unsigned long)(entry_flags(tls) & ~f0));
        spawn_thread();
        printf("Disable tls thread log=%s\n", log_take());
        SetLastError(0x1234);
        BOOL ok = DisableThreadLibraryCalls(tls);
        printf("DisableThreadLibraryCalls tls ok=%d err=%lu\n", ok, (unsigned long)GetLastError());
        f0 = entry_flags(exe);
        st = pDisable(exe);
        printf("Disable exe status=0x%08lx flags_added=0x%lx tlsindex=0x%x\n", (unsigned long)st, (unsigned long)(entry_flags(exe) & ~f0), RD(USHORT, peb_entry(exe), O_TLS));
        st = pDisable((uint8_t*)mod + 0x1000);
        printf("Disable inside status=0x%08lx\n", (unsigned long)st);
        void* heap = HeapAlloc(GetProcessHeap(), 0, 64);
        st = pDisable(heap); printf("Disable heap status=0x%08lx\n", (unsigned long)st);
        SetLastError(0x1234); ok = DisableThreadLibraryCalls(heap);
        printf("DisableThreadLibraryCalls heap ok=%d err=%lu\n", ok, (unsigned long)GetLastError());
    }

    /* --- LdrGetProcedureAddress / Ex / ForCaller --- */
    {
        void* tick = (void*)GetProcAddress(k32, "GetTickCount");
        void* rtlalloc = (void*)GetProcAddress(ntdll, "RtlAllocateHeap");
        void* probefunc = (void*)GetProcAddress(mod, "ProbeFunc");
        know("GetTickCount", tick); know("RtlAllocateHeap", rtlalloc); know("ProbeFunc", probefunc);
        gpa_case("name", mod, "ProbeFunc", -1, 0);
        gpa_case("name_data", mod, "ProbeData", -1, 0);
        gpa_case("name_fwd", mod, "ProbeFwd", -1, 0);
        gpa_case("name_missing", mod, "NoSuchExport", -1, 0);
        gpa_case("name_case", mod, "probefunc", -1, 0);
        gpa_case("name_counted", mod, "ProbeFuncXYZ", 9, 0);
        gpa_case("name_empty", mod, "", -1, 0);
        gpa_case("name_empty_ord1", mod, "", -1, 1);
        gpa_case("name_and_ord", mod, "ProbeOther", -1, 1);
        gpa_case("name_missing_ord1", mod, "NoSuchExport", -1, 1);
        gpa_case("ord1", mod, NULL, 0, 1);
        gpa_case("ord2", mod, NULL, 0, 2);
        gpa_case("ord4_fwd", mod, NULL, 0, 4);
        gpa_case("ord5_noname", mod, NULL, 0, 5);
        gpa_case("ord6", mod, NULL, 0, 6);
        gpa_case("ord0", mod, NULL, 0, 0);
        gpa_case("ord100", mod, NULL, 0, 100);
        gpa_case("ord10001", mod, NULL, 0, 0x10001);
        gpa_case("k32_fwd_heapalloc", k32, "HeapAlloc", -1, 0);
        gpa_case("k32_ord1", k32, NULL, 0, 1);
        gpa_case("inside", (uint8_t*)mod + 0x1000, "ProbeFunc", -1, 0);
        gpa_case("exe_missing", exe, "NoSuchExport", -1, 0);
        ANSI_STRING as; PVOID p; NTSTATUS st;
        ULONG flagset[] = {0, 1, 2, 4, 0x80000000u};
        for (unsigned i = 0; i < 5; i++) {
            as_init(&as, "ProbeFunc"); p = (PVOID)0x1234;
            st = pGPAEx(mod, &as, 0, &p, flagset[i]);
            printf("GPAEx flags=0x%lx status=0x%08lx p=%s\n", (unsigned long)flagset[i], (unsigned long)st, hname(p));
            as_init(&as, "ProbeFwd"); p = (PVOID)0x1234;
            st = pGPAEx(mod, &as, 0, &p, flagset[i]);
            printf("GPAEx fwd flags=0x%lx status=0x%08lx p=%s\n", (unsigned long)flagset[i], (unsigned long)st, hname(p));
        }
        as_init(&as, "NoSuchExport"); p = (PVOID)0x1234; st = pGPAEx(mod, &as, 0, &p, 0);
        printf("GPAEx missing status=0x%08lx p=%s\n", (unsigned long)st, hname(p));
        p = (PVOID)0x1234; st = pGPAEx(mod, NULL, 6, &p, 0);
        printf("GPAEx ord6 status=0x%08lx p=%s\n", (unsigned long)st, hname(p));
        p = (PVOID)0x1234; st = pGPAEx(mod, NULL, 5, &p, 0);
        printf("GPAEx ord5 status=0x%08lx p=%s\n", (unsigned long)st, hname(p));
        void* caller = __builtin_return_address(0);
        for (unsigned i = 0; i < 5; i++) {
            as_init(&as, "ProbeFunc"); p = (PVOID)0x1234;
            st = pGPAFC(mod, &as, 0, &p, flagset[i], &caller);
            printf("GPAFC flags=0x%lx status=0x%08lx p=%s\n", (unsigned long)flagset[i], (unsigned long)st, hname(p));
        }
        as_init(&as, "ProbeFunc"); p = (PVOID)0x1234; st = pGPAFC(mod, &as, 0, &p, 0, NULL);
        printf("GPAFC nullcb status=0x%08lx p=%s\n", (unsigned long)st, hname(p));
        as_init(&as, "NoSuchExport"); p = (PVOID)0x1234; st = pGPAFC(mod, &as, 0, &p, 0, &caller);
        printf("GPAFC missing status=0x%08lx p=%s\n", (unsigned long)st, hname(p));
        p = (PVOID)0x1234; st = pGPAFC(mod, NULL, 1, &p, 0, &caller);
        printf("GPAFC ord1 status=0x%08lx p=%s\n", (unsigned long)st, hname(p));
        void* fake_caller = (void*)(uintptr_t)0x10;
        as_init(&as, "ProbeFunc"); p = (PVOID)0x1234; st = pGPAFC(mod, &as, 0, &p, 0, &fake_caller);
        printf("GPAFC fake_caller status=0x%08lx p=%s\n", (unsigned long)st, hname(p));
    }

    /* --- LdrQueryProcessModuleInformation --- */
    {
        static uint8_t buf[0x20000]; ULONG ret = 0x1234; NTSTATUS st;
        memset(buf, 0xCC, sizeof buf);
        st = pQuery(buf, 0, &ret);
        printf("Query size0 status=0x%08lx ret=%lu count_field=0x%lx\n", (unsigned long)st, (unsigned long)ret, (unsigned long)RD(ULONG, buf, 0));
        ULONG need = ret; memset(buf, 0xCC, sizeof buf); ret = 0x1234;
        st = pQuery(buf, 4, &ret);
        printf("Query size4 status=0x%08lx ret=%lu count_field=0x%lx\n", (unsigned long)st, (unsigned long)ret, (unsigned long)RD(ULONG, buf, 0));
        memset(buf, 0xCC, sizeof buf); ret = 0x1234;
        st = pQuery(buf, need - 1, &ret);
        printf("Query need_minus1 status=0x%08lx ret=%lu count_field=0x%lx\n", (unsigned long)st, (unsigned long)ret, (unsigned long)RD(ULONG, buf, 0));
        memset(buf, 0xCC, sizeof buf); ret = 0x1234;
        st = pQuery(buf, need, &ret);
        ULONG n = RD(ULONG, buf, 0);
        printf("Query exact status=0x%08lx ret=%lu count=%lu peb_count=%d need_per_module=%ld\n", (unsigned long)st, (unsigned long)ret, (unsigned long)n, peb_count(), n ? (long)(need - sizeof(void*)) / (long)n : -1);
        for (ULONG i = 0; i < 3 && i < n; i++) {
            uint8_t* m = buf + sizeof(void*) + i * (sizeof(void*) * 3 + 272);
            printf("Query ccfill mod %lu load_idx=0x%x init_idx=0x%x lc=0x%x\n", (unsigned long)i, RD(USHORT, m, sizeof(void*) * 3 + 8), RD(USHORT, m, sizeof(void*) * 3 + 10), RD(USHORT, m, sizeof(void*) * 3 + 12));
        }
        memset(buf, 0x00, sizeof buf); ret = 0x1234;
        st = pQuery(buf, sizeof buf, &ret);
        n = RD(ULONG, buf, 0);
        printf("Query large status=0x%08lx ret=%lu count=%lu pad_after_count=0x%lx\n", (unsigned long)st, (unsigned long)ret, (unsigned long)n, sizeof(void*) == 8 ? (unsigned long)RD(ULONG, buf, 4) : 0ul);
        /* entries: Section, MappedBase, ImageBase, ImageSize, Flags, LoadOrderIndex,
           InitOrderIndex, LoadCount, OffsetToFileName, FullPathName[256] */
        size_t ps = sizeof(void*), first = ps, esz = ps * 3 + 4 + 4 + 8 + 256;
        printf("Query layout first=%u entry_size=%u\n", (unsigned)first, (unsigned)esz);
        uint8_t* head = ldr_data() + LDR_LOAD; uint8_t* l = (uint8_t*)RD(uintptr_t, head, 0);
        for (ULONG i = 0; i < n; i++) {
            uint8_t* m = buf + first + i * esz;
            void* section = (void*)RD(uintptr_t, m, 0); void* mapped = (void*)RD(uintptr_t, m, ps);
            void* image = (void*)RD(uintptr_t, m, 2 * ps); ULONG isz = RD(ULONG, m, 3 * ps);
            ULONG flags = RD(ULONG, m, 3 * ps + 4);
            USHORT lo = RD(USHORT, m, 3 * ps + 8), io = RD(USHORT, m, 3 * ps + 10), lcnt = RD(USHORT, m, 3 * ps + 12), off = RD(USHORT, m, 3 * ps + 14);
            char* full = (char*)m + 3 * ps + 16;
            int match = l != head && (void*)RD(uintptr_t, l, O_BASE) == image;
            ULONG esize = match ? RD(ULONG, l, O_SIZE) : 0;
            /* InitOrderIndex: position in the init-order list */
            int initpos = -1, k = 0; uint8_t* ih = ldr_data() + LDR_INIT;
            for (uint8_t* il = (uint8_t*)RD(uintptr_t, ih, 0); il != ih; il = (uint8_t*)RD(uintptr_t, il, 0), k++)
                if ((void*)RD(uintptr_t, il - L_INIT, O_BASE) == image) { initpos = k; break; }
            WCHAR wfull[260]; MultiByteToWideChar(CP_ACP, 0, full, -1, wfull, 260); char s[600]; sanitize(wfull, s, sizeof s);
            printf("Query mod %lu entry_flags=0x%lx section=%s mapped=%s mapped_eq_image=%d image=%s load_order_match=%d size_match=%d flags=0x%lx load_idx=%u init_idx=%u init_pos=%d lc=0x%x off_ok=%d name=%s\n",
                   (unsigned long)i, (unsigned long)(match ? RD(ULONG, l, O_FLAGS) : 0), section == NULL ? "NULL" : section == image ? "image" : section == mapped ? "mapped" : "other", mapped == NULL ? "NULL" : mapped == image ? "image" : "other", mapped == image, hname(image), match, isz == esize, (unsigned long)flags, lo, io, initpos, lcnt,
                   off < 256 && (off == 0 || full[off - 1] == '\\'), s);
            if (l != head) l = (uint8_t*)RD(uintptr_t, l, 0);
        }
    }

    /* --- LdrLoadDll --- */
    {
        UNICODE_STRING us; PVOID h; NTSTATUS st; ULONG chars; char s[600];
#define LD(label, path, cp, name) us_init(&us, name); h = (PVOID)0x1234; st = pLoad(path, cp, &us, &h); \
        printf("LoadDll %s status=0x%08lx h=%s loaded=%d log=%s\n", label, (unsigned long)st, h == (PVOID)0x1234 ? "sentinel" : h == NULL ? "NULL" : hname(h), h != NULL && h != (PVOID)0x1234, log_take())
        LD("notfound", NULL, NULL, L"ldrmod_nosuch.dll");
        LD("notfound_path", NULL, NULL, L"C:\\NoSuchDir\\ldrmod_nosuch.dll");
        LD("notfound_noext", NULL, NULL, L"ldrmod_nosuch");
        WCHAR bad[MAX_PATH]; path_of(bad, L"bad.dll");
        LD("bad_image", NULL, NULL, bad);
        WCHAR fail[MAX_PATH]; path_of(fail, L"ldrmod_fail.dll");
        LD("init_fail", NULL, NULL, fail);
        printf("init_fail still_loaded=%d\n", GetModuleHandleW(L"ldrmod_fail.dll") != NULL);
        WCHAR badimp[MAX_PATH]; path_of(badimp, L"ldrmod_badimp.dll");
        LD("bad_import", NULL, NULL, badimp);
        WCHAR missing[MAX_PATH]; path_of(missing, L"ldrmod_missing.dll");
        LD("missing_dep", NULL, NULL, missing);
        LD("empty", NULL, NULL, L"");
        WCHAR exepath[MAX_PATH]; GetModuleFileNameW(NULL, exepath, MAX_PATH);
        LD("exe_self", NULL, NULL, exepath);
        LD("searchpath_sub", p_sub, NULL, L"ldrsub.dll");
        if (h && h != (PVOID)0x1234) { know("ldrsub", h); WCHAR b[MAX_PATH]; UNICODE_STRING f; f.Buffer = b; f.Length = 0; f.MaximumLength = sizeof b; pFullName(h, &f); sanitize_n(b, f.Length / 2, s, sizeof s); printf("LoadDll searchpath_sub name=%s\n", s); }
        WCHAR multi[2 * MAX_PATH]; lstrcpyW(multi, L"C:\\NoSuchDir;"); lstrcatW(multi, p_sub);
        LD("searchpath_multi", multi, NULL, L"ldrsub2.dll");
        LD("searchpath_flags_sys32", (PWSTR)(uintptr_t)(0x800 | 1), NULL, L"ldrsub3.dll");
        LD("searchpath_flags_sys32_version", (PWSTR)(uintptr_t)(0x800 | 1), NULL, L"version.dll");
        chars = IMAGE_FILE_EXECUTABLE_IMAGE;
        WCHAR p_dr[MAX_PATH]; path_of(p_dr, L"ldrmod_dr.dll");
        LD("chars_exec_image", NULL, &chars, p_dr);
        printf("LoadDll chars_exec_image chars_after=0x%lx\n", (unsigned long)chars);
        if (h && h != (PVOID)0x1234) { know("ldrmod_dr", h); printf("chars_exec_image entry_flags=0x%lx lc=%ld\n", (unsigned long)entry_flags(h), load_count(h)); }
        chars = 0x80000000u;
        WCHAR p_c2[MAX_PATH]; path_of(p_c2, L"ldrmod_c2.dll");
        LD("chars_high", NULL, &chars, p_c2);
        printf("LoadDll chars_high chars_after=0x%lx\n", (unsigned long)chars);
        chars = 0;
        WCHAR p_c3[MAX_PATH]; path_of(p_c3, L"ldrmod_c3.dll");
        LD("chars_zero", NULL, &chars, p_c3);
        printf("LoadDll chars_zero chars_after=0x%lx\n", (unsigned long)chars);
    }

    /* --- Ldr{Get,Set}DllDirectory --- */
    {
        WCHAR b[MAX_PATH]; UNICODE_STRING us; NTSTATUS st; char s[600]; PVOID h;
        memset(b, 0xCC, sizeof b); us.Buffer = b; us.Length = 0x77; us.MaximumLength = sizeof b;
        st = pGetDir(&us);
        printf("GetDir initial status=0x%08lx len=%u max=%u first=0x%x\n", (unsigned long)st, us.Length, us.MaximumLength, b[0]);
        UNICODE_STRING d; us_init(&d, p_sub);
        st = pSetDir(&d);
        printf("SetDir sub status=0x%08lx\n", (unsigned long)st);
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = sizeof b;
        st = pGetDir(&us); sanitize_n(b, us.Length / 2, s, sizeof s);
        printf("GetDir after status=0x%08lx len=%u max=%u nul=%d dir=%s\n", (unsigned long)st, us.Length, us.MaximumLength, b[us.Length / 2] == 0, s);
        USHORT full = us.Length;
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = full;
        st = pGetDir(&us);
        printf("GetDir exact_no_nul status=0x%08lx len=%u max=%u first=0x%x at_len=0x%x\n", (unsigned long)st, us.Length, us.MaximumLength, b[0], b[full / 2]);
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = 4;
        st = pGetDir(&us);
        printf("GetDir small status=0x%08lx len=%u max=%u first=0x%x\n", (unsigned long)st, us.Length, us.MaximumLength, b[0]);
        WCHAR k[MAX_PATH]; DWORD kn = GetDllDirectoryW(MAX_PATH, k);
        printf("GetDllDirectoryW after_ldr_set n=%lu match=%d\n", (unsigned long)kn, kn && lstrcmpiW(k, p_sub) == 0);
        { UNICODE_STRING us; LD("after_setdir", NULL, NULL, L"ldrsub4.dll"); }
        dllpath("after_setdir", L"x.dll", 0);
        WCHAR trail[MAX_PATH]; lstrcpyW(trail, p_sub); lstrcatW(trail, L"\\");
        us_init(&d, trail); st = pSetDir(&d);
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = sizeof b; pGetDir(&us); sanitize_n(b, us.Length / 2, s, sizeof s);
        printf("SetDir trailing status=0x%08lx get=%s\n", (unsigned long)st, s);
        us_init(&d, L"relative\\dir"); st = pSetDir(&d);
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = sizeof b; pGetDir(&us); sanitize_n(b, us.Length / 2, s, sizeof s);
        printf("SetDir relative status=0x%08lx get=%s\n", (unsigned long)st, s);
        us_init(&d, L"C:\\NoSuchDir"); st = pSetDir(&d);
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = sizeof b; pGetDir(&us); sanitize_n(b, us.Length / 2, s, sizeof s);
        printf("SetDir nonexistent status=0x%08lx get=%s\n", (unsigned long)st, s);
        us_init(&d, L""); st = pSetDir(&d);
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = sizeof b; NTSTATUS g = pGetDir(&us);
        kn = GetDllDirectoryW(MAX_PATH, k);
        printf("SetDir empty status=0x%08lx get_status=0x%08lx len=%u first=0x%x k32_n=%lu\n", (unsigned long)st, (unsigned long)g, us.Length, b[0], (unsigned long)kn);
        dllpath("after_setdir_empty", L"x.dll", 0);
        d.Buffer = NULL; d.Length = 0; d.MaximumLength = 0; st = pSetDir(&d);
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = sizeof b; g = pGetDir(&us);
        printf("SetDir nullbuf status=0x%08lx get_status=0x%08lx len=%u first=0x%x\n", (unsigned long)st, (unsigned long)g, us.Length, b[0]);
        dllpath("after_setdir_null", L"x.dll", 0);
        SetDllDirectoryW(p_sub);
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = sizeof b; g = pGetDir(&us); sanitize_n(b, us.Length / 2, s, sizeof s);
        printf("SetDllDirectoryW then LdrGetDllDirectory status=0x%08lx dir=%s\n", (unsigned long)g, s);
        SetDllDirectoryW(NULL);
        memset(b, 0xCC, sizeof b); us.Length = 0x77; us.MaximumLength = sizeof b; g = pGetDir(&us);
        printf("SetDllDirectoryW(NULL) then LdrGetDllDirectory status=0x%08lx len=%u first=0x%x\n", (unsigned long)g, us.Length, b[0]);
    }

    /* --- LdrGetDllPath (before default directories) --- */
    {
        WCHAR full[MAX_PATH]; path_of(full, L"sub\\ldrsub.dll");
        dllpath("rel_0", L"x.dll", 0);
        dllpath("full_0", full, 0);
        dllpath("full_altered", full, LOAD_WITH_ALTERED_SEARCH_PATH);
        dllpath("rel_altered", L"x.dll", LOAD_WITH_ALTERED_SEARCH_PATH);
        dllpath("rel_default_dirs", L"x.dll", LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        dllpath("rel_system32", L"x.dll", LOAD_LIBRARY_SEARCH_SYSTEM32);
        dllpath("rel_appdir", L"x.dll", LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
        dllpath("rel_userdirs", L"x.dll", LOAD_LIBRARY_SEARCH_USER_DIRS);
        dllpath("rel_loaddir", L"x.dll", LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
        dllpath("full_loaddir", full, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
        dllpath("full_loaddir_sys32", full, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        dllpath("rel_altered_sys32", L"x.dll", LOAD_WITH_ALTERED_SEARCH_PATH | LOAD_LIBRARY_SEARCH_SYSTEM32);
        dllpath("rel_safe_current", L"x.dll", 0x2000);
        dllpath("rel_flag2", L"x.dll", 2);
        dllpath("rel_flag1", L"x.dll", 1);
        dllpath("rel_flag10", L"x.dll", 0x10);
        dllpath("rel_flag4000", L"x.dll", 0x4000);
        dllpath("rel_subdir", L"sub\\x.dll", 0);
        dllpath("empty", L"", 0);
    }

    /* --- Ldr{Add,Remove}DllDirectory --- */
    {
        UNICODE_STRING d, us; PVOID c1 = (PVOID)0x1234, c2 = (PVOID)0x1234, c3 = (PVOID)0x1234, h; NTSTATUS st;
        WCHAR sub2[MAX_PATH]; path_of(sub2, L"sub2");
        us_init(&d, sub2); st = pAddDir(&d, &c1);
        printf("AddDir abs status=0x%08lx cookie=%s\n", (unsigned long)st, c1 == (PVOID)0x1234 ? "sentinel" : c1 ? "set" : "NULL");
        st = pAddDir(&d, &c2);
        printf("AddDir again status=0x%08lx same_cookie=%d\n", (unsigned long)st, c1 == c2);
        dllpath("after_adddir_userdirs", L"x.dll", LOAD_LIBRARY_SEARCH_USER_DIRS);
        dllpath("after_adddir_0", L"x.dll", 0);
        LD("after_adddir_userdirs", (PWSTR)(uintptr_t)(LOAD_LIBRARY_SEARCH_USER_DIRS | 1), NULL, L"ldrsub3.dll");
        LD("after_adddir_plain", NULL, NULL, L"ldrsub3.dll");
        us_init(&d, L"relative\\dir"); c3 = (PVOID)0x1234; st = pAddDir(&d, &c3);
        printf("AddDir relative status=0x%08lx cookie=%s\n", (unsigned long)st, c3 == (PVOID)0x1234 ? "sentinel" : c3 ? "set" : "NULL");
        us_init(&d, L"C:\\NoSuchDir"); c3 = (PVOID)0x1234; st = pAddDir(&d, &c3);
        printf("AddDir nonexistent status=0x%08lx cookie=%s\n", (unsigned long)st, c3 == (PVOID)0x1234 ? "sentinel" : c3 ? "set" : "NULL");
        if (st == 0) pRemoveDir(c3);
        us_init(&d, L""); c3 = (PVOID)0x1234; st = pAddDir(&d, &c3);
        printf("AddDir empty status=0x%08lx cookie=%s\n", (unsigned long)st, c3 == (PVOID)0x1234 ? "sentinel" : c3 ? "set" : "NULL");
        us_init(&d, L"\\\\?\\C:\\Windows"); c3 = (PVOID)0x1234; st = pAddDir(&d, &c3);
        printf("AddDir extended status=0x%08lx cookie=%s\n", (unsigned long)st, c3 == (PVOID)0x1234 ? "sentinel" : c3 ? "set" : "NULL");
        if (st == 0) pRemoveDir(c3);
        us_init(&d, L"C:sub"); c3 = (PVOID)0x1234; st = pAddDir(&d, &c3);
        printf("AddDir drive_relative status=0x%08lx cookie=%s\n", (unsigned long)st, c3 == (PVOID)0x1234 ? "sentinel" : c3 ? "set" : "NULL");
        if (st == 0) pRemoveDir(c3);
        WCHAR file[MAX_PATH]; path_of(file, L"ldrmod.dll");
        us_init(&d, file); c3 = (PVOID)0x1234; st = pAddDir(&d, &c3);
        printf("AddDir file status=0x%08lx cookie=%s\n", (unsigned long)st, c3 == (PVOID)0x1234 ? "sentinel" : c3 ? "set" : "NULL");
        if (st == 0) pRemoveDir(c3);
        st = pRemoveDir(c1); printf("RemoveDir 1 status=0x%08lx\n", (unsigned long)st);
        st = pRemoveDir(c2); printf("RemoveDir 2 status=0x%08lx\n", (unsigned long)st);
        {   /* order of several user directories */
            PVOID ca, cb; WCHAR subA[MAX_PATH]; path_of(subA, L"sub");
            us_init(&d, subA); pAddDir(&d, &ca); us_init(&d, sub2); pAddDir(&d, &cb);
            dllpath("two_userdirs", L"x.dll", LOAD_LIBRARY_SEARCH_USER_DIRS);
            dllpath("two_userdirs_default", L"x.dll", LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            dllpath("two_userdirs_app_sys", L"x.dll", LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_USER_DIRS);
            WCHAR full[MAX_PATH]; path_of(full, L"sub\\ldrsub.dll");
            dllpath("two_userdirs_all", full, 0x1F00);
            pRemoveDir(ca); pRemoveDir(cb);
        }
        DLL_DIRECTORY_COOKIE kc = AddDllDirectory(sub2);
        st = pRemoveDir(kc); printf("RemoveDir k32_cookie status=0x%08lx\n", (unsigned long)st);
        us_init(&d, sub2); st = pAddDir(&d, &c1);
        SetLastError(0x1234); BOOL ok = RemoveDllDirectory(c1);
        printf("RemoveDllDirectory ldr_cookie ok=%d err=%lu\n", ok, (unsigned long)GetLastError());
    }

    /* --- LdrSetDefaultDllDirectories (irreversible, last) --- */
    {
        ULONG flagset[] = {0, 2, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR, LOAD_WITH_ALTERED_SEARCH_PATH, 0x2000, 0x80000000u,
                           LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | 0x2, LOAD_LIBRARY_SEARCH_APPLICATION_DIR};
        for (unsigned i = 0; i < sizeof flagset / sizeof flagset[0]; i++) {
            NTSTATUS st = pSetDefault(flagset[i]);
            printf("SetDefault flags=0x%lx status=0x%08lx\n", (unsigned long)flagset[i], (unsigned long)st);
        }
        dllpath("after_default_appdir", L"x.dll", 0);
        NTSTATUS st = pSetDefault(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_USER_DIRS);
        printf("SetDefault flags=0xc00 status=0x%08lx\n", (unsigned long)st);
        dllpath("after_default_c00", L"x.dll", 0);
        dllpath("after_default_c00_altered", L"x.dll", LOAD_WITH_ALTERED_SEARCH_PATH);
        st = pSetDefault(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        printf("SetDefault flags=0x1000 status=0x%08lx\n", (unsigned long)st);
        dllpath("after_default_1000", L"x.dll", 0);
        UNICODE_STRING us; PVOID h; char s[600]; (void)s;
        LD("after_default_sub_by_name", NULL, NULL, L"ldrsub.dll");
        LD("after_default_appdir_mod", NULL, NULL, L"ldrmod.dll");
    }

    printf("fault cases:\n");
    char exeA[MAX_PATH]; GetModuleFileNameA(NULL, exeA, MAX_PATH);
    run_fault_children(exeA);
    printf("done\n");
    return 0;
}
