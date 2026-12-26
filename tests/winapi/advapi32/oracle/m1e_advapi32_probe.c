// API-completion slice E, advapi32.dll (x86 and x64): RegSetValueA/W, the
// service-control-manager lock family (LockServiceDatabase,
// UnlockServiceDatabase, QueryServiceLockStatusA/W) and export presence of
// every slice-E name. The shutdown family (InitiateSystemShutdown*,
// AbortSystemShutdown*, InitiateShutdown*) is only looked up with
// GetProcAddress, never called: a probe that called a shutdown API once took
// winoracle offline. Its contract comes from Microsoft Learn.
//
//   i686-w64-mingw32-gcc   -O0 -o m1e_adv_32.exe m1e_advapi32_probe.c -ladvapi32
//   x86_64-w64-mingw32-gcc -O0 -o m1e_adv_64.exe m1e_advapi32_probe.c -ladvapi32
//   scp -4 m1e_adv_32.exe m1e_adv_64.exe winoracle:C:/vprobe/
//   ssh -4 winoracle 'C:\vprobe\m1e_adv_32.exe' | tr -d '\r' > ../../../oracle_data/m1e_advapi32_probe32.expected
//   ssh -4 winoracle 'C:\vprobe\m1e_adv_64.exe' | tr -d '\r' > ../../../oracle_data/m1e_advapi32_probe64.expected
//
// Rows (tab-separated, numbers hex; last error preset to 0x5a5a):
//   b <sizeof(void*)>
//   p <name> <1 exported | 0 not>
//   <tag> <case> <values...>
#include <windows.h>
#include <stdio.h>
#include <string.h>

static HMODULE adv;
static void pre(void) { SetLastError(0x5a5a); }
static void wstr(const WCHAR* s) {
    if (!s) { printf("-"); return; }
    if (!*s) { printf("\"\""); return; }
    for (; *s; ++s) {
        if (*s > 0x20 && *s < 0x7f && *s != '\\') printf("%c", (char)*s);
        else printf("\\u%04x", *s);
    }
}

static const char* names[] = {
    "IsTextUnicode", "I_ScPnPGetServiceName", "InitiateSystemShutdownA", "InitiateSystemShutdownW",
    "InitiateSystemShutdownExA", "InitiateSystemShutdownExW", "AbortSystemShutdownA",
    "AbortSystemShutdownW", "InitiateShutdownA", "InitiateShutdownW", "LockServiceDatabase",
    "UnlockServiceDatabase", "QueryServiceLockStatusW", "QueryServiceLockStatusA",
    "PerfOpenQueryHandle", "PerfAddCounters", "PerfDeleteCounters", "PerfQueryCounterInfo",
    "PerfQueryCounterData", "PerfCloseQueryHandle", "RegSetValueW", "RegSetValueA", 0
};

typedef LONG (WINAPI *RegSetValueWFn)(HKEY, LPCWSTR, DWORD, LPCWSTR, DWORD);
typedef LONG (WINAPI *RegSetValueAFn)(HKEY, LPCSTR, DWORD, LPCSTR, DWORD);

#define BASE L"Software\\VitreoM1eProbe"

static void dump_default(const char* tag, const char* key, const WCHAR* sub) {
    HKEY k; WCHAR full[128];
    swprintf(full, 128, L"%ls%ls%ls", BASE, sub && *sub ? L"\\" : L"", sub ? sub : L"");
    if (RegOpenKeyExW(HKEY_CURRENT_USER, full, 0, KEY_READ, &k) != 0) {
        printf("%s_read\t%s\tnokey\n", tag, key);
        return;
    }
    BYTE data[256]; DWORD type = 0xdead, size = sizeof data;
    memset(data, 0xee, sizeof data);
    LONG r = RegQueryValueExW(k, NULL, NULL, &type, data, &size);
    printf("%s_read\t%s\t%lx\t%lx\t%lx\t", tag, key, r, type, size);
    for (DWORD i = 0; r == 0 && i < size && i < 64; ++i) printf("%02x", data[i]);
    printf("\n");
    RegCloseKey(k);
}

