// CRT slice C on real Windows msvcrt.dll AND ucrtbase.dll (x86 and x64):
// locale/ctype (_free_locale, __lconv_init, _isctype_l, isleadbyte,
// _isleadbyte_l, _toupper/_tolower and their _l forms, _towupper_l,
// _towlower_l), time (_ctime32/_ctime64/ctime, _wctime32, the _s forms,
// _strdate/_strtime and their wide and _s forms), the _utime/_futime family,
// console input (_getch/_getche/_getwch/_getwche/_kbhit/_ungetch/_ungetwch/
// _putwch), stdio (getchar, getwchar, putc, putwchar, fputws, fgetws, _putws,
// _fgetwchar/_fputwchar, perror, _wperror), error strings (_strerror,
// _wcserror(_s), __wcserror(_s)), _ltoa_s/_ultoa_s/_ltow_s/_ultow_s/_ltow,
// _mbsicmp/_mbsnicmp/_mbsnbicmp/_mbslen, _exec*/_spawn*/_cwait, _tempnam/
// _wtempnam, _chsize_s, __unDNameEx and _abnormal_termination.
//
// The handler is installed through ucrtbase's _set_invalid_parameter_handler
// (msvcrt.dll has none; its invalid-parameter path returns).
//
//   i686-w64-mingw32-gcc   -O0 -o crt_m1c_32.exe crt_m1c_probe.c
//   x86_64-w64-mingw32-gcc -O0 -o crt_m1c_64.exe crt_m1c_probe.c
//   scp -4 crt_m1c_32.exe crt_m1c_64.exe winoracle:C:/vprobe/
//   ssh -4 winoracle 'C:\vprobe\crt_m1c_32.exe' > crt_m1c_probe32.expected
//   ssh -4 winoracle 'C:\vprobe\crt_m1c_64.exe' > crt_m1c_probe64.expected
//   python3 gen_crt_m1c_oracle.py   (writes ../crt_m1c_oracle.inc and
//                                   src/winapi/msvcrt/io/crt_getch_table.inc)
//
// Children (the probe re-run with arguments) cover what needs a process of
// its own: redirected standard streams, the exec family, and a process with
// no console. Scratch files live in C:\vprobe\m1c_tmp, removed at the end.
//
// Rows (tab-separated; numbers hex; dll 0 = msvcrt.dll, 1 = ucrtbase.dll):
//   b <sizeof(void*)>
//   e <dll> <name> <1 exported | 0 not>
//   r <dll> <fn> <case> <a0> <a1> <a2> <s0 hex|-> <ret> <errno> <iph> <out hex|->
//     errno is preset to 1234 (so 1234 = untouched); iph = handler calls.
//     a0..a2 and s0 are the inputs as listed per function below; out is
//     the observable output (buffer bytes, file bytes, ...).
//   O <dll> <case> <exit code> <bytes>   a child "o" wrote to its redirected
//     stdout/stderr; exit code = ret & 0xffff | (errno & 0xff) << 16 | iph << 24
//   G <dll> <case> <exit code>           a child "g" read stdin (its r row follows)
//   N <dll> <exit code>                  a child "n" with no console (r rows follow)
//   Y <dll> <case> <exit code>           a child "x" called an _exec function;
//   X <dll> <case> <ret> <errno> <iph>   ... which returned (then exit 0x55)
//   C <hex> / V <hex>                    command line / environment block of a
//     probe started by the next _spawnv row
//   k <dll> <fn> <state> <vk from> <codes...>   console key translation
//     one entry per vk: 4 hex digits b1b2 (b2 00 when one byte), 7e7e when
//     the record was skipped, ffff when the read blocked (the console host
//     held it). state: 0 none, 1 shift, 2 ctrl, 3 alt (left); +4 ENHANCED_KEY.
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <sys/stat.h>

#define TMPDIR "C:\\vprobe\\m1c_tmp"

typedef void (__cdecl *IPH)(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t);
typedef IPH (__cdecl *SetIPH)(IPH);
typedef int* (__cdecl *ErrnoFn)(void);
typedef uintptr_t (__cdecl *F0)(void);
typedef uintptr_t (__cdecl *F1)(uintptr_t);
typedef uintptr_t (__cdecl *F2)(uintptr_t, uintptr_t);
typedef uintptr_t (__cdecl *F3)(uintptr_t, uintptr_t, uintptr_t);
typedef uintptr_t (__cdecl *F4)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef uintptr_t (__cdecl *F5)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef uintptr_t (__cdecl *F6)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef uintptr_t (__cdecl *F7)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef int (__cdecl *Chsize)(int, long long);

static HANDLE out;
static HMODULE dll;
static unsigned dll_index;
static ErrnoFn err;
static unsigned iph_calls;
static char self_path[MAX_PATH];
static const char* const dll_names[] = {"msvcrt.dll", "ucrtbase.dll"};

static void put(const char* s) { DWORD n; WriteFile(out, s, lstrlenA(s), &n, 0); }
static void hex(uint64_t n) { char b[17]; int i = 16; b[i] = 0; do { b[--i] = "0123456789abcdef"[n & 15]; n >>= 4; } while (n); put(b + i); }
static void tab(uint64_t n) { put("\t"); hex(n); }
static void hexbytes(const void* p, size_t n) {
    char b[3]; size_t i; const unsigned char* c = (const unsigned char*)p;
    put("\t");
    if (!p || n == 0) { put("-"); return; }
    for (i = 0; i < n; ++i) { b[0] = "0123456789abcdef"[c[i] >> 4]; b[1] = "0123456789abcdef"[c[i] & 15]; b[2] = 0; put(b); }
}
static void __cdecl handler(const wchar_t* e, const wchar_t* f, const wchar_t* fi, unsigned l, uintptr_t r) {
    (void)e; (void)f; (void)fi; (void)l; (void)r; ++iph_calls;
}
static void reset(void) { iph_calls = 0; *err() = 0x1234; }
static FARPROC fn(const char* name) { return GetProcAddress(dll, name); }

// One r row. s0: input string bytes (n0 bytes, NULL = "-"); o: output bytes.
static void row(const char* name, unsigned c, uint64_t a0, uint64_t a1, uint64_t a2,
                const void* s0, size_t n0, uint64_t ret, const void* o, size_t on) {
    put("r"); tab(dll_index); put("\t"); put(name); tab(c); tab(a0); tab(a1); tab(a2);
    hexbytes(s0, n0); tab(ret); tab((unsigned)*err()); tab(iph_calls); hexbytes(o, on); put("\n");
}

static void open_dll(unsigned index) {
    SetIPH set;
    dll_index = index;
    dll = LoadLibraryA(dll_names[index]);
    err = (ErrnoFn)GetProcAddress(dll, "_errno");
    set = (SetIPH)GetProcAddress(dll, "_set_invalid_parameter_handler");
    if (set) set(handler);
}

static const char* const names[] = {
    "_free_locale", "__lconv_init", "_isctype_l", "isleadbyte", "_isleadbyte_l",
    "_toupper", "_tolower", "_toupper_l", "_tolower_l", "_towupper_l", "_towlower_l",
    "_ctime32", "_wctime32", "_ctime32_s", "_ctime64_s", "_wctime32_s", "_wctime64_s", "ctime", "_ctime64", "_wctime64", "_wctime",
    "_strdate", "_strtime", "_wstrdate", "_wstrtime", "_strdate_s", "_strtime_s", "_wstrdate_s", "_wstrtime_s",
    "_utime32", "_utime64", "_wutime32", "_wutime64", "_futime32", "_futime64", "_utime", "_wutime", "_futime", "utime",
    "_getch", "_getche", "_getwch", "_getwche", "_kbhit", "_ungetch", "_ungetwch", "_putwch",
    "getchar", "getwchar", "putc", "putwchar", "fputws", "fgetws", "_putws", "_fgetwchar", "_fputwchar", "perror", "_wperror",
    "_strerror", "_wcserror", "_wcserror_s", "__wcserror", "__wcserror_s",
    "_ltoa_s", "_ultoa_s", "_ltow_s", "_ultow_s", "_ltow",
    "_mbsicmp", "_mbsnicmp", "_mbsnbicmp", "_mbslen",
    "_execl", "_execle", "_execlp", "_execlpe", "_execv", "_execve", "_execvp", "_execvpe",
    "_spawnl", "_spawnle", "_spawnlp", "_spawnlpe", "_spawnv", "_spawnve", "_spawnvp", "_spawnvpe", "_cwait",
    "_tempnam", "_wtempnam", "_chsize_s", "__unDNameEx", "_abnormal_termination",
};

static void run_exports(void) {
    size_t i;
    for (i = 0; i < sizeof names / sizeof names[0]; ++i) {
        put("e"); tab(dll_index); put("\t"); put(names[i]); tab(fn(names[i]) != 0); put("\n");
    }
}

static uintptr_t c_locale(void) {
    F2 create = (F2)fn("_create_locale");
    return create ? create(0 /*LC_ALL*/, (uintptr_t)"C") : 0;
}

// ---- locale / ctype -----------------------------------------------------------

static void table_row(const char* name, int kind, int from, int count, unsigned mask, unsigned loc_kind, uintptr_t loc) {
    FARPROC p = fn(name);
    unsigned short* v;
    int i;
    if (!p) return;
    v = (unsigned short*)malloc((size_t)count * 2);
    for (i = 0; i < count; ++i) {
        uintptr_t c = (uintptr_t)(intptr_t)(from + i), r = 0;
        if (kind == 1) r = ((F1)p)(c);
        else if (kind == 2) r = ((F2)p)(c, loc);
        else r = ((F3)p)(c, mask, loc);
        v[i] = (unsigned short)(((r & 0xff) << 8) | ((r >> 8) & 0xff));  // big-endian hex
    }
    reset();
    row(name, (unsigned)count, (uint64_t)(int64_t)from, mask, loc_kind, 0, 0, 0, v, (size_t)count * 2);
    free(v);
}