static void probe_regsetvalue(void) {
    RegSetValueWFn w = (RegSetValueWFn)GetProcAddress(adv, "RegSetValueW");
    RegSetValueAFn a = (RegSetValueAFn)GetProcAddress(adv, "RegSetValueA");
    HKEY base;
    RegDeleteTreeW(HKEY_CURRENT_USER, BASE);
    RegCreateKeyExW(HKEY_CURRENT_USER, BASE, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &base, NULL);
    static const struct { const char* key; const WCHAR* sub; DWORD type; const WCHAR* data; DWORD cb; } c[] = {
        {"basic", L"k1", REG_SZ, L"hello", 12},
        {"cb_ignored_small", L"k2", REG_SZ, L"hello", 2},
        {"cb_ignored_large", L"k3", REG_SZ, L"hi", 200},
        {"cb_zero", L"k4", REG_SZ, L"zero", 0},
        {"empty_data", L"k5", REG_SZ, L"", 0},
        {"null_sub", NULL, REG_SZ, L"root", 10},
        {"empty_sub", L"", REG_SZ, L"root2", 12},
        {"nested", L"a\\b\\c", REG_SZ, L"deep", 10},
        {"type_expand", L"k6", REG_EXPAND_SZ, L"x", 4},
        {"type_dword", L"k7", REG_DWORD, L"x", 4},
        {"type_binary", L"k8", REG_BINARY, L"x", 4},
        {"type_none", L"k9", REG_NONE, L"x", 4},
        {"null_data", L"k10", REG_SZ, NULL, 0},
        {"null_data_cb", L"k11", REG_SZ, NULL, 8},
    };
    for (int i = 0; i < (int)(sizeof c / sizeof c[0]); ++i) {
        pre();
        LONG r = w(base, c[i].sub, c[i].type, c[i].data, c[i].cb);
        printf("regsetw\t%s\t%lx\t%lx\n", c[i].key, r, GetLastError());
        dump_default("regsetw", c[i].key, c[i].sub);
    }
    pre(); LONG r = w(NULL, L"k", REG_SZ, L"x", 4);
    printf("regsetw\tnull_hkey\t%lx\t%lx\n", r, GetLastError());
    pre(); r = w((HKEY)(ULONG_PTR)0x1234, L"k", REG_SZ, L"x", 4);
    printf("regsetw\tbad_hkey\t%lx\t%lx\n", r, GetLastError());
    HKEY ro; RegOpenKeyExW(HKEY_CURRENT_USER, BASE, 0, KEY_READ, &ro);
    pre(); r = w(ro, L"k1", REG_SZ, L"x", 4);
    printf("regsetw\treadonly_parent_existing\t%lx\t%lx\n", r, GetLastError());
    pre(); r = w(ro, NULL, REG_SZ, L"x", 4);
    printf("regsetw\treadonly_parent_self\t%lx\t%lx\n", r, GetLastError());
    pre(); r = w(ro, L"newsub", REG_SZ, L"x", 4);
    printf("regsetw\treadonly_parent_new\t%lx\t%lx\n", r, GetLastError());
    RegCloseKey(ro);
    // Overwrite an existing default value of another type.
    HKEY k12; RegCreateKeyExW(base, L"k12", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k12, NULL);
    DWORD dv = 7; RegSetValueExW(k12, NULL, 0, REG_DWORD, (BYTE*)&dv, 4); RegCloseKey(k12);
    pre(); r = w(base, L"k12", REG_SZ, L"over", 0);
    printf("regsetw\toverwrite_dword\t%lx\t%lx\n", r, GetLastError());
    dump_default("regsetw", "overwrite_dword", L"k12");

    static const struct { const char* key; const char* sub; DWORD type; const char* data; DWORD cb; } ca[] = {
        {"basic", "a1", REG_SZ, "hello", 6},
        {"cb_ignored", "a2", REG_SZ, "hello", 1},
        {"acp", "a3", REG_SZ, "\xe9t\xe9", 0},
        {"null_sub", NULL, REG_SZ, "rootA", 6},
        {"type_dword", "a4", REG_DWORD, "x", 4},
        {"null_data", "a5", REG_SZ, NULL, 0},
    };
    for (int i = 0; i < (int)(sizeof ca / sizeof ca[0]); ++i) {
        pre();
        r = a(base, ca[i].sub, ca[i].type, ca[i].data, ca[i].cb);
        printf("regseta\t%s\t%lx\t%lx\n", ca[i].key, r, GetLastError());
        WCHAR sub[16] = {0};
        if (ca[i].sub) MultiByteToWideChar(CP_ACP, 0, ca[i].sub, -1, sub, 16);
        dump_default("regseta", ca[i].key, ca[i].sub ? sub : NULL);
    }
    RegCloseKey(base);
    RegDeleteTreeW(HKEY_CURRENT_USER, BASE);
    RegDeleteKeyW(HKEY_CURRENT_USER, BASE);
}

typedef SC_LOCK (WINAPI *LockFn)(SC_HANDLE);
typedef BOOL (WINAPI *UnlockFn)(SC_LOCK);
typedef BOOL (WINAPI *QlsWFn)(SC_HANDLE, LPQUERY_SERVICE_LOCK_STATUSW, DWORD, LPDWORD);
typedef BOOL (WINAPI *QlsAFn)(SC_HANDLE, LPQUERY_SERVICE_LOCK_STATUSA, DWORD, LPDWORD);

static void probe_scm_lock(void) {
    LockFn lock = (LockFn)GetProcAddress(adv, "LockServiceDatabase");
    UnlockFn unlock = (UnlockFn)GetProcAddress(adv, "UnlockServiceDatabase");
    QlsWFn qw = (QlsWFn)GetProcAddress(adv, "QueryServiceLockStatusW");
    QlsAFn qa = (QlsAFn)GetProcAddress(adv, "QueryServiceLockStatusA");
    static const struct { const char* key; DWORD access; } acc[] = {
        {"all", SC_MANAGER_ALL_ACCESS}, {"lock", SC_MANAGER_LOCK},
        {"connect", SC_MANAGER_CONNECT}, {"query_lock", SC_MANAGER_QUERY_LOCK_STATUS},
        {"enumerate", SC_MANAGER_ENUMERATE_SERVICE},
    };
    for (int i = 0; i < (int)(sizeof acc / sizeof acc[0]); ++i) {
        pre();
        SC_HANDLE scm = OpenSCManagerW(NULL, NULL, acc[i].access);
        DWORD oe = GetLastError();
        if (!scm) { printf("scm_open\t%s\t0\t%lx\n", acc[i].key, oe); continue; }
        pre(); SC_LOCK l = lock(scm); DWORD le = GetLastError();
        printf("scmlock\t%s\t%d\t%lx\n", acc[i].key, l != NULL, le);
        // Lock status: the struct and the size the W/A forms need.
        BYTE buf[512]; DWORD need = 0xdead;
        pre(); BOOL ok = qw(scm, NULL, 0, &need);
        printf("qlsw_size\t%s\t%d\t%lx\t%lx\n", acc[i].key, ok, GetLastError(), need);
        memset(buf, 0xee, sizeof buf); need = 0xdead;
        pre(); ok = qw(scm, (LPQUERY_SERVICE_LOCK_STATUSW)buf, sizeof buf, &need);
        LPQUERY_SERVICE_LOCK_STATUSW sw = (LPQUERY_SERVICE_LOCK_STATUSW)buf;
        printf("qlsw\t%s\t%d\t%lx\t%lx", acc[i].key, ok, GetLastError(), need);
        if (ok) {
            printf("\t%lx\t%lx\t%ld\t", sw->fIsLocked, sw->dwLockDuration,
                   (long)((BYTE*)sw->lpLockOwner - buf));
            wstr(sw->lpLockOwner);
        }
        printf("\n");
        memset(buf, 0xee, sizeof buf); need = 0xdead;
        pre(); ok = qa(scm, (LPQUERY_SERVICE_LOCK_STATUSA)buf, sizeof buf, &need);
        LPQUERY_SERVICE_LOCK_STATUSA sa = (LPQUERY_SERVICE_LOCK_STATUSA)buf;
        printf("qlsa\t%s\t%d\t%lx\t%lx", acc[i].key, ok, GetLastError(), need);
        if (ok) printf("\t%lx\t%lx\t%ld\t%s", sa->fIsLocked, sa->dwLockDuration,
                       (long)((BYTE*)sa->lpLockOwner - buf), *sa->lpLockOwner ? sa->lpLockOwner : "\"\"");
        printf("\n");
        pre(); ok = qa(scm, NULL, 0, &need);
        printf("qlsa_size\t%s\t%d\t%lx\t%lx\n", acc[i].key, ok, GetLastError(), need);
        if (l) {
            // A second lock while one is held.
            pre(); SC_LOCK l2 = lock(scm);
            printf("scmlock\t%s_second\t%d\t%lx\n", acc[i].key, l2 != NULL, GetLastError());
            if (l2) unlock(l2);
            pre(); ok = unlock(l);
            printf("scmunlock\t%s\t%d\t%lx\n", acc[i].key, ok, GetLastError());
            pre(); ok = unlock(l);
            printf("scmunlock\t%s_again\t%d\t%lx\n", acc[i].key, ok, GetLastError());
        }
        CloseServiceHandle(scm);
    }
    pre(); SC_LOCK l = lock(NULL);
    printf("scmlock\tnull\t%d\t%lx\n", l != NULL, GetLastError());
    pre(); BOOL ok = unlock(NULL);
    printf("scmunlock\tnull\t%d\t%lx\n", ok, GetLastError());
    pre(); ok = unlock((SC_LOCK)(ULONG_PTR)0x1234);
    printf("scmunlock\tbogus\t%d\t%lx\n", ok, GetLastError());
    DWORD need = 0;
    pre(); ok = qw(NULL, NULL, 0, &need);
    printf("qlsw\tnull\t%d\t%lx\n", ok, GetLastError());
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_QUERY_LOCK_STATUS);
    BYTE small[8];
    need = 0xdead; pre(); ok = qw(scm, (LPQUERY_SERVICE_LOCK_STATUSW)small, 8, &need);
    printf("qlsw\tsmall\t%d\t%lx\t%lx\n", ok, GetLastError(), need);
    pre(); ok = qw(scm, NULL, 0, NULL);
    printf("qlsw\tnullneed\t%d\t%lx\n", ok, GetLastError());
    SC_HANDLE svc = OpenServiceW(scm, L"EventLog", SERVICE_QUERY_STATUS);
    if (svc) {
        BYTE buf[512]; need = 0;
        pre(); ok = qw(svc, (LPQUERY_SERVICE_LOCK_STATUSW)buf, sizeof buf, &need);
        printf("qlsw\tservice_handle\t%d\t%lx\n", ok, GetLastError());
        pre(); l = lock(svc);
        printf("scmlock\tservice_handle\t%d\t%lx\n", l != NULL, GetLastError());
        if (l) unlock(l);
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
}

int main(void) {
    adv = LoadLibraryA("advapi32.dll");
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    printf("b\t%d\n", (int)sizeof(void*));
    for (int i = 0; names[i]; ++i) printf("p\t%s\t%d\n", names[i], GetProcAddress(adv, names[i]) != 0);
    probe_regsetvalue();
    probe_scm_lock();
    fflush(stdout);
    return 0;
}