static void run_locale(void) {
    static const unsigned masks[] = {0x1, 0x2, 0x4, 0x8, 0x10, 0x20, 0x40, 0x80, 0x100, 0x8000, 0x103, 0x1ff, 0xffff};
    uintptr_t loc = c_locale();
    size_t i;
    unsigned lk;
    F1 freel = (F1)fn("_free_locale");
    F0 lconv = (F0)fn("__lconv_init");
    for (lk = 0; lk < 2; ++lk) {
        uintptr_t l = lk ? loc : 0;
        for (i = 0; i < sizeof masks / sizeof masks[0]; ++i) table_row("_isctype_l", 3, -1, 257, masks[i], lk, l);
        table_row("_isleadbyte_l", 2, -1, 258, 0, lk, l);
        table_row("_toupper_l", 2, -1, 258, 0, lk, l);
        table_row("_tolower_l", 2, -1, 258, 0, lk, l);
        table_row("_towupper_l", 2, 0, 0x300, 0, lk, l);
        table_row("_towupper_l", 2, 0xff00, 0x100, 0, lk, l);
        table_row("_towlower_l", 2, 0, 0x300, 0, lk, l);
        table_row("_towlower_l", 2, 0xff00, 0x100, 0, lk, l);
    }
    // Arguments outside -1..255: the low byte through the ANSI code page.
    table_row("_isctype_l", 3, 0x100, 256, 0x1ff, 1, loc);
    table_row("_toupper_l", 2, 0x100, 256, 0, 1, loc);
    table_row("_tolower_l", 2, 0x100, 256, 0, 1, loc);
    table_row("isleadbyte", 1, -1, 258, 0, 0, 0);
    table_row("_toupper", 1, -1, 258, 0, 0, 0);
    table_row("_tolower", 1, -1, 258, 0, 0, 0);
    // Out-of-range ctype arguments (no table index).
    {
        static const int odd[] = {-2, -128, -129, 256, 0x100 + 'a', 0x7fff, 0x10061};
        for (i = 0; i < sizeof odd / sizeof odd[0]; ++i) {
            table_row("_isctype_l", 3, odd[i], 1, 0x1ff, 1, loc);
            table_row("_toupper_l", 2, odd[i], 1, 0, 1, loc);
            table_row("_tolower_l", 2, odd[i], 1, 0, 1, loc);
            table_row("_isleadbyte_l", 2, odd[i], 1, 0, 1, loc);
            table_row("isleadbyte", 1, odd[i], 1, 0, 0, 0);
            table_row("_toupper", 1, odd[i], 1, 0, 0, 0);
            table_row("_tolower", 1, odd[i], 1, 0, 0, 0);
        }
    }
    if (lconv) { reset(); row("__lconv_init", 0, 0, 0, 0, 0, 0, lconv(), 0, 0); }
    if (freel) {
        reset(); freel(0); row("_free_locale", 0, 0, 0, 0, 0, 0, 0, 0, 0);
        reset(); freel(loc); row("_free_locale", 1, 1, 0, 0, 0, 0, 0, 0, 0);
    }
}

// ---- time -----------------------------------------------------------------------

static size_t wlen_bytes(const wchar_t* s) { size_t n = 0; while (s[n]) ++n; return (n + 1) * 2; }

static void mask_digits(unsigned char* b, size_t n, size_t unit) {
    size_t i;
    for (i = 0; i < n; i += unit) if (b[i] >= '0' && b[i] <= '9' && (unit == 1 || b[i + 1] == 0)) b[i] = '9';
}

static void run_time(void) {
    static const int32_t t32[] = {0, 1, 86400 * 365, 1700000000, 0x7fffffff, -1, -86400, 28800, 25200, 25199, 1710064800, 1730624400, 0x7fffd27f, 0x7fffd280};
    static const int64_t t64[] = {0, 1700000000, 0x7fffffffLL, 0x80000000LL, 32535215999LL, 32535244799LL, 32535244800LL, -1, -43200, -43201, 1LL << 40, 0x793582affLL, 0x793582b00LL};
    static const struct { unsigned flags; unsigned size; } scases[] = {
        {1, 0}, {1, 26}, {0, 0}, {0, 1}, {0, 25}, {0, 26}, {0, 30}, {2, 26}, {4, 26}};
    unsigned char buf[64];
    size_t i, k;
    F1 putenv_ = (F1)fn("_putenv");
    F0 tzset_ = (F0)fn("_tzset");
    if (putenv_) putenv_((uintptr_t)"TZ=PST8PDT");
    if (tzset_) tzset_();
    for (k = 0; k < 2; ++k) {
        const char* name = k ? "_wctime32" : "_ctime32";
        F1 p = (F1)fn(name);
        if (!p) continue;
        for (i = 0; i <= sizeof t32 / sizeof t32[0]; ++i) {
            int32_t v = i < sizeof t32 / sizeof t32[0] ? t32[i] : 0;
            uintptr_t r;
            reset();
            r = p(i < sizeof t32 / sizeof t32[0] ? (uintptr_t)&v : 0);
            row(name, (unsigned)i, (uint64_t)(int64_t)v, i == sizeof t32 / sizeof t32[0], 0, 0, 0, r != 0,
                (void*)r, r ? (k ? wlen_bytes((wchar_t*)r) : strlen((char*)r) + 1) : 0);
        }
    }
    for (k = 0; k < 4; ++k) {
        static const char* const n64[] = {"_ctime64", "_wctime64", "ctime", "_wctime"};
        F1 p = (F1)fn(n64[k]);
        int wide = k == 1 || k == 3;
        if (!p) continue;
        for (i = 0; i <= sizeof t64 / sizeof t64[0]; ++i) {
            int64_t v = i < sizeof t64 / sizeof t64[0] ? t64[i] : 0;
            uintptr_t r;
            reset();
            r = p(i < sizeof t64 / sizeof t64[0] ? (uintptr_t)&v : 0);
            row(n64[k], (unsigned)i, (uint64_t)v, i == sizeof t64 / sizeof t64[0], 0, 0, 0, r != 0,
                (void*)r, r ? (wide ? wlen_bytes((wchar_t*)r) : strlen((char*)r) + 1) : 0);
        }
    }
    // _ctime32_s / _ctime64_s / _wctime32_s: flags bit0 buffer NULL, bit1
    // time pointer NULL, bit2 time -1. Buffer prefilled 5e.
    for (k = 0; k < 4; ++k) {
        static const char* const ns[] = {"_ctime32_s", "_ctime64_s", "_wctime32_s", "_wctime64_s"};
        F3 p = (F3)fn(ns[k]);
        size_t unit = k >= 2 ? 2 : 1;
        if (!p) continue;
        for (i = 0; i < sizeof scases / sizeof scases[0]; ++i) {
            int64_t v64 = (scases[i].flags & 4) ? -1 : 1700000000;
            int32_t v32 = (int32_t)v64;
            uintptr_t tp = (scases[i].flags & 2) ? 0 : ((k & 1) ? (uintptr_t)&v64 : (uintptr_t)&v32);
            uintptr_t r;
            memset(buf, 0x5e, sizeof buf);
            reset();
            r = p((scases[i].flags & 1) ? 0 : (uintptr_t)buf, scases[i].size, tp);
            row(ns[k], (unsigned)i, scases[i].flags, scases[i].size, 0, 0, 0, (unsigned)r, buf, 30 * unit);
        }
    }
    // _strdate/_strtime and the wide forms: digits masked to '9'.
    for (k = 0; k < 4; ++k) {
        static const char* const nd[] = {"_strdate", "_strtime", "_wstrdate", "_wstrtime"};
        F1 p = (F1)fn(nd[k]);
        size_t unit = k >= 2 ? 2 : 1;
        uintptr_t r;
        if (!p) continue;
        memset(buf, 0x5e, sizeof buf);
        reset();
        r = p((uintptr_t)buf);
        mask_digits(buf, 12 * unit, unit);
        row(nd[k], 0, 1, 0, 0, 0, 0, r == (uintptr_t)buf, buf, 12 * unit);
        reset();
        r = p(0);
        row(nd[k], 1, 0, 0, 0, 0, 0, r, 0, 0);
    }
    for (k = 0; k < 4; ++k) {
        static const char* const nd[] = {"_strdate_s", "_strtime_s", "_wstrdate_s", "_wstrtime_s"};
        static const struct { unsigned null_buf, size; } c[] = {{1, 9}, {1, 0}, {0, 0}, {0, 1}, {0, 8}, {0, 9}, {0, 20}};
        F2 p = (F2)fn(nd[k]);
        size_t unit = k >= 2 ? 2 : 1;
        if (!p) continue;
        for (i = 0; i < sizeof c / sizeof c[0]; ++i) {
            uintptr_t r;
            memset(buf, 0x5e, sizeof buf);
            reset();
            r = p(c[i].null_buf ? 0 : (uintptr_t)buf, c[i].size);
            mask_digits(buf, 12 * unit, unit);
            row(nd[k], (unsigned)i, c[i].null_buf, c[i].size, 0, 0, 0, (unsigned)r, buf, 12 * unit);
        }
    }
}

// ---- utime ----------------------------------------------------------------------

static int64_t file_time_unix(const FILETIME* ft) {
    uint64_t v = ((uint64_t)ft->dwHighDateTime << 32) | ft->dwLowDateTime;
    return (int64_t)(v / 10000000ULL) - 11644473600LL;
}
static void make_file(const char* path, const char* text, DWORD attrs) {
    HANDLE h;
    DWORD n;
    SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
    h = CreateFileA(path, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    WriteFile(h, text, lstrlenA(text), &n, 0);
    CloseHandle(h);
    if (attrs) SetFileAttributesA(path, attrs);
}
// out: atime, mtime (unix seconds, i64 little endian) and whether mtime is
// within 120 s of now.
static void file_times(const char* path, unsigned char* o) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    int64_t a = -1, m = -1, now;
    FILETIME fnow;
    GetSystemTimeAsFileTime(&fnow);
    now = file_time_unix(&fnow);
    if (GetFileAttributesExA(path, GetFileExInfoStandard, &d)) {
        a = file_time_unix(&d.ftLastAccessTime);
        m = file_time_unix(&d.ftLastWriteTime);
    }
    memcpy(o, &a, 8);
    memcpy(o + 8, &m, 8);
    o[16] = (unsigned char)(m >= now - 120 && m <= now + 120);
}

// Path cases: 0 file, 1 missing file, 2 directory, 3 read-only file, 4 NULL path.
static const char* utime_path(unsigned c) {
    switch (c) {
    case 0: return TMPDIR "\\u.txt";
    case 1: return TMPDIR "\\missing.txt";
    case 2: return TMPDIR;
    case 3: return TMPDIR "\\ro.txt";
    default: return 0;
    }
}

static void run_utime(void) {
    // Times cases: 0 NULL (now), 1 {1000000000, 1100000000}, 2 actime -1,
    // 3 modtime -1, 4 {0, 0}, 5 {0x7fffffff + 1 as 64-bit, ...} (64 only),
    // 6 a 16-byte buffer {1000000000, 0, 1100000000, 0} as u32 words, which
    // reads differently as 32- and 64-bit time_t (for the legacy names).
    static const char* const names_u[] = {"_utime32", "_utime64", "_wutime32", "_wutime64", "_utime", "_wutime", "utime"};
    static const int widths[] = {32, 64, 32, 64, 0, 0, 0};
    static const int wides[] = {0, 0, 1, 1, 0, 1, 0};
    size_t k;
    unsigned pc, tc;
    unsigned char o[17];
    for (k = 0; k < sizeof names_u / sizeof names_u[0]; ++k) {
        F2 p = (F2)fn(names_u[k]);
        if (!p) continue;
        for (pc = 0; pc < 5; ++pc) {
            for (tc = 0; tc < 7; ++tc) {
                uint32_t words[4] = {0, 0, 0, 0};
                const char* path = utime_path(pc);
                wchar_t wpath[MAX_PATH];
                uintptr_t r, times;
                if (widths[k] == 0 && tc != 0 && tc != 6) continue;
                if (widths[k] != 0 && tc == 6) continue;
                if (pc != 0 && tc > 1) continue;
                if (tc == 5 && widths[k] != 64) continue;
                make_file(TMPDIR "\\u.txt", "utime", 0);
                make_file(TMPDIR "\\ro.txt", "ro", FILE_ATTRIBUTE_READONLY);
                {   // a known starting point
                    HANDLE h = CreateFileA(TMPDIR "\\u.txt", FILE_WRITE_ATTRIBUTES, 7, 0, OPEN_EXISTING, 0, 0);
                    FILETIME ft; uint64_t v = (946684800ULL + 11644473600ULL) * 10000000ULL;
                    ft.dwLowDateTime = (DWORD)v; ft.dwHighDateTime = (DWORD)(v >> 32);
                    SetFileTime(h, 0, &ft, &ft); CloseHandle(h);
                }
                if (widths[k] == 64) {
                    int64_t* t = (int64_t*)words;
                    if (tc == 1) { t[0] = 1000000000; t[1] = 1100000000; }
                    if (tc == 2) { t[0] = -1; t[1] = 1100000000; }
                    if (tc == 3) { t[0] = 1000000000; t[1] = -1; }
                    if (tc == 5) { t[0] = 0x80000000LL; t[1] = 4102444800LL; }
                } else {
                    int32_t* t = (int32_t*)words;
                    if (tc == 1) { t[0] = 1000000000; t[1] = 1100000000; }
                    if (tc == 2) { t[0] = -1; t[1] = 1100000000; }
                    if (tc == 3) { t[0] = 1000000000; t[1] = -1; }
                    if (tc == 6) { words[0] = 1000000000; words[2] = 1100000000; }
                }
                times = tc == 0 ? 0 : (uintptr_t)words;
                if (path) MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, MAX_PATH);
                reset();
                r = p(path ? (wides[k] ? (uintptr_t)wpath : (uintptr_t)path) : 0, times);
                file_times(pc == 3 ? TMPDIR "\\ro.txt" : TMPDIR "\\u.txt", o);
                row(names_u[k], pc * 16 + tc, pc, tc, 0, path, path ? strlen(path) + 1 : 0, (unsigned)r, o, 17);
            }
        }
    }
    {
        static const char* const names_f[] = {"_futime32", "_futime64", "_futime"};
        static const int fw[] = {32, 64, 0};
        F3 open_ = (F3)fn("_open");
        F1 close_ = (F1)fn("_close");
        for (k = 0; k < 3; ++k) {
            F2 p = (F2)fn(names_f[k]);
            if (!p) continue;
            // fd cases: 0 _O_RDWR, 1 _O_RDONLY, 2 fd -1, 3 fd 999 (closed);
            // times as above (1 known, 0 now, 6 the u32-word buffer).
            for (pc = 0; pc < 4; ++pc) {
                for (tc = 0; tc < 7; ++tc) {
                    uint32_t words[4] = {0, 0, 0, 0};
                    int fd;
                    uintptr_t r;
                    const unsigned times_case = fw[k] == 0 ? 6u : 1u;
                    if (tc != 0 && tc != times_case) continue;
                    if (pc >= 2 && tc != times_case) continue;
                    make_file(TMPDIR "\\u.txt", "utime", 0);
                    if (fw[k] == 64) { int64_t* t = (int64_t*)words; t[0] = 1000000000; t[1] = 1100000000; }
                    else if (fw[k] == 32) { int32_t* t = (int32_t*)words; t[0] = 1000000000; t[1] = 1100000000; }
                    else { words[0] = 1000000000; words[2] = 1100000000; }
                    fd = pc == 0 ? (int)open_((uintptr_t)(TMPDIR "\\u.txt"), _O_RDWR, 0)
                       : pc == 1 ? (int)open_((uintptr_t)(TMPDIR "\\u.txt"), _O_RDONLY, 0)
                       : pc == 2 ? -1 : 999;
                    reset();
                    r = p((uintptr_t)(intptr_t)fd, tc == 0 ? 0 : (uintptr_t)words);
                    if (pc < 2) close_((uintptr_t)fd);
                    file_times(TMPDIR "\\u.txt", o);
                    row(names_f[k], pc * 16 + tc, pc, tc, 0, 0, 0, (unsigned)r, o, 17);
                }
            }
        }
    }
    SetFileAttributesA(TMPDIR "\\ro.txt", FILE_ATTRIBUTE_NORMAL);
    DeleteFileA(TMPDIR "\\ro.txt");
    DeleteFileA(TMPDIR "\\u.txt");
}

// ---- console input ----------------------------------------------------------------

static HANDLE conin;
static void inject(WORD vk, WORD scan, WCHAR ch, DWORD state, BOOL down) {
    INPUT_RECORD r;
    DWORD n;
    memset(&r, 0, sizeof r);
    r.EventType = KEY_EVENT;
    r.Event.KeyEvent.bKeyDown = down;
    r.Event.KeyEvent.wRepeatCount = 1;
    r.Event.KeyEvent.wVirtualKeyCode = vk;
    r.Event.KeyEvent.wVirtualScanCode = scan;
    r.Event.KeyEvent.uChar.UnicodeChar = ch;
    r.Event.KeyEvent.dwControlKeyState = state;
    WriteConsoleInputW(conin, &r, 1, &n);
}
static void inject_focus(void) {
    INPUT_RECORD r;
    DWORD n;
    memset(&r, 0, sizeof r);
    r.EventType = FOCUS_EVENT;
    r.Event.FocusEvent.bSetFocus = TRUE;
    WriteConsoleInputW(conin, &r, 1, &n);
}

// A read that blocks (no record it accepts is queued) is unblocked by this
// watchdog, which queues sentinel '~' keys after 1.5 s and counts it.
static volatile LONG waiting, fired;
static DWORD WINAPI watchdog(void* unused) {
    (void)unused;
    for (;;) {
        LONG seen = waiting;
        Sleep(1500);
        if (seen && seen == waiting) {
            int i;
            InterlockedIncrement(&fired);
            for (i = 0; i < 3; ++i) inject('0', 0x0b, '~', 0, TRUE);
        }
    }
    return 0;
}
static uintptr_t guarded(F0 get) {
    static LONG ticket;
    uintptr_t r;
    waiting = InterlockedIncrement(&ticket);
    r = get();
    waiting = 0;
    return r;
}

static void run_console(void) {
    static const DWORD states[] = {0, SHIFT_PRESSED, LEFT_CTRL_PRESSED, LEFT_ALT_PRESSED,
                                  ENHANCED_KEY, ENHANCED_KEY | SHIFT_PRESSED, ENHANCED_KEY | LEFT_CTRL_PRESSED, ENHANCED_KEY | LEFT_ALT_PRESSED};
    static const char* const gnames[] = {"_getch", "_getwch"};
    unsigned g, s, vk;
    F0 kbhit = (F0)fn("_kbhit");
    F1 ungetch = (F1)fn("_ungetch");
    F1 ungetwch = (F1)fn("_ungetwch");
    F1 putwch = (F1)fn("_putwch");
    static HANDLE dog;
    if (!dog) dog = CreateThread(0, 0, watchdog, 0, 0, 0);
    FlushConsoleInputBuffer(conin);
    for (g = 0; g < 2; ++g) {
        F0 get = (F0)fn(gnames[g]);
        if (!get) continue;
        for (s = 0; s < 8; ++s) {
            put("k"); tab(dll_index); put("\t"); put(gnames[g]); tab(s); tab(1); put("\t");
            for (vk = 1; vk < 0xff; ++vk) {
                unsigned b1, b2 = 0;
                char t[5];
                LONG before = fired;
                FlushConsoleInputBuffer(conin);
                inject((WORD)vk, (WORD)MapVirtualKeyA(vk, 0), 0, states[s], TRUE);
                inject('0', 0x0b, '~', 0, TRUE);
                b1 = (unsigned)guarded(get) & 0xffff;
                if (b1 == '~') { b1 = 0x7e; b2 = 0x7e; }
                else {
                    int sentinel_left = 1;
                    if (b1 == 0 || b1 == 0xe0) { b2 = (unsigned)guarded(get) & 0xffff; if (b2 == '~') sentinel_left = 0; }
                    if (sentinel_left) (void)guarded(get);
                }
                if (fired != before) { b1 = 0xff; b2 = 0xff; }
                t[0] = "0123456789abcdef"[(b1 >> 4) & 15]; t[1] = "0123456789abcdef"[b1 & 15];
                t[2] = "0123456789abcdef"[(b2 >> 4) & 15]; t[3] = "0123456789abcdef"[b2 & 15]; t[4] = 0;
                put(t);
            }
            put("\n");
        }
    }
    // Sequences: c = case; out = the values returned, u32 LE each.
    {
        static const char* const seqn[] = {"_getch", "_getwch", "_getche", "_getwche"};
        for (g = 0; g < 4; ++g) {
            F0 get = (F0)fn(seqn[g]);
            unsigned c;
            if (!get) continue;
            for (c = 0; c < 8; ++c) {
                uint32_t v[8];
                unsigned n = 0;
                FlushConsoleInputBuffer(conin);
                reset();
                switch (c) {
                case 0: inject('A', 0x1e, 'a', 0, TRUE); v[n++] = (uint32_t)guarded(get); break;
                case 1: inject('A', 0x1e, 'a', 0, FALSE); inject_focus(); inject('B', 0x30, 'b', 0, TRUE); v[n++] = (uint32_t)guarded(get); break;
                case 2: inject('A', 0x1e, 0xe9, 0, TRUE); inject('0', 0x0b, '~', 0, TRUE); v[n++] = (uint32_t)guarded(get); break;   // e-acute
                case 3: inject('A', 0x1e, 0x3a9, 0, TRUE); inject('B', 0x30, 'b', 0, TRUE); inject('0', 0x0b, '~', 0, TRUE); v[n++] = (uint32_t)guarded(get); v[n++] = (uint32_t)guarded(get); break;  // Omega
                case 4: inject('A', 0x1e, 'a', LEFT_ALT_PRESSED, TRUE); inject('B', 0x30, 'b', 0, TRUE); inject('0', 0x0b, '~', 0, TRUE); v[n++] = (uint32_t)guarded(get); v[n++] = (uint32_t)guarded(get); break;
                case 5: inject('A', 0x1e, 0x01, LEFT_CTRL_PRESSED, TRUE); inject('0', 0x0b, '~', 0, TRUE); v[n++] = (uint32_t)guarded(get); break;
                case 6: { INPUT_RECORD r; DWORD w; memset(&r, 0, sizeof r); r.EventType = KEY_EVENT; r.Event.KeyEvent.bKeyDown = TRUE;
                          r.Event.KeyEvent.wRepeatCount = 3; r.Event.KeyEvent.wVirtualKeyCode = 'A'; r.Event.KeyEvent.uChar.UnicodeChar = 'a';
                          WriteConsoleInputW(conin, &r, 1, &w); inject('B', 0x30, 'b', 0, TRUE); inject('0', 0x0b, '~', 0, TRUE);
                          v[n++] = (uint32_t)guarded(get); v[n++] = (uint32_t)guarded(get); break; }
                case 7: inject(VK_LEFT, 0x4b, 0, ENHANCED_KEY, TRUE); inject(VK_LEFT, 0x4b, 0, 0, TRUE);
                        inject('0', 0x0b, '~', 0, TRUE); inject('0', 0x0b, '~', 0, TRUE); inject('0', 0x0b, '~', 0, TRUE);
                        v[n++] = (uint32_t)guarded(get); v[n++] = (uint32_t)guarded(get); v[n++] = (uint32_t)guarded(get); v[n++] = (uint32_t)guarded(get); break;
                }
                row(seqn[g], c, 0, 0, 0, 0, 0, n, v, n * 4);
            }
        }
    }
    if (kbhit) {
        unsigned c;
        for (c = 0; c < 6; ++c) {
            uintptr_t r;
            DWORD pending = 0;
            FlushConsoleInputBuffer(conin);
            if (c == 1) inject('A', 0x1e, 'a', 0, TRUE);
            if (c == 2) inject('A', 0x1e, 'a', 0, FALSE);
            if (c == 3) inject_focus();
            if (c == 4) inject(VK_SHIFT, 0x2a, 0, SHIFT_PRESSED, TRUE);
            if (c == 5) inject(VK_F1, 0x3b, 0, 0, TRUE);
            reset();
            r = kbhit();
            GetNumberOfConsoleInputEvents(conin, &pending);
            row("_kbhit", c, 0, 0, 0, 0, 0, r, &pending, 4);
        }
    }
    {
        static const char* const un[] = {"_ungetch", "_ungetwch"};
        static const char* const gn[] = {"_getch", "_getwch"};
        for (g = 0; g < 2; ++g) {
            F1 u = (F1)fn(un[g]);
            F0 get = (F0)fn(gn[g]);
            F0 kb = kbhit;
            static const uintptr_t vals[] = {'x', 0x1e9, (uintptr_t)-1, 0xffff, 0};
            unsigned c;
            if (!u || !get) continue;
            {   // three push-backs, then three reads (sentinels behind)
                uint32_t v[6];
                FlushConsoleInputBuffer(conin);
                inject('0', 0x0b, '~', 0, TRUE); inject('0', 0x0b, '~', 0, TRUE); inject('0', 0x0b, '~', 0, TRUE);
                reset();
                v[0] = (uint32_t)u('x'); v[1] = (uint32_t)u('y'); v[2] = (uint32_t)u('z');
                v[3] = (uint32_t)guarded(get); v[4] = (uint32_t)guarded(get); v[5] = (uint32_t)guarded(get);
                row(un[g], 32, 'x', 0, 0, 0, 0, v[0], v, 24);
            }
            for (c = 0; c < 5; ++c) {
                uint32_t v[4];
                FlushConsoleInputBuffer(conin);
                inject('B', 0x30, 'b', 0, TRUE);
                reset();
                v[0] = (uint32_t)u(vals[c]);
                v[1] = (uint32_t)u('y');           // a second push-back
                v[2] = (uint32_t)(kb ? kb() : 0);
                v[3] = (uint32_t)guarded(get);
                row(un[g], c, vals[c], 0, 0, 0, 0, v[0], v, 16);
                FlushConsoleInputBuffer(conin);
                inject('C', 0x2e, 'c', 0, TRUE);
                v[0] = (uint32_t)guarded(get);
                row(un[g], c + 16, vals[c], 0, 0, 0, 0, v[0], v, 4);
            }
        }
    }
    (void)ungetch; (void)ungetwch;
    if (putwch) {
        static const uintptr_t vals[] = {'Q', 0x3a9, 0xffff, 0x10041, '\n'};
        unsigned c;
        for (c = 0; c < 5; ++c) { uintptr_t r; reset(); r = putwch(vals[c]); row("_putwch", c, vals[c], 0, 0, 0, 0, r, 0, 0); }
        putwch('\r'); putwch('\n');
    }
    FlushConsoleInputBuffer(conin);
}

// ---- children -------------------------------------------------------------------------

// Run this probe with `args`; stdin from `in_path` (NULL: inherit), stdout
// and stderr to `out_path` (NULL: inherit). Returns the exit code; the file
// bytes are returned through *data (malloc'd).
static DWORD run_child(const char* args, const char* in_path, const char* out_path, DWORD flags,
                       unsigned char** data, size_t* len) {
    char cmd[1024];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    SECURITY_ATTRIBUTES sa = {sizeof sa, 0, TRUE};
    HANDLE hin = 0, hout = 0;
    DWORD code = 0xdead;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    lstrcpyA(cmd, "\"");
    lstrcatA(cmd, self_path);
    lstrcatA(cmd, "\" ");
    lstrcatA(cmd, args);
    if (in_path || out_path) {
        si.dwFlags = STARTF_USESTDHANDLES;
        hin = in_path ? CreateFileA(in_path, GENERIC_READ, FILE_SHARE_READ, &sa, OPEN_EXISTING, 0, 0)
                      : GetStdHandle(STD_INPUT_HANDLE);
        hout = out_path ? CreateFileA(out_path, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, 0)
                        : GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdInput = hin;
        si.hStdOutput = hout;
        si.hStdError = hout;
    }
    if (CreateProcessA(0, cmd, 0, 0, TRUE, flags, 0, 0, &si, &pi)) {
        if (WaitForSingleObject(pi.hProcess, 30000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 0xbad);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (in_path && hin) CloseHandle(hin);
    if (out_path && hout) CloseHandle(hout);
    if (data) {
        HANDLE h = CreateFileA(out_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
        DWORD size = GetFileSize(h, 0), n = 0;
        *data = (unsigned char*)malloc(size + 1);
        ReadFile(h, *data, size, &n, 0);
        *len = n;
        CloseHandle(h);
    }
    return code;
}

static void write_file(const char* path, const void* bytes, DWORD n) {
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
    DWORD w;
    WriteFile(h, bytes, n, &w, 0);
    CloseHandle(h);
}

// Child "o <dll> <case>": write one thing to stdout/stderr and report the
// return value/errno in the exit code (ret & 0xffff | errno << 16).
static int child_output(unsigned c) {
    F2 putc_ = (F2)fn("putc");
    F1 putwchar_ = (F1)fn("putwchar");
    F1 fputwchar_ = (F1)fn("_fputwchar");
    F1 putws_ = (F1)fn("_putws");
    F1 perror_ = (F1)fn("perror");
    F1 wperror_ = (F1)fn("_wperror");
    F2 fputws_ = (F2)fn("fputws");
    F1 iob = (F1)fn("__acrt_iob_func");
    uintptr_t so = 0, r = 0;
    if (iob) so = iob(1);
    else so = (uintptr_t)fn("_iob") + (sizeof(void*) == 8 ? 48 : 32);
    reset();
    switch (c) {
    case 0: if (!putc_) return 0xffff; r = putc_('A', so); putc_('\n', so); break;
    case 1: if (!putc_) return 0xffff; r = putc_(0x1e9, so); break;
    case 2: if (!putwchar_) return 0xffff; r = putwchar_('W'); putwchar_('\n'); break;
    case 3: if (!putwchar_) return 0xffff; r = putwchar_(0xe9); break;
    case 4: if (!putwchar_) return 0xffff; r = putwchar_(0x3a9); break;
    case 5: if (!fputwchar_) return 0xffff; r = fputwchar_('F'); break;
    case 6: if (!putws_) return 0xffff; r = putws_((uintptr_t)L"put\u00e9ws"); break;
    case 7: if (!putws_) return 0xffff; r = putws_((uintptr_t)L"om\u03a9ga"); break;
    case 8: if (!fputws_) return 0xffff; r = fputws_((uintptr_t)L"a\nb\u00e9", so); break;
    case 9: if (!fputws_) return 0xffff; r = fputws_((uintptr_t)L"x\u03a9y", so); break;
    case 10: if (!perror_) return 0xffff; *err() = 2; perror_((uintptr_t)"msg"); break;
    case 11: if (!perror_) return 0xffff; *err() = 2; perror_(0); break;
    case 12: if (!perror_) return 0xffff; *err() = 2; perror_((uintptr_t)""); break;
    case 13: if (!perror_) return 0xffff; *err() = 999; perror_((uintptr_t)"u"); break;
    case 14: if (!perror_) return 0xffff; *err() = 0; perror_((uintptr_t)"z"); break;
    case 15: if (!perror_) return 0xffff; *err() = 22; perror_((uintptr_t)"m\xe9"); break;
    case 16: if (!wperror_) return 0xffff; *err() = 13; wperror_((uintptr_t)L"wm"); break;
    case 17: if (!wperror_) return 0xffff; *err() = 13; wperror_(0); break;
    case 18: if (!wperror_) return 0xffff; *err() = 13; wperror_((uintptr_t)L"\u00e9\u03a9"); break;
    case 19: if (!putc_) return 0xffff; r = putc_('B', 0); break;
    case 20: if (!fputws_) return 0xffff; r = fputws_(0, so); break;
    case 21: if (!fputws_) return 0xffff; r = fputws_((uintptr_t)L"q", 0); break;
    }
    return (int)(((unsigned)r & 0xffff) | (((unsigned)*err() & 0xff) << 16) | ((iph_calls & 0x7f) << 24));
}

// Child "g <dll> <case>": read standard input. Prints its results as an r row.
static void child_input(unsigned c) {
    F0 getchar_ = (F0)fn("getchar");
    F0 getwchar_ = (F0)fn("getwchar");
    F0 fgetwchar_ = (F0)fn("_fgetwchar");
    F3 fgetws_ = (F3)fn("fgetws");
    F1 iob = (F1)fn("__acrt_iob_func");
    uintptr_t si = iob ? iob(0) : (uintptr_t)fn("_iob");
    uint32_t v[16];
    unsigned n = 0, i;
    wchar_t wb[16];
    const char* name = "getchar";
    reset();
    memset(wb, 0x5e, sizeof wb);
    switch (c) {
    case 0: if (getchar_) for (i = 0; i < 8; ++i) v[n++] = (uint32_t)getchar_(); break;
    case 1: name = "getwchar"; if (getwchar_) for (i = 0; i < 8; ++i) v[n++] = (uint32_t)getwchar_(); break;
    case 2: name = "_fgetwchar"; if (fgetwchar_) for (i = 0; i < 8; ++i) v[n++] = (uint32_t)fgetwchar_(); break;
    case 3: name = "fgetws"; if (fgetws_) { v[n++] = (uint32_t)(fgetws_((uintptr_t)wb, 4, si) == (uintptr_t)wb);
                                            v[n++] = (uint32_t)(fgetws_((uintptr_t)(wb + 4), 8, si) == (uintptr_t)(wb + 4));
                                            v[n++] = (uint32_t)(fgetws_((uintptr_t)(wb + 12), 4, si) == (uintptr_t)(wb + 12)); } break;
    case 4: name = "fgetws"; if (fgetws_) { v[n++] = (uint32_t)fgetws_(0, 4, si); v[n++] = (uint32_t)fgetws_((uintptr_t)wb, 0, si);
                                            v[n++] = (uint32_t)fgetws_((uintptr_t)wb, 4, 0); } break;
    }
    put("r"); tab(dll_index); put("\t"); put(name); tab(c); tab(0); tab(0); tab(0); hexbytes(0, 0);
    tab(n); tab((unsigned)*err()); tab(iph_calls);
    if (c == 3 || c == 4) { unsigned char o[64 + 32]; memcpy(o, v, n * 4); memcpy(o + n * 4, wb, sizeof wb); hexbytes(o, n * 4 + sizeof wb); }
    else hexbytes(v, n * 4);
    put("\n");
}

// Child "c": print the command line and the environment block this
// process got. Exit code 7.
static int child_cmdline(void) {
    char* cl = GetCommandLineA();
    char* env = GetEnvironmentStringsA();
    char* e = env;
    size_t n;
    while (*e) e += strlen(e) + 1;
    n = (size_t)(e - env);
    put("C\t"); hexbytes(cl, strlen(cl)); put("\n");
    put("V\t"); hexbytes(env, n); put("\n");
    return 7;
}

// Child "x <dll> <case>": call an _exec function. If it returns, print the
// result and exit 0x55.
static int child_exec(unsigned c) {
    char cmd[MAX_PATH];
    const char* argv[6];
    const char* envp[3] = {"M1C=exec", "PATH=C:\\Windows\\System32", 0};
    uintptr_t r = 0;
    GetSystemDirectoryA(cmd, MAX_PATH);
    lstrcatA(cmd, "\\cmd.exe");
    argv[0] = "cmd"; argv[1] = "/c"; argv[2] = "exit"; argv[3] = "5"; argv[4] = 0;
    reset();
    switch (c) {
    case 0: r = ((F2)fn("_execv"))((uintptr_t)cmd, (uintptr_t)argv); break;
    case 1: r = ((F2)fn("_execvp"))((uintptr_t)"cmd", (uintptr_t)argv); break;
    case 2: r = ((F3)fn("_execve"))((uintptr_t)cmd, (uintptr_t)argv, (uintptr_t)envp); break;
    case 3: r = ((F3)fn("_execvpe"))((uintptr_t)"cmd.exe", (uintptr_t)argv, (uintptr_t)envp); break;
    case 4: r = ((F6)fn("_execl"))((uintptr_t)cmd, (uintptr_t)"cmd", (uintptr_t)"/c", (uintptr_t)"exit", (uintptr_t)"6", 0); break;
    case 5: r = ((F6)fn("_execlp"))((uintptr_t)"cmd", (uintptr_t)"cmd", (uintptr_t)"/c", (uintptr_t)"exit", (uintptr_t)"6", 0); break;
    case 6: r = ((F7)fn("_execle"))((uintptr_t)cmd, (uintptr_t)"cmd", (uintptr_t)"/c", (uintptr_t)"exit", (uintptr_t)"6", 0, (uintptr_t)envp); break;
    case 7: r = ((F7)fn("_execlpe"))((uintptr_t)"cmd", (uintptr_t)"cmd", (uintptr_t)"/c", (uintptr_t)"exit", (uintptr_t)"6", 0, (uintptr_t)envp); break;
    case 8: r = ((F2)fn("_execv"))((uintptr_t)(TMPDIR "\\nope.exe"), (uintptr_t)argv); break;
    case 9: r = ((F2)fn("_execvp"))((uintptr_t)"m1c_nope", (uintptr_t)argv); break;
    case 10: r = ((F2)fn("_execv"))(0, (uintptr_t)argv); break;
    case 11: r = ((F2)fn("_execv"))((uintptr_t)cmd, 0); break;
    case 12: { const char* empty[1] = {0}; r = ((F2)fn("_execv"))((uintptr_t)cmd, (uintptr_t)empty); break; }
    case 13: { const char* empty[2] = {"", 0}; r = ((F2)fn("_execv"))((uintptr_t)cmd, (uintptr_t)empty); break; }
    case 14: r = ((F2)fn("_execv"))((uintptr_t)"", (uintptr_t)argv); break;
    }
    put("X"); tab(dll_index); tab(c); tab((uint64_t)(intptr_t)r); tab((unsigned)*err()); tab(iph_calls); put("\n");
    return 0x55;
}

static void run_children(void) {
    unsigned c;
    char args[64];
    unsigned char* data;
    size_t len;
    // Standard output / error writers.
    for (c = 0; c < 22; ++c) {
        DWORD code;
        wsprintfA(args, "o %u %u", dll_index, c);
        code = run_child(args, 0, TMPDIR "\\out.txt", 0, &data, &len);
        put("O"); tab(dll_index); tab(c); tab(code); hexbytes(data, len); put("\n");
        free(data);
    }
    // Standard input readers: "A<e9>\r\nB\x1a?" then EOF.
    write_file(TMPDIR "\\in.txt", "A\xe9\r\nB\r\rC", 9);
    for (c = 0; c < 5; ++c) {
        DWORD code;
        wsprintfA(args, "g %u %u", dll_index, c);
        code = run_child(args, TMPDIR "\\in.txt", TMPDIR "\\out.txt", 0, &data, &len);
        put("G"); tab(dll_index); tab(c); tab(code); put("\n");
        put((char*)(data[len] = 0, data));
        free(data);
    }
    // Console input with no console at all.
    {
        DWORD code;
        wsprintfA(args, "n %u", dll_index);
        code = run_child(args, 0, TMPDIR "\\out.txt", DETACHED_PROCESS, &data, &len);
        put("N"); tab(dll_index); tab(code); put("\n");
        put((char*)(data[len] = 0, data));
        free(data);
    }
    // exec in a child: the exit code a waiter sees, or the failure row.
    for (c = 0; c < 15; ++c) {
        DWORD code;
        wsprintfA(args, "x %u %u", dll_index, c);
        code = run_child(args, 0, TMPDIR "\\out.txt", 0, &data, &len);
        put("Y"); tab(dll_index); tab(c); tab(code); put("\n");
        put((char*)(data[len] = 0, data));
        free(data);
    }
}

static int child_noconsole(void) {
    F0 getch_ = (F0)fn("_getch");
    F0 getwch_ = (F0)fn("_getwch");
    F0 kbhit_ = (F0)fn("_kbhit");
    F1 putwch_ = (F1)fn("_putwch");
    F1 ungetch_ = (F1)fn("_ungetch");
    reset(); row("_kbhit", 100, 0, 0, 0, 0, 0, kbhit_(), 0, 0);
    reset(); row("_getch", 100, 0, 0, 0, 0, 0, getch_(), 0, 0);
    reset(); row("_getwch", 100, 0, 0, 0, 0, 0, getwch_(), 0, 0);
    reset(); row("_putwch", 100, 'a', 0, 0, 0, 0, putwch_('a'), 0, 0);
    reset(); row("_ungetch", 100, 'u', 0, 0, 0, 0, ungetch_('u'), 0, 0);
    reset(); row("_getch", 101, 0, 0, 0, 0, 0, getch_(), 0, 0);
    return 0;
}

// ---- spawn ------------------------------------------------------------------------------

static void run_spawn(void) {
    char cmd[MAX_PATH];
    const char* argv[8];
    const char* envp[3] = {"M1C=spawn", "PATH=C:\\Windows\\System32", 0};
    const char* cargv[8];
    unsigned c;
    GetSystemDirectoryA(cmd, MAX_PATH);
    lstrcatA(cmd, "\\cmd.exe");
    argv[0] = "cmd"; argv[1] = "/c"; argv[2] = "exit"; argv[3] = "7"; argv[4] = 0;
    cargv[0] = self_path; cargv[1] = "c"; cargv[2] = "a b"; cargv[3] = "q\"t"; cargv[4] = ""; cargv[5] = "tail\\"; cargv[6] = 0;
    for (c = 0; c < 26; ++c) {
        uintptr_t r = 0;
        int status = 0x5e5e;
        reset();
        switch (c) {
        case 0: r = ((F3)fn("_spawnv"))(0 /*_P_WAIT*/, (uintptr_t)cmd, (uintptr_t)argv); break;
        case 1: r = ((F3)fn("_spawnvp"))(0, (uintptr_t)"cmd", (uintptr_t)argv); break;
        case 2: r = ((F3)fn("_spawnvp"))(0, (uintptr_t)"cmd.exe", (uintptr_t)argv); break;
        case 3: r = ((F3)fn("_spawnv"))(0, (uintptr_t)"cmd", (uintptr_t)argv); break;          // no PATH search
        case 4: r = ((F3)fn("_spawnvp"))(0, (uintptr_t)"m1c_nope", (uintptr_t)argv); break;
        case 5: r = ((F3)fn("_spawnv"))(99, (uintptr_t)cmd, (uintptr_t)argv); break;
        case 6: r = ((F3)fn("_spawnv"))(0, 0, (uintptr_t)argv); break;
        case 7: r = ((F3)fn("_spawnv"))(0, (uintptr_t)cmd, 0); break;
        case 8: { const char* e[1] = {0}; r = ((F3)fn("_spawnv"))(0, (uintptr_t)cmd, (uintptr_t)e); break; }
        case 9: r = ((F3)fn("_spawnv"))(0, (uintptr_t)self_path, (uintptr_t)cargv); break;   // command line
        case 10: r = ((F4)fn("_spawnve"))(0, (uintptr_t)self_path, (uintptr_t)cargv, (uintptr_t)envp); break;
        case 11: r = ((F3)fn("_spawnv"))(1 /*_P_NOWAIT*/, (uintptr_t)cmd, (uintptr_t)argv);
                 if (r != (uintptr_t)-1) { uintptr_t w = ((F3)fn("_cwait"))((uintptr_t)&status, r, 0); r = (w == r) ? 0x600d : w; } break;
        case 12: r = ((F3)fn("_spawnv"))(4 /*_P_DETACH*/, (uintptr_t)cmd, (uintptr_t)argv); break;
        case 13: r = ((F3)fn("_spawnv"))(3 /*_P_NOWAITO*/, (uintptr_t)cmd, (uintptr_t)argv); break;
        case 14: r = ((F7)fn("_spawnl"))(0, (uintptr_t)cmd, (uintptr_t)"cmd", (uintptr_t)"/c", (uintptr_t)"exit", (uintptr_t)"8", 0); break;
        case 15: r = ((F7)fn("_spawnlp"))(0, (uintptr_t)"cmd", (uintptr_t)"cmd", (uintptr_t)"/c", (uintptr_t)"exit", (uintptr_t)"8", 0); break;
        case 16: { typedef uintptr_t (__cdecl *F8)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
                   r = ((F8)fn("_spawnle"))(0, (uintptr_t)cmd, (uintptr_t)"cmd", (uintptr_t)"/c", (uintptr_t)"exit", (uintptr_t)"9", 0, (uintptr_t)envp); break; }
        case 17: { typedef uintptr_t (__cdecl *F8)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
                   r = ((F8)fn("_spawnlpe"))(0, (uintptr_t)"cmd", (uintptr_t)"cmd", (uintptr_t)"/c", (uintptr_t)"exit", (uintptr_t)"9", 0, (uintptr_t)envp); break; }
        case 18: r = ((F4)fn("_spawnvpe"))(0, (uintptr_t)"cmd", (uintptr_t)argv, (uintptr_t)envp); break;
        case 19: r = ((F3)fn("_cwait"))((uintptr_t)&status, 0, 0); break;
        case 20: r = ((F3)fn("_cwait"))((uintptr_t)&status, (uintptr_t)GetCurrentThread(), 0); break;
        case 21: r = ((F3)fn("_spawnv"))(2 /*_P_OVERLAY*/ + 100, (uintptr_t)cmd, (uintptr_t)argv); break;
        case 22: r = ((F3)fn("_spawnv"))(0, (uintptr_t)(TMPDIR), (uintptr_t)argv); break;   // a directory
        case 23: r = ((F3)fn("_spawnv"))(0, (uintptr_t)(TMPDIR "\\in.txt"), (uintptr_t)argv); break;  // not an image
        case 24: { const char* a2[5] = {"notcmd", "/c", "exit", "4", 0}; r = ((F3)fn("_spawnvp"))(0, (uintptr_t)"cmd", (uintptr_t)a2); break; }
        case 25: r = ((F3)fn("_spawnv"))(0, (uintptr_t)"C:\\Windows\\System32\\cmd", (uintptr_t)argv); break;  // no extension
        }
        row("_spawnv", c, 0, 0, 0, 0, 0, (uint64_t)(intptr_t)r, &status, 4);
    }
}

// ---- strings ----------------------------------------------------------------------------

static void run_strings(void) {
    unsigned char buf[300];
    int e;
    uintptr_t r;
    F1 strerror_ = (F1)fn("_strerror");
    F1 wcserror = (F1)fn("_wcserror");
    F1 wcserror2 = (F1)fn("__wcserror");
    F3 wcserror_s = (F3)fn("_wcserror_s");
    F3 wcserror2_s = (F3)fn("__wcserror_s");
    static const int errs[] = {0, 1, 2, 13, 22, 34, 41, 42, 43, 80, 100, 141, -1, 200};
    size_t i;
    for (i = 0; i < sizeof errs / sizeof errs[0]; ++i) {
        e = errs[i];
        if (wcserror) { reset(); r = wcserror((uintptr_t)(intptr_t)e); row("_wcserror", (unsigned)i, (uint64_t)(int64_t)e, 0, 0, 0, 0, r != 0, (void*)r, r ? wlen_bytes((wchar_t*)r) : 0); }
        if (strerror_) {
            reset(); *err() = e; r = strerror_(0); row("_strerror", (unsigned)i, (uint64_t)(int64_t)e, 0, 0, 0, 0, r != 0, (void*)r, r ? strlen((char*)r) + 1 : 0);
            reset(); *err() = e; r = strerror_((uintptr_t)"pre"); row("_strerror", (unsigned)i + 32, (uint64_t)(int64_t)e, 0, 0, "pre", 4, r != 0, (void*)r, r ? strlen((char*)r) + 1 : 0);
        }
        if (wcserror2) {
            reset(); *err() = e; r = wcserror2(0); row("__wcserror", (unsigned)i, (uint64_t)(int64_t)e, 0, 0, 0, 0, r != 0, (void*)r, r ? wlen_bytes((wchar_t*)r) : 0);
            reset(); *err() = e; r = wcserror2((uintptr_t)L"pre"); row("__wcserror", (unsigned)i + 32, (uint64_t)(int64_t)e, 0, 0, "pre", 4, r != 0, (void*)r, r ? wlen_bytes((wchar_t*)r) : 0);
        }
    }
    {
        static const char* const blong = "0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789"
                                         "0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789";
        wchar_t wl[201];
        for (i = 0; i < 200; ++i) wl[i] = (wchar_t)blong[i];
        wl[200] = 0;
        if (strerror_) { reset(); *err() = 2; r = strerror_((uintptr_t)blong); row("_strerror", 64, 2, 0, 0, blong, 201, r != 0, (void*)r, r ? strlen((char*)r) + 1 : 0); }
        if (wcserror2) { reset(); *err() = 2; r = wcserror2((uintptr_t)wl); row("__wcserror", 64, 2, 0, 0, blong, 201, r != 0, (void*)r, r ? wlen_bytes((wchar_t*)r) : 0); }
        if (strerror_) { reset(); *err() = 2; r = strerror_((uintptr_t)""); row("_strerror", 65, 2, 0, 0, "", 1, r != 0, (void*)r, r ? strlen((char*)r) + 1 : 0); }
        if (wcserror2) { reset(); *err() = 2; r = wcserror2((uintptr_t)L""); row("__wcserror", 65, 2, 0, 0, "", 1, r != 0, (void*)r, r ? wlen_bytes((wchar_t*)r) : 0); }
    }
    {   // _s forms: a0 errnum, a1 size (words), a2 1 = NULL buffer.
        static const struct { int e; unsigned size, null_buf; } c[] = {
            {2, 100, 0}, {2, 0, 0}, {2, 5, 0}, {2, 25, 0}, {2, 26, 0}, {2, 100, 1}, {2, 0, 1}, {200, 100, 0}, {-1, 100, 0}, {34, 10, 0}};
        for (i = 0; i < sizeof c / sizeof c[0]; ++i) {
            if (wcserror_s) {
                memset(buf, 0x5e, sizeof buf); reset();
                r = wcserror_s(c[i].null_buf ? 0 : (uintptr_t)buf, c[i].size, (uintptr_t)(intptr_t)c[i].e);
                row("_wcserror_s", (unsigned)i, (uint64_t)(int64_t)c[i].e, c[i].size, c[i].null_buf, 0, 0, (unsigned)r, buf, 100);
            }
            if (wcserror2_s) {
                memset(buf, 0x5e, sizeof buf); reset(); *err() = c[i].e;
                r = wcserror2_s(c[i].null_buf ? 0 : (uintptr_t)buf, c[i].size, (uintptr_t)L"ab");
                row("__wcserror_s", (unsigned)i, (uint64_t)(int64_t)c[i].e, c[i].size, c[i].null_buf, "ab", 3, (unsigned)r, buf, 100);
                memset(buf, 0x5e, sizeof buf); reset(); *err() = c[i].e;
                r = wcserror2_s(c[i].null_buf ? 0 : (uintptr_t)buf, c[i].size, 0);
                row("__wcserror_s", (unsigned)i + 32, (uint64_t)(int64_t)c[i].e, c[i].size, c[i].null_buf, 0, 0, (unsigned)r, buf, 100);
            }
        }
    }
    {   // _ltoa_s / _ultoa_s / _ltow_s / _ultow_s: a0 value, a1 size, a2 radix.
        static const char* const xn[] = {"_ltoa_s", "_ultoa_s", "_ltow_s", "_ultow_s"};
        static const struct { int32_t v; unsigned size; int radix; unsigned null_buf; } c[] = {
            {12345, 10, 10, 0}, {-12345, 10, 10, 0}, {-12345, 10, 16, 0}, {(int32_t)0x80000000, 12, 10, 0},
            {(int32_t)0x80000000, 11, 10, 0}, {-1, 33, 2, 0}, {-1, 32, 2, 0}, {255, 3, 16, 0}, {255, 2, 16, 0},
            {7, 1, 10, 0}, {-7, 2, 10, 0}, {-7, 3, 10, 0}, {7, 10, 1, 0}, {7, 10, 37, 0}, {7, 0, 10, 0},
            {7, 10, 10, 1}, {35, 10, 36, 0}, {0, 2, 10, 0}};
        size_t k;
        for (k = 0; k < 4; ++k) {
            F4 p = (F4)fn(xn[k]);
            size_t unit = k >= 2 ? 2 : 1;
            if (!p) continue;
            for (i = 0; i < sizeof c / sizeof c[0]; ++i) {
                memset(buf, 0x5e, sizeof buf); reset();
                r = p((uintptr_t)(intptr_t)c[i].v, c[i].null_buf ? 0 : (uintptr_t)buf, c[i].size, (uintptr_t)(intptr_t)c[i].radix);
                row(xn[k], (unsigned)i, (uint32_t)c[i].v, c[i].size, (uint32_t)c[i].radix, 0, 0, (unsigned)r, buf, 36 * unit);
            }
        }
        {
            F3 p = (F3)fn("_ltow");
            static const struct { int32_t v; int radix; } lc[] = {{12345, 10}, {-12345, 10}, {-12345, 16}, {-1, 2}, {35, 36}, {0, 10}, {(int32_t)0x80000000, 10}, {100, 37}};
            if (p) for (i = 0; i < sizeof lc / sizeof lc[0]; ++i) {
                memset(buf, 0x5e, sizeof buf); reset();
                r = p((uintptr_t)(intptr_t)lc[i].v, (uintptr_t)buf, (uintptr_t)(intptr_t)lc[i].radix);
                row("_ltow", (unsigned)i, (uint32_t)lc[i].v, 0, (uint32_t)lc[i].radix, 0, 0, r == (uintptr_t)buf, buf, 72);
            }
            // Neither DLL validates _ltow: a NULL buffer is written through and
            // radix 1 never terminates, so those inputs are not probed.
        }
    }
    {   // mbs: s0 = a NUL b, compared with the n in a0.
        static const char* const pairs[][2] = {
            {"abc", "ABC"}, {"abc", "abd"}, {"abd", "ABC"}, {"ab", "abc"}, {"", ""}, {"a\xe9", "A\xc9"}, {"\xe9", "\xc9"},
            {"[", "a"}, {"_", "A"}, {"\xff", "\x9f"}, {"a\x81" "b", "A\x81" "B"}, {"z", "\x80"}};
        static const unsigned ns[] = {0, 1, 2, 3, 100};
        F2 icmp = (F2)fn("_mbsicmp");
        F3 nicmp = (F3)fn("_mbsnicmp");
        F3 nbicmp = (F3)fn("_mbsnbicmp");
        F1 len = (F1)fn("_mbslen");
        size_t k;
        for (i = 0; i < sizeof pairs / sizeof pairs[0]; ++i) {
            char s[32];
            size_t l1 = strlen(pairs[i][0]), l2 = strlen(pairs[i][1]);
            memcpy(s, pairs[i][0], l1 + 1); memcpy(s + l1 + 1, pairs[i][1], l2 + 1);
            if (icmp) { reset(); r = icmp((uintptr_t)pairs[i][0], (uintptr_t)pairs[i][1]); row("_mbsicmp", (unsigned)i, 0, 0, 0, s, l1 + l2 + 2, (uint32_t)r, 0, 0); }
            for (k = 0; k < sizeof ns / sizeof ns[0]; ++k) {
                if (nicmp) { reset(); r = nicmp((uintptr_t)pairs[i][0], (uintptr_t)pairs[i][1], ns[k]); row("_mbsnicmp", (unsigned)(i * 8 + k), ns[k], 0, 0, s, l1 + l2 + 2, (uint32_t)r, 0, 0); }
                if (nbicmp) { reset(); r = nbicmp((uintptr_t)pairs[i][0], (uintptr_t)pairs[i][1], ns[k]); row("_mbsnbicmp", (unsigned)(i * 8 + k), ns[k], 0, 0, s, l1 + l2 + 2, (uint32_t)r, 0, 0); }
            }
            if (len) { reset(); r = len((uintptr_t)pairs[i][0]); row("_mbslen", (unsigned)i, 0, 0, 0, pairs[i][0], l1 + 1, r, 0, 0); }
        }
        if (icmp) { reset(); r = icmp(0, (uintptr_t)"a"); row("_mbsicmp", 100, 0, 1, 0, 0, 0, (uint32_t)r, 0, 0);
                    reset(); r = icmp((uintptr_t)"a", 0); row("_mbsicmp", 101, 0, 2, 0, 0, 0, (uint32_t)r, 0, 0); }
        if (nicmp) { reset(); r = nicmp(0, (uintptr_t)"a", 1); row("_mbsnicmp", 100, 1, 1, 0, 0, 0, (uint32_t)r, 0, 0);
                     reset(); r = nicmp(0, (uintptr_t)"a", 0); row("_mbsnicmp", 101, 0, 1, 0, 0, 0, (uint32_t)r, 0, 0); }
        if (nbicmp) { reset(); r = nbicmp(0, (uintptr_t)"a", 1); row("_mbsnbicmp", 100, 1, 1, 0, 0, 0, (uint32_t)r, 0, 0);
                      reset(); r = nbicmp(0, (uintptr_t)"a", 0); row("_mbsnbicmp", 101, 0, 1, 0, 0, 0, (uint32_t)r, 0, 0); }
        // _mbslen(NULL) faults in both DLLs (no validation).
    }
}

// ---- files: _tempnam, _chsize_s ---------------------------------------------------------------

static void run_files(void) {
    F2 tempnam = (F2)fn("_tempnam");
    F2 wtempnam = (F2)fn("_wtempnam");
    F1 free_ = (F1)fn("free");
    F1 putenv_ = (F1)fn("_putenv");
    F3 open_ = (F3)fn("_open");
    F1 close_ = (F1)fn("_close");
    Chsize chsize = (Chsize)fn("_chsize_s");
    unsigned c;
    // _tempnam: a0 = TMP setting (0 unset, 1 the scratch dir, 2 missing dir,
    // 3 scratch dir with a trailing backslash), a1 = dir case (0 NULL,
    // 1 scratch dir, 2 missing dir, 3 C:\vprobe), s0 = prefix (or -).
    for (c = 0; c < 4 * 4 * 3; ++c) {
        static const char* const tmps[] = {"TMP=", "TMP=" TMPDIR, "TMP=C:\\m1c_missing", "TMP=" TMPDIR "\\"};
        static const char* const dirs[] = {0, TMPDIR, "C:\\m1c_missing", "C:\\vprobe"};
        static const char* const prefixes[] = {0, "pre", "longprefix_abcdefghijklmnop"};
        unsigned tc = c / 12, dc = (c / 3) % 4, pc = c % 3;
        uintptr_t r;
        if (!tempnam || !putenv_) break;
        putenv_((uintptr_t)tmps[tc]);
        reset();
        r = tempnam((uintptr_t)dirs[dc], (uintptr_t)prefixes[pc]);
        row("_tempnam", c, tc, dc, pc, prefixes[pc], prefixes[pc] ? strlen(prefixes[pc]) + 1 : 0, r != 0, (void*)r, r ? strlen((char*)r) + 1 : 0);
        if (r) free_(r);
        if (wtempnam && dc < 2) {
            wchar_t wd[MAX_PATH], wp[64];
            if (dirs[dc]) MultiByteToWideChar(CP_ACP, 0, dirs[dc], -1, wd, MAX_PATH);
            if (prefixes[pc]) MultiByteToWideChar(CP_ACP, 0, prefixes[pc], -1, wp, 64);
            reset();
            r = wtempnam(dirs[dc] ? (uintptr_t)wd : 0, prefixes[pc] ? (uintptr_t)wp : 0);
            row("_wtempnam", c, tc, dc, pc, prefixes[pc], prefixes[pc] ? strlen(prefixes[pc]) + 1 : 0, r != 0, (void*)r, r ? wlen_bytes((wchar_t*)r) : 0);
            if (r) free_(r);
        }
    }
    if (putenv_) putenv_((uintptr_t)"TMP=");
    // _chsize_s: a0 = fd case (0 rdwr, 1 rdonly, 2 fd -1, 3 fd 999), a1 = size
    // (i64), out = the file bytes afterwards.
    if (chsize) {
        static const struct { unsigned fdc; long long size; } cs[] = {
            {0, 10}, {0, 3}, {0, 0}, {0, 6}, {0, -1}, {1, 10}, {2, 10}, {3, 10}};
        for (c = 0; c < sizeof cs / sizeof cs[0]; ++c) {
            int fd, r;
            unsigned char data[64];
            DWORD n = 0;
            HANDLE h;
            make_file(TMPDIR "\\cs.txt", "abcdef", 0);
            fd = cs[c].fdc == 0 ? (int)open_((uintptr_t)(TMPDIR "\\cs.txt"), _O_RDWR | _O_BINARY, 0)
               : cs[c].fdc == 1 ? (int)open_((uintptr_t)(TMPDIR "\\cs.txt"), _O_RDONLY | _O_BINARY, 0)
               : cs[c].fdc == 2 ? -1 : 999;
            reset();
            r = chsize(fd, cs[c].size);
            if (cs[c].fdc < 2) close_((uintptr_t)fd);
            h = CreateFileA(TMPDIR "\\cs.txt", GENERIC_READ, 7, 0, OPEN_EXISTING, 0, 0);
            ReadFile(h, data, sizeof data, &n, 0);
            CloseHandle(h);
            row("_chsize_s", c, cs[c].fdc, (uint64_t)cs[c].size, 0, 0, 0, (unsigned)r, data, n);
        }
        DeleteFileA(TMPDIR "\\cs.txt");
    }
}

// ---- __unDNameEx / _abnormal_termination -------------------------------------------------------

static void* __cdecl my_alloc(size_t n) { return malloc(n); }
static void __cdecl my_free(void* p) { free(p); }
static char* __cdecl my_param(long n) { (void)n; return 0; }

static void run_undname(void) {
    F7 und = (F7)fn("__unDNameEx");
    F0 abn = (F0)fn("_abnormal_termination");
    static const char* const ns[] = {"foo", "", "?f@@YAHXZ", "?x@@3HA", ".?AVfoo@@", "?a@b@@QAEXH@Z", "_main", "??0A@@QAE@XZ"};
    static const unsigned flags[] = {0, 0x1000, 0x2};
    size_t i, k;
    if (und) {
        for (i = 0; i < sizeof ns / sizeof ns[0]; ++i) {
            for (k = 0; k < sizeof flags / sizeof flags[0]; ++k) {
                char buf[64];
                uintptr_t r;
                memset(buf, 0x5e, sizeof buf);
                reset();
                // out NULL, allocator given
                r = und(0, (uintptr_t)ns[i], 0, (uintptr_t)my_alloc, (uintptr_t)my_free, (uintptr_t)my_param, flags[k]);
                row("__unDNameEx", (unsigned)(i * 8 + k), 0, 0, flags[k], ns[i], strlen(ns[i]) + 1, r != 0, (void*)r, r ? strlen((char*)r) + 1 : 0);
                if (r) free((void*)r);
                reset();
                // out buffer of 4 chars
                r = und((uintptr_t)buf, (uintptr_t)ns[i], 4, (uintptr_t)my_alloc, (uintptr_t)my_free, 0, flags[k]);
                row("__unDNameEx", (unsigned)(i * 8 + k + 64), 1, 4, flags[k], ns[i], strlen(ns[i]) + 1, r == (uintptr_t)buf ? 1 : (r ? 2 : 0), buf, 8);
            }
        }
        { uintptr_t r; reset(); r = und(0, (uintptr_t)"foo", 0, 0, 0, 0, 0); row("__unDNameEx", 200, 0, 0, 0, "foo", 4, r != 0, 0, 0); }
        // A NULL name faults in msvcrt.dll (no validation).
    }
    if (abn) { uintptr_t r; reset(); r = abn(); row("_abnormal_termination", 0, 0, 0, 0, 0, 0, r, 0, 0); }
}

int main(int argc, char** argv) {
    unsigned index;
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    GetModuleFileNameA(0, self_path, MAX_PATH);
    if (argc > 1 && argv[1][0] == 'c') return child_cmdline();
    if (argc >= 3) {
        open_dll((unsigned)(argv[2][0] - '0'));
        switch (argv[1][0]) {
        case 'o': return child_output((unsigned)atoi(argv[3]));
        case 'g': child_input((unsigned)atoi(argv[3])); return 0;
        case 'x': return child_exec((unsigned)atoi(argv[3]));
        case 'n': return child_noconsole();
        }
        return 0x77;
    }
    CreateDirectoryA(TMPDIR, 0);
    put("b"); tab(sizeof(void*)); put("\n");
    conin = CreateFileA("CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
    if (conin == INVALID_HANDLE_VALUE) {
        AllocConsole();
        conin = CreateFileA("CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
    }
    for (index = 0; index < 2; ++index) {
        open_dll(index);
        run_exports();
        run_utime();
    }
    for (index = 0; index < 2; ++index) {
        open_dll(index);
        run_locale();
        run_time();
        run_strings();
        run_files();
        run_undname();
        if (conin != INVALID_HANDLE_VALUE) run_console();
        run_spawn();
        run_children();
    }
    DeleteFileA(TMPDIR "\\in.txt");
    DeleteFileA(TMPDIR "\\out.txt");
    RemoveDirectoryA(TMPDIR);
    return 0;
}
