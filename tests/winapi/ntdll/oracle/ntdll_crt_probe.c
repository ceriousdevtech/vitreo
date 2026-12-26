// ntdll.dll's built-in C runtime on real Windows (x86 and x64): every CRT
// export of System32\ntdll.dll / SysWOW64\ntdll.dll, called through
// GetProcAddress(GetModuleHandle("ntdll.dll")). Nothing here is linked from
// the mingw CRT: every function under test is ntdll's own.
//
//   i686-w64-mingw32-gcc   -O0 -o ntdll_crt_32.exe ntdll_crt_probe.c
//   x86_64-w64-mingw32-gcc -O0 -o ntdll_crt_64.exe ntdll_crt_probe.c
//   scp -4 ntdll_crt_32.exe ntdll_crt_64.exe winoracle:C:/vprobe/
//   ssh -4 winoracle 'C:\vprobe\ntdll_crt_32.exe' > ntdll_crt_probe32.expected
//   ssh -4 winoracle 'C:\vprobe\ntdll_crt_64.exe' > ntdll_crt_probe64.expected
//   python3 gen_ntdll_crt_oracle.py  (writes ../ntdll_crt_oracle.inc and
//                                    src/winapi/system/ntdll/ntdll_crt_wctype.inc)
//
// Calls that may end the process (invalid parameters of the _s functions,
// NULL pointers, out-of-range ctype arguments) run in a child: the probe
// re-runs itself as "k <n>", which executes only the n-th such call, prints
// its row if the call returns, and exits 0. The parent then prints a k row
// with the child's exit code.
//
// Rows (tab-separated; numbers hex):
//   b <sizeof(void*)>
//   e <name> <1 exported | 0 not>
//   t <fact> <value>                      single facts (errno storage, _fltused)
//   c <name> <case> <ret kind> <args...> = <ret> <errno> <after...>
//     errno is preset to 1234 through ntdll's _errno (1234 = untouched).
//     args:  i<hex> pointer-size integer | q<hex> 64-bit integer (two slots
//            on x86) | x<size>:<init hex> a fresh buffer of <size> bytes
//            holding <init>, the rest 0xcc | o a pointer-size out cell
//            (initially 0xcc..) | r<k>:<off> pointer to byte <off> of arg
//            <k>'s buffer | u<k>:<len>:<max> a STRING/UNICODE_STRING
//            {Length, MaximumLength, Buffer = arg k} | f<id> comparator
//            (0: int32 a-b, 1: qsort_s/bsearch_s form (ctx, a, b) adding
//            *ctx += 1) | l the remaining args are packed into a va_list
//            (slot array) and its address is passed here
//     ret:   kind i/z/q -> hex (i = low 32 bits, z = pointer size),
//            p -> r<k>:<off> | n (NULL) | h<hex>, v -> 0
//     after: per x arg, its <size> bytes after the call ("=" if unchanged);
//            per o arg, the pointer it received (r<k>:<off> | n | h<hex>);
//            f args log their calls: L <a> <b> rows are not used -- the
//            comparator log is printed as one more "after" field
//            g<hex of (a,b) int32 pairs> when any f arg was present.
//   a <name> <case> <ret kind> <args...>  a child's call, printed before it is made
//   k <name> <case> <child exit code>
//   T <name> <first c> <count> <hex u16 per c>   ctype over a range
//   W <name> <from> <to> <value>          run-length table over 0..ffff:
//     isw*: the return value; towlower/towupper: (result - c) as i32 hex
//   m <name> <case> <a bits> <b bits> <result bits> <errno>   double math
//   x <name> <case> <in...> = <out...>    x86 register-convention helpers
//   s <name> <case> ...                   strtok_s / wcstok_s sequences
//   j <case> ...                          x64 setjmp/longjmp facts
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

typedef uintptr_t U;
typedef U (__cdecl *FN)(U, U, U, U, U, U, U, U, U, U, U, U, U, U);
typedef unsigned long long (__cdecl *FNQ)(U, U, U, U, U, U, U, U, U, U, U, U, U, U);
typedef double (__cdecl *D1)(double);
typedef double (__cdecl *D2)(double, double);
typedef int* (__cdecl *ErrnoFn)(void);

static HANDLE out;
static HMODULE nt;
static ErrnoFn nterr;
static int child_mode;
static unsigned child_target;
static unsigned fatal_counter;
static int quiet;
static char self_path[MAX_PATH];

static void put(const char* s) { DWORD n; if (!quiet) WriteFile(out, s, lstrlenA(s), &n, 0); }
static void hex(uint64_t n) { char b[17]; int i = 16; b[i] = 0; do { b[--i] = "0123456789abcdef"[n & 15]; n >>= 4; } while (n); put(b + i); }
static void tab(uint64_t n) { put("\t"); hex(n); }
static void hexraw(const void* p, size_t n) {
    char b[3]; size_t i; const unsigned char* c = (const unsigned char*)p;
    b[2] = 0;
    for (i = 0; i < n; ++i) { b[0] = "0123456789abcdef"[c[i] >> 4]; b[1] = "0123456789abcdef"[c[i] & 15]; put(b); }
}
static FARPROC fn(const char* name) { return GetProcAddress(nt, name); }

// ---- export presence -----------------------------------------------------------

static const char* const names[] = {
    "_CIcos", "_CIlog", "_CIpow", "_CIsin", "_CIsqrt", "__C_specific_handler", "__chkstk",
    "__isascii", "__iscsym", "__iscsymf", "__misaligned_access", "__toascii",
    "_alldiv", "_alldvrm", "_allmul", "_alloca_probe", "_alloca_probe_16", "_alloca_probe_8",
    "_allrem", "_allshl", "_allshr", "_atoi64", "_aulldiv", "_aulldvrm", "_aullrem", "_aullshr",
    "_chkstk", "_errno", "_except_handler4_common", "_fltused", "_ftol", "_ftol2", "_ftol2_sse",
    "_i64toa", "_i64toa_s", "_i64tow", "_i64tow_s", "_itoa", "_itoa_s", "_itow", "_itow_s",
    "_lfind", "_libm_sse2_cos_precise", "_libm_sse2_sin_precise", "_libm_sse2_sqrt_precise",
    "_local_unwind", "_local_unwind4", "_ltoa", "_ltoa_s", "_ltow", "_ltow_s", "_makepath_s",
    "_memccpy", "_memicmp", "_setjmp", "_setjmpex", "_snprintf", "_snprintf_s", "_snscanf_s",
    "_snwprintf", "_snwprintf_s", "_snwscanf_s", "_splitpath", "_splitpath_s", "_strcmpi",
    "_stricmp", "_strlwr", "_strlwr_s", "_strnicmp", "_strnset_s", "_strset_s", "_strupr",
    "_strupr_s", "_swprintf", "_ui64toa", "_ui64toa_s", "_ui64tow", "_ui64tow_s", "_ultoa",
    "_ultoa_s", "_ultow", "_ultow_s", "_vscprintf", "_vscwprintf", "_vsnprintf", "_vsnprintf_s",
    "_vsnwprintf", "_vsnwprintf_s", "_vswprintf", "_wcsicmp", "_wcslwr", "_wcslwr_s", "_wcsnicmp",
    "_wcsnset_s", "_wcsset_s", "_wcstoi64", "_wcstoui64", "_wcsupr", "_wcsupr_s", "_wmakepath_s",
    "_wsplitpath_s", "_wtoi", "_wtoi64", "_wtol", "abs", "atan", "atan2", "atoi", "atol",
    "bsearch", "bsearch_s", "ceil", "cos", "fabs", "floor", "isalnum", "isalpha", "iscntrl",
    "isdigit", "isgraph", "islower", "isprint", "ispunct", "isspace", "isupper", "iswalnum",
    "iswalpha", "iswascii", "iswctype", "iswdigit", "iswgraph", "iswlower", "iswprint",
    "iswspace", "iswxdigit", "isxdigit", "labs", "log", "longjmp", "mbstowcs", "memchr",
    "memcmp", "memcpy", "memcpy_s", "memmove", "memmove_s", "memset", "pow", "qsort", "qsort_s",
    "sin", "sprintf", "sprintf_s", "sqrt", "sscanf", "sscanf_s", "strcat", "strcat_s", "strchr",
    "strcmp", "strcpy", "strcpy_s", "strcspn", "strlen", "strncat", "strncat_s", "strncmp",
    "strncpy", "strncpy_s", "strnlen", "strpbrk", "strrchr", "strspn", "strstr", "strtok_s",
    "strtol", "strtoul", "swprintf", "swprintf_s", "swscanf_s", "tan", "tolower", "toupper",
    "towlower", "towupper", "vDbgPrintEx", "vDbgPrintExWithPrefix", "vsprintf", "vsprintf_s",
    "vswprintf_s", "wcscat", "wcscat_s", "wcschr", "wcscmp", "wcscpy", "wcscpy_s", "wcscspn",
    "wcslen", "wcsncat", "wcsncat_s", "wcsncmp", "wcsncpy", "wcsncpy_s", "wcsnlen", "wcspbrk",
    "wcsrchr", "wcsspn", "wcsstr", "wcstok_s", "wcstol", "wcstombs", "wcstoul",
    // Not exported by ntdll on either ABI (msvcrt has them): documents the boundary.
    "strtod", "atof", "printf", "malloc", "strdup", "_strdup", "wcstod", "exp", "_wcsdup",
    "sprintf_p", "_vsnprintf_l", "setlocale", "_setjmp3", "strtoll", "_strtoi64",
};

static void run_exports(void) {
    size_t i;
    for (i = 0; i < sizeof names / sizeof names[0]; ++i) {
        put("e\t"); put(names[i]); tab(fn(names[i]) != 0); put("\n");
    }
}

// ---- the generic call engine ---------------------------------------------------

#define MAXA 16
#define BUFSZ 4096
typedef struct {
    char kind;
    uint64_t v;
    unsigned char init[BUFSZ];
    size_t ninit, size;
    int ref, off, len, max;
    unsigned char buf[BUFSZ];
    unsigned char before[BUFSZ];
} Arg;

static Arg args[MAXA];
static int na;
static const char* cname;
static char ckind;
static unsigned ccase;
static int cfatal;
static U vaslots[64];
static int cmplog[256];
static int ncmplog;

static void C(const char* name, char kind) { cname = name; ckind = kind; na = 0; ++ccase; }
static void KC(const char* name, char kind) { C(name, kind); cfatal = 1; }
static Arg* add(char kind) { Arg* a = &args[na++]; memset(a, 0, sizeof *a - 2 * BUFSZ); a->kind = kind; return a; }
static void I(uint64_t v) { add('i')->v = v; }
static void Q(uint64_t v) { add('q')->v = v; }
static void Bx(const void* init, size_t n, size_t size) {
    Arg* a = add('x');
    if (n) memcpy(a->init, init, n);
    a->ninit = n; a->size = size;
}
static void A(const char* s) { size_t n = strlen(s) + 1; Bx(s, n, n + 4); }
static void An(const char* s, size_t n, size_t size) { Bx(s, n, size); }
static void Wd(const wchar_t* s) { size_t n = 2 * (wcslen(s) + 1); Bx(s, n, n + 8); }
static void Wn(const wchar_t* s, size_t chars, size_t size_chars) { Bx(s, 2 * chars, 2 * size_chars); }
static void Bf(size_t size) { Bx(0, 0, size); }
static void Hn(const void* init, size_t n, size_t size) { Bx(init, n, size); args[na - 1].kind = 'h'; }
static void O(void) { add('o'); }
static void R(int k, int off) { Arg* a = add('r'); a->ref = k; a->off = off; }
static void Ustr(int k, int len, int max) { Arg* a = add('u'); a->ref = k; a->len = len; a->max = max; }
static void F(int id) { add('f')->v = (uint64_t)id; }
static void L(void) { add('l'); }

static int __cdecl cmp0(const void* a, const void* b) {
    int x = *(const int*)a, y = *(const int*)b;
    if (ncmplog < 254) { cmplog[ncmplog++] = x; cmplog[ncmplog++] = y; }
    return x < y ? -1 : x > y;
}
static int __cdecl cmp1(void* ctx, const void* a, const void* b) {
    int x = *(const int*)a, y = *(const int*)b;
    if (ctx) *(int*)ctx += 1;
    if (ncmplog < 254) { cmplog[ncmplog++] = x; cmplog[ncmplog++] = y; }
    return x < y ? -1 : x > y;
}

static void put_ref(U p) {
    int k;
    if (p == 0) { put("n"); return; }
    for (k = 0; k < na; ++k) {
        if ((args[k].kind == 'x' || args[k].kind == 'h') && p >= (U)args[k].buf && p <= (U)args[k].buf + args[k].size) {
            put("r"); hex((unsigned)k); put(":"); hex(p - (U)args[k].buf); return;
        }
    }
    put("h"); hex(p);
}

static U slot_of(Arg* a) {
    switch (a->kind) {
    case 'i': return (U)a->v;
    case 'x': case 'o': case 'u': return (U)a->buf;
    case 'r': return (U)args[a->ref].buf + a->off;
    case 'f': return a->v == 0 ? (U)cmp0 : (U)cmp1;
    }
    return 0;
}

static void spawn_child(unsigned n) {
    char cmd[MAX_PATH + 32];
    STARTUPINFOA si; PROCESS_INFORMATION pi;
    DWORD code = 0xdead;
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    lstrcpyA(cmd, "\""); lstrcatA(cmd, self_path); lstrcatA(cmd, "\" k ");
    { char num[16]; int i = 15; num[i] = 0; do { num[--i] = (char)('0' + n % 10); n /= 10; } while (n); lstrcatA(cmd, num + i); }
    if (CreateProcessA(0, cmd, 0, 0, TRUE, 0, 0, 0, &si, &pi)) {
        if (WaitForSingleObject(pi.hProcess, 30000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 0xbad);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    }
    put("k\t"); put(cname); tab(ccase); tab(code); put("\n");
}

static void go(void) {
    U s[14]; int ns = 0, k, any_f = 0, in_va = 0, nva = 0;
    U ret = 0; unsigned long long qret = 0;
    FARPROC f = fn(cname);
    int fatal = cfatal;
    cfatal = 0;
    if (fatal) {
        ++fatal_counter;
        if (!child_mode) { spawn_child(fatal_counter); return; }
        if (fatal_counter != child_target) return;
        quiet = 0;
    } else if (child_mode) {
        return;
    }
    if (!f) { put("c\t"); put(cname); tab(ccase); put("\tmissing\n"); return; }
    memset(s, 0, sizeof s);
    for (k = 0; k < na; ++k) {
        Arg* a = &args[k];
        if (a->kind == 'x' || a->kind == 'h') { memset(a->buf, 0xcc, BUFSZ); memcpy(a->buf, a->init, a->ninit); }
        if (a->kind == 'o') memset(a->buf, 0xcc, sizeof(U));
        if (a->kind == 'f') any_f = 1;
    }
    for (k = 0; k < na; ++k) {
        Arg* a = &args[k];
        if (a->kind == 'u') {
            U b = (U)args[a->ref].buf;
            if (sizeof(U) == 8) { *(uint16_t*)a->buf = (uint16_t)a->len; *(uint16_t*)(a->buf + 2) = (uint16_t)a->max; *(uint32_t*)(a->buf + 4) = 0; memcpy(a->buf + 8, &b, 8); }
            else { *(uint16_t*)a->buf = (uint16_t)a->len; *(uint16_t*)(a->buf + 2) = (uint16_t)a->max; memcpy(a->buf + 4, &b, 4); }
        }
    }
    for (k = 0; k < na; ++k) {
        Arg* a = &args[k];
        U* dst = in_va ? vaslots : s;
        int* n = in_va ? &nva : &ns;
        if (a->kind == 'l') { s[ns++] = (U)vaslots; in_va = 1; continue; }
        if (a->kind == 'h') continue;
        if (a->kind == 'q') {
            if (sizeof(U) == 8) dst[(*n)++] = (U)a->v;
            else { dst[(*n)++] = (U)(uint32_t)a->v; dst[(*n)++] = (U)(uint32_t)(a->v >> 32); }
            continue;
        }
        dst[(*n)++] = slot_of(a);
    }
    for (k = 0; k < na; ++k) if (args[k].kind == 'x' || args[k].kind == 'h') memcpy(args[k].before, args[k].buf, args[k].size);
    ncmplog = 0;
    if (fatal) {
        // The call may not return: its arguments first (an "a" row).
        put("a\t"); put(cname); tab(ccase); put("\t"); { char kk[2] = {ckind, 0}; put(kk); }
        for (k = 0; k < na; ++k) {
            Arg* a = &args[k];
            put("\t");
            switch (a->kind) {
            case 'i': put("i"); hex((U)a->v); break;
            case 'q': put("q"); hex(a->v); break;
            case 'x': case 'h': { char kk[2] = {a->kind, 0}; put(kk); } hex(a->size); put(":"); hexraw(a->init, a->ninit); break;
            case 'o': put("o"); break;
            case 'r': put("r"); hex((unsigned)a->ref); put(":"); hex((unsigned)a->off); break;
            case 'u': put("u"); hex((unsigned)a->ref); put(":"); hex((unsigned)a->len); put(":"); hex((unsigned)a->max); break;
            case 'f': put("f"); hex(a->v); break;
            case 'l': put("l"); break;
            }
        }
        put("\n");
    }
    *nterr() = 0x1234;
    if (ckind == 'q') qret = ((FNQ)f)(s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8], s[9], s[10], s[11], s[12], s[13]);
    else ret = ((FN)f)(s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8], s[9], s[10], s[11], s[12], s[13]);
    {
        unsigned e = (unsigned)*nterr();
        put("c\t"); put(cname); tab(ccase); put("\t"); { char kk[2] = {ckind, 0}; put(kk); }
        for (k = 0; k < na; ++k) {
            Arg* a = &args[k];
            put("\t");
            switch (a->kind) {
            case 'i': put("i"); hex((U)a->v); break;
            case 'q': put("q"); hex(a->v); break;
            case 'x': case 'h': { char kk[2] = {a->kind, 0}; put(kk); } hex(a->size); put(":"); hexraw(a->init, a->ninit); break;
            case 'o': put("o"); break;
            case 'r': put("r"); hex((unsigned)a->ref); put(":"); hex((unsigned)a->off); break;
            case 'u': put("u"); hex((unsigned)a->ref); put(":"); hex((unsigned)a->len); put(":"); hex((unsigned)a->max); break;
            case 'f': put("f"); hex(a->v); break;
            case 'l': put("l"); break;
            }
        }
        put("\t=\t");
        switch (ckind) {
        case 'i': hex((uint32_t)ret); break;
        case 'w': hex((uint16_t)ret); break;
        case 'z': hex(ret); break;
        case 'q': hex(qret); break;
        case 'p': put_ref(ret); break;
        default: put("0"); break;
        }
        tab(e);
        for (k = 0; k < na; ++k) {
            Arg* a = &args[k];
            if (a->kind == 'x' || a->kind == 'h') {
                put("\t");
                if (memcmp(a->before, a->buf, a->size) == 0) put("="); else hexraw(a->buf, a->size);
            } else if (a->kind == 'o') {
                U p; memcpy(&p, a->buf, sizeof p);
                put("\t"); put_ref(p);
            }
        }
        if (any_f) { put("\tg"); hexraw(cmplog, (size_t)ncmplog * 4); }
        put("\n");
    }
    if (fatal && child_mode) ExitProcess(0);
}

// ---- strings and memory --------------------------------------------------------

static void run_memory(void) {
    C("memchr", 'p'); A("abcabc"); I('c'); I(6); go();
    C("memchr", 'p'); A("abcabc"); I('z'); I(7); go();
    C("memchr", 'p'); A("abcabc"); I(0x163); I(6); go();
    C("memchr", 'p'); A("abc"); I('a'); I(0); go();
    C("memcmp", 'i'); A("abcd"); A("abce"); I(4); go();
    C("memcmp", 'i'); A("abcd"); A("abce"); I(3); go();
    C("memcmp", 'i'); A("\x80"); A("\x01"); I(1); go();
    C("memcmp", 'i'); A("a"); A("b"); I(0); go();
    C("memcpy", 'p'); Bf(8); A("hello"); I(6); go();
    C("memmove", 'p'); A("abcdefgh"); R(0, 2); I(5); go();
    C("memmove", 'p'); R(1, 2); A("abcdefgh"); I(5); go();
    C("memset", 'p'); Bf(8); I(0x141); I(5); go();
    C("memcpy_s", 'i'); Bf(8); I(8); A("hello"); I(6); go();
    C("memcpy_s", 'i'); Bf(8); I(8); I(0); I(0); go();
    KC("memcpy_s", 'i'); Bf(8); I(4); A("hello"); I(6); go();
    KC("memcpy_s", 'i'); Bf(8); I(8); I(0); I(3); go();
    KC("memcpy_s", 'i'); I(0); I(8); A("hello"); I(3); go();
    KC("memcpy_s", 'i'); I(0); I(0); A("hello"); I(0); go();
    C("memmove_s", 'i'); A("abcdefgh"); I(9); R(0, 2); I(5); go();
    KC("memmove_s", 'i'); Bf(8); I(4); A("hello"); I(6); go();
    KC("memmove_s", 'i'); I(0); I(8); A("hello"); I(3); go();
    KC("memmove_s", 'i'); Bf(8); I(8); I(0); I(3); go();
    C("memmove_s", 'i'); Bf(8); I(8); I(0); I(0); go();
    C("_memccpy", 'p'); Bf(10); A("hello world"); I('o'); I(10); go();
    C("_memccpy", 'p'); Bf(10); A("hello world"); I('z'); I(8); go();
    C("_memccpy", 'p'); Bf(10); A("hello world"); I(0x16f); I(8); go();
    C("_memicmp", 'i'); A("HeLLo\xc4"); A("hello\xe4"); I(5); go();
    C("_memicmp", 'i'); A("HeLLo\xc4"); A("hello\xe4"); I(6); go();
    C("_memicmp", 'i'); A("abc["); A("ABC_"); I(4); go();
    C("_memicmp", 'i'); A("a"); A("b"); I(0); go();
    KC("_memicmp", 'i'); I(0); A("b"); I(1); go();
    KC("_memicmp", 'i'); I(0); I(0); I(0); go();
}

static void run_narrow_strings(void) {
    C("strlen", 'z'); A("hello"); go();
    C("strlen", 'z'); A(""); go();
    KC("strlen", 'z'); I(0); go();
    C("strnlen", 'z'); A("hello"); I(3); go();
    C("strnlen", 'z'); A("hello"); I(10); go();
    KC("strnlen", 'z'); I(0); I(5); go();
    C("strcpy", 'p'); Bf(8); A("abc"); go();
    C("strcat", 'p'); An("ab\0\xcc\xcc", 5, 8); A("cd"); go();
    C("strncpy", 'p'); Bf(8); A("abc"); I(6); go();
    C("strncpy", 'p'); Bf(8); A("abcdef"); I(3); go();
    C("strncat", 'p'); An("ab\0", 3, 8); A("cdef"); I(2); go();
    C("strncat", 'p'); An("ab\0", 3, 8); A("cd"); I(5); go();
    C("strcmp", 'i'); A("abc"); A("abd"); go();
    C("strcmp", 'i'); A("abc"); A("abc"); go();
    C("strcmp", 'i'); A("\xe4"); A("a"); go();
    C("strcmp", 'i'); A("ab"); A("abc"); go();
    C("strncmp", 'i'); A("abcx"); A("abcy"); I(3); go();
    C("strncmp", 'i'); A("abcx"); A("abcy"); I(4); go();
    C("strncmp", 'i'); A("\x80"); A("\x7f"); I(1); go();
    C("strncmp", 'i'); A("a"); A("b"); I(0); go();
    C("strchr", 'p'); A("hello"); I('l'); go();
    C("strchr", 'p'); A("hello"); I(0); go();
    C("strchr", 'p'); A("hello"); I(0x16c); go();
    C("strchr", 'p'); A("hello"); I('z'); go();
    C("strrchr", 'p'); A("hello"); I('l'); go();
    C("strrchr", 'p'); A("hello"); I(0); go();
    C("strrchr", 'p'); A("hello"); I('z'); go();
    C("strstr", 'p'); A("hello world"); A("o w"); go();
    C("strstr", 'p'); A("hello"); A(""); go();
    C("strstr", 'p'); A("hello"); A("xyz"); go();
    C("strstr", 'p'); A("aaab"); A("aab"); go();
    C("strspn", 'z'); A("aabbcd"); A("ab"); go();
    C("strspn", 'z'); A("aab"); A(""); go();
    C("strcspn", 'z'); A("aabbcd"); A("dc"); go();
    C("strcspn", 'z'); A("aab"); A(""); go();
    C("strpbrk", 'p'); A("hello"); A("ol"); go();
    C("strpbrk", 'p'); A("hello"); A("xyz"); go();
    // Case-insensitive compares and case conversion: C locale only?
    C("_stricmp", 'i'); A("Hello"); A("hELLO"); go();
    C("_stricmp", 'i'); A("abc["); A("ABC_"); go();
    C("_stricmp", 'i'); A("\xc4"); A("\xe4"); go();
    C("_stricmp", 'i'); A("a"); A("ab"); go();
    KC("_stricmp", 'i'); I(0); A("a"); go();
    KC("_stricmp", 'i'); A("a"); I(0); go();
    C("_strcmpi", 'i'); A("Hello"); A("hELLp"); go();
    C("_strnicmp", 'i'); A("HelloX"); A("hELLOy"); I(5); go();
    C("_strnicmp", 'i'); A("HelloX"); A("hELLOy"); I(6); go();
    C("_strnicmp", 'i'); A("abc["); A("ABC_"); I(4); go();
    C("_strnicmp", 'i'); A("a"); A("b"); I(0); go();
    KC("_strnicmp", 'i'); I(0); A("a"); I(1); go();
    KC("_strnicmp", 'i'); I(0); I(0); I(0); go();
    C("_strlwr", 'p'); A("HeLLo \xc4[Z]"); go();
    C("_strupr", 'p'); A("HeLLo \xe4[z]"); go();
    KC("_strlwr", 'p'); I(0); go();
    C("_strlwr_s", 'i'); A("ABC"); I(4); go();
    C("_strupr_s", 'i'); A("abc"); I(4); go();
    KC("_strlwr_s", 'i'); A("ABC"); I(3); go();
    KC("_strlwr_s", 'i'); I(0); I(3); go();
    KC("_strupr_s", 'i'); A("abc"); I(0); go();
    KC("_strupr_s", 'i'); A("abc"); I(2); go();
    C("_strnset_s", 'i'); A("abcdef"); I(7); I('x'); I(3); go();
    C("_strnset_s", 'i'); A("abc"); I(4); I('x'); I(10); go();
    C("_strnset_s", 'i'); I(0); I(0); I('x'); I(0); go();
    KC("_strnset_s", 'i'); A("abcdef"); I(3); I('x'); I(2); go();
    KC("_strnset_s", 'i'); I(0); I(5); I('x'); I(2); go();
    C("_strset_s", 'i'); A("abc"); I(4); I('y'); go();
    KC("_strset_s", 'i'); A("abc"); I(3); I('y'); go();
    KC("_strset_s", 'i'); I(0); I(3); I('y'); go();
    // Secure copies and concatenations.
    C("strcpy_s", 'i'); Bf(8); I(8); A("abc"); go();
    C("strcpy_s", 'i'); Bf(8); I(4); A("abc"); go();
    KC("strcpy_s", 'i'); Bf(8); I(3); A("abc"); go();
    KC("strcpy_s", 'i'); Bf(8); I(0); A("abc"); go();
    KC("strcpy_s", 'i'); I(0); I(8); A("abc"); go();
    KC("strcpy_s", 'i'); Bf(8); I(8); I(0); go();
    C("strcat_s", 'i'); An("ab\0", 3, 8); I(8); A("cd"); go();
    KC("strcat_s", 'i'); An("ab\0", 3, 8); I(4); A("cd"); go();
    KC("strcat_s", 'i'); An("abcd", 4, 8); I(4); A("x"); go();
    KC("strcat_s", 'i'); An("ab\0", 3, 8); I(8); I(0); go();
    KC("strcat_s", 'i'); I(0); I(8); A("x"); go();
    C("strncpy_s", 'i'); Bf(8); I(8); A("abcdef"); I(3); go();
    C("strncpy_s", 'i'); Bf(8); I(4); A("abcdef"); I((U)-1); go();
    C("strncpy_s", 'i'); Bf(8); I(8); I(0); I(0); go();
    C("strncpy_s", 'i'); I(0); I(0); I(0); I(0); go();
    KC("strncpy_s", 'i'); Bf(8); I(4); A("abcdef"); I(5); go();
    KC("strncpy_s", 'i'); Bf(8); I(8); I(0); I(2); go();
    KC("strncpy_s", 'i'); I(0); I(8); A("ab"); I(1); go();
    C("strncat_s", 'i'); An("ab\0", 3, 8); I(8); A("cdef"); I(2); go();
    C("strncat_s", 'i'); An("ab\0", 3, 8); I(5); A("cdef"); I((U)-1); go();
    C("strncat_s", 'i'); An("ab\0", 3, 8); I(8); I(0); I(0); go();
    KC("strncat_s", 'i'); An("ab\0", 3, 8); I(4); A("cdef"); I(3); go();
    KC("strncat_s", 'i'); An("abcd", 4, 8); I(4); A("x"); I(1); go();
    KC("strncat_s", 'i'); I(0); I(4); A("x"); I(1); go();
}

static void run_wide_strings(void) {
    C("wcslen", 'z'); Wd(L"hello"); go();
    C("wcsnlen", 'z'); Wd(L"hello"); I(3); go();
    KC("wcsnlen", 'z'); I(0); I(3); go();
    C("wcscpy", 'p'); Bf(16); Wd(L"abc"); go();
    C("wcscat", 'p'); Wn(L"ab", 3, 8); Wd(L"cd"); go();
    C("wcsncpy", 'p'); Bf(16); Wd(L"abc"); I(6); go();
    C("wcsncpy", 'p'); Bf(16); Wd(L"abcdef"); I(3); go();
    C("wcsncat", 'p'); Wn(L"ab", 3, 8); Wd(L"cdef"); I(2); go();
    C("wcscmp", 'i'); Wd(L"abc"); Wd(L"abd"); go();
    C("wcscmp", 'i'); Wd(L"\x8000"); Wd(L"a"); go();
    C("wcscmp", 'i'); Wd(L"abc"); Wd(L"abc"); go();
    C("wcsncmp", 'i'); Wd(L"abcx"); Wd(L"abcy"); I(3); go();
    C("wcsncmp", 'i'); Wd(L"abcx"); Wd(L"abcy"); I(4); go();
    C("wcsncmp", 'i'); Wd(L"\xffff"); Wd(L"\x0001"); I(1); go();
    C("wcschr", 'p'); Wd(L"hello"); I('l'); go();
    C("wcschr", 'p'); Wd(L"hello"); I(0); go();
    C("wcschr", 'p'); Wd(L"hello"); I(0x1006c); go();
    C("wcsrchr", 'p'); Wd(L"hello"); I('l'); go();
    C("wcsrchr", 'p'); Wd(L"hello"); I(0); go();
    C("wcsstr", 'p'); Wd(L"hello world"); Wd(L"o w"); go();
    C("wcsstr", 'p'); Wd(L"hello"); Wd(L""); go();
    C("wcsstr", 'p'); Wd(L"hello"); Wd(L"xyz"); go();
    C("wcsspn", 'z'); Wd(L"aabbcd"); Wd(L"ab"); go();
    C("wcscspn", 'z'); Wd(L"aabbcd"); Wd(L"dc"); go();
    C("wcspbrk", 'p'); Wd(L"hello"); Wd(L"ol"); go();
    C("wcspbrk", 'p'); Wd(L"hello"); Wd(L"xyz"); go();
    C("_wcsicmp", 'i'); Wd(L"Hello"); Wd(L"hELLO"); go();
    C("_wcsicmp", 'i'); Wd(L"abc["); Wd(L"ABC_"); go();
    C("_wcsicmp", 'i'); Wd(L"\x00c4"); Wd(L"\x00e4"); go();
    C("_wcsicmp", 'i'); Wd(L"\x0410"); Wd(L"\x0430"); go();
    C("_wcsicmp", 'i'); Wd(L"a"); Wd(L"ab"); go();
    KC("_wcsicmp", 'i'); I(0); Wd(L"a"); go();
    C("_wcsnicmp", 'i'); Wd(L"HelloX"); Wd(L"hELLOy"); I(5); go();
    C("_wcsnicmp", 'i'); Wd(L"HelloX"); Wd(L"hELLOy"); I(6); go();
    C("_wcsnicmp", 'i'); Wd(L"\x00c4x"); Wd(L"\x00e4y"); I(1); go();
    C("_wcsnicmp", 'i'); Wd(L"a"); Wd(L"b"); I(0); go();
    KC("_wcsnicmp", 'i'); I(0); I(0); I(0); go();
    C("_wcslwr", 'p'); Wd(L"HeLLo \x00c4\x0410\x0130[Z]"); go();
    C("_wcsupr", 'p'); Wd(L"HeLLo \x00e4\x0430\x00ff\x0131[z]"); go();
    C("_wcslwr_s", 'i'); Wd(L"AB\x00c4"); I(4); go();
    C("_wcsupr_s", 'i'); Wd(L"ab\x00e4"); I(4); go();
    KC("_wcslwr_s", 'i'); Wd(L"ABC"); I(3); go();
    KC("_wcsupr_s", 'i'); I(0); I(3); go();
    C("_wcsnset_s", 'i'); Wd(L"abcdef"); I(7); I('x'); I(3); go();
    KC("_wcsnset_s", 'i'); Wd(L"abcdef"); I(3); I('x'); I(2); go();
    C("_wcsset_s", 'i'); Wd(L"abc"); I(4); I(0x263a); go();
    KC("_wcsset_s", 'i'); Wd(L"abc"); I(3); I('y'); go();
    C("wcscpy_s", 'i'); Bf(16); I(8); Wd(L"abc"); go();
    KC("wcscpy_s", 'i'); Bf(16); I(3); Wd(L"abc"); go();
    KC("wcscpy_s", 'i'); I(0); I(8); Wd(L"abc"); go();
    KC("wcscpy_s", 'i'); Bf(16); I(8); I(0); go();
    C("wcscat_s", 'i'); Wn(L"ab", 3, 8); I(8); Wd(L"cd"); go();
    KC("wcscat_s", 'i'); Wn(L"ab", 3, 8); I(4); Wd(L"cd"); go();
    KC("wcscat_s", 'i'); Wn(L"abcd", 4, 8); I(4); Wd(L"x"); go();
    C("wcsncpy_s", 'i'); Bf(16); I(8); Wd(L"abcdef"); I(3); go();
    C("wcsncpy_s", 'i'); Bf(16); I(4); Wd(L"abcdef"); I((U)-1); go();
    KC("wcsncpy_s", 'i'); Bf(16); I(4); Wd(L"abcdef"); I(5); go();
    C("wcsncat_s", 'i'); Wn(L"ab", 3, 8); I(8); Wd(L"cdef"); I(2); go();
    C("wcsncat_s", 'i'); Wn(L"ab", 3, 8); I(5); Wd(L"cdef"); I((U)-1); go();
    KC("wcsncat_s", 'i'); Wn(L"ab", 3, 8); I(4); Wd(L"cdef"); I(3); go();
}

// strtok_s / wcstok_s sequences: s <name> <case> <input hex> <delims hex>
// <token offsets (ffff = NULL) ...> | <final buffer hex> <final context offset>
static void tok_seq(const char* name, const void* input, size_t in_bytes, const void* delims, size_t d_bytes, int wide) {
    typedef void* (__cdecl *Tok)(void*, const void*, void**);
    Tok t = (Tok)fn(name);
    unsigned char buf[64], dl[32];
    void* ctx = (void*)0x1;
    int i;
    ++ccase;
    if (child_mode) return;
    memset(buf, 0xcc, sizeof buf); memcpy(buf, input, in_bytes); memcpy(dl, delims, d_bytes);
    put("s\t"); put(name); tab(ccase); put("\t"); hexraw(input, in_bytes); put("\t"); hexraw(delims, d_bytes);
    for (i = 0; i < 6; ++i) {
        void* r = t(i == 0 ? (void*)buf : 0, dl, &ctx);
        tab(r ? (U)((unsigned char*)r - buf) : 0xffff);
    }
    put("\t|\t"); hexraw(buf, in_bytes); tab(ctx ? (U)((unsigned char*)ctx - buf) : 0xffff);
    put("\n");
    (void)wide;
}

static void run_tokens(void) {
    tok_seq("strtok_s", "a,b,,c", 7, ",", 2, 0);
    tok_seq("strtok_s", ",,,", 4, ",", 2, 0);
    tok_seq("strtok_s", "  x y ", 7, " ", 2, 0);
    tok_seq("strtok_s", "abc", 4, "", 1, 0);
    tok_seq("wcstok_s", L"a,b,,c", 14, L",", 4, 1);
    tok_seq("wcstok_s", L"  x y ", 14, L" ", 4, 1);
    KC("strtok_s", 'p'); I(0); A(","); I(0); go();
    KC("strtok_s", 'p'); A("a,b"); I(0); O(); go();
    KC("strtok_s", 'p'); A("a,b"); A(","); I(0); go();
    KC("strtok_s", 'p'); I(0); A(","); O(); go();  // context cell 0xcc..
    KC("wcstok_s", 'p'); I(0); Wd(L","); I(0); go();
}

// ---- ctype ---------------------------------------------------------------------

static const char* const ctype_names[] = {
    "isalnum", "isalpha", "iscntrl", "isdigit", "isgraph", "islower", "isprint", "ispunct",
    "isspace", "isupper", "isxdigit", "tolower", "toupper", "__isascii", "__iscsym", "__iscsymf",
    "__toascii",
};
static const char* const wctype_names[] = {
    "iswalnum", "iswalpha", "iswascii", "iswdigit", "iswgraph", "iswlower", "iswprint",
    "iswspace", "iswxdigit",
};

static void run_ctype(void) {
    size_t i; int c;
    if (!child_mode) {
    for (i = 0; i < sizeof ctype_names / sizeof ctype_names[0]; ++i) {
        typedef int (__cdecl *Ct)(int);
        Ct f = (Ct)fn(ctype_names[i]);
        put("T\t"); put(ctype_names[i]); put("\tffffffff\t101\t");
        for (c = -1; c < 256; ++c) { uint16_t v = (uint16_t)f(c); hexraw(&v, 2); }
        put("\n");
    }
    // The full 16-bit range, run-length encoded.
    for (i = 0; i < sizeof wctype_names / sizeof wctype_names[0] + 4; ++i) {
        typedef int (__cdecl *Wt)(unsigned short);
        typedef int (__cdecl *Wct)(unsigned short, unsigned short);
        const char* name = i < 9 ? wctype_names[i] : i == 9 ? "iswctype" : i == 10 ? "towlower" : i == 11 ? "towupper" : "iswctype";
        unsigned mask = i == 12 ? 0x100 : 0xffff;  // second iswctype: one bit
        unsigned from = 0, v0 = 0;
        for (c = 0; c <= 0x10000; ++c) {
            unsigned v = 0;
            if (c < 0x10000) {
                if (i < 9) v = (unsigned)((Wt)fn(name))((unsigned short)c);
                else if (i == 9 || i == 12) v = (unsigned)((Wct)fn(name))((unsigned short)c, (unsigned short)mask);
                else v = (unsigned)((unsigned short)((Wt)fn(name))((unsigned short)c) - c);
            }
            if (c == 0) { v0 = v; continue; }
            if (c == 0x10000 || v != v0) {
                put("W\t"); put(name); if (i == 12) put("/100"); tab(from); tab((unsigned)(c - 1)); tab(v0); put("\n");
                from = (unsigned)c; v0 = v;
            }
        }
    }
    }
    // What the integer parsers take as a digit (base 36) and as leading
    // white space: wcstol over {c} and {c, '7'}; strtol likewise for bytes.
    {
        typedef long (__cdecl *Wl)(const wchar_t*, wchar_t**, int);
        typedef long (__cdecl *Nl)(const char*, char**, int);
        Wl wl = (Wl)fn("wcstol");
        Nl nl = (Nl)fn("strtol");
        int pass;
        for (pass = 0; pass < 2; ++pass) {
            unsigned from = 0, v0 = 0;
            for (c = 0; c <= 0x10000; ++c) {
                unsigned v = 0;
                if (c < 0x10000) {
                    wchar_t w[3] = {(wchar_t)c, pass ? L'7' : 0, 0};
                    wchar_t* e = 0;
                    long r = wl(w, &e, pass ? 10 : 36);
                    if (pass) v = (r == 7 && e == w + 2) ? 1 : 0;
                    else v = (e == w + 1) ? (unsigned)r : 0xff;
                }
                if (c == 0) { v0 = v; continue; }
                if (c == 0x10000 || v != v0) {
                    put("W\t"); put(pass ? "wcstol_skip" : "wcstol_digit36"); tab(from); tab((unsigned)(c - 1)); tab(v0); put("\n");
                    from = (unsigned)c; v0 = v;
                }
            }
        }
        put("T\tstrtol_digit36\t0\t100\t");
        for (c = 0; c < 256; ++c) { char n[2] = {(char)c, 0}; char* e = 0; long r = nl(n, &e, 36); uint16_t v = (uint16_t)(e == n + 1 ? r : 0xff); hexraw(&v, 2); }
        put("\n");
        put("T\tstrtol_skip\t0\t100\t");
        for (c = 0; c < 256; ++c) { char n[3] = {(char)c, '7', 0}; char* e = 0; long r = nl(n, &e, 10); uint16_t v = (uint16_t)(r == 7 && e == n + 2); hexraw(&v, 2); }
        put("\n");
    }
    // Arguments outside the 16 bits wctype_t / wint_t carry.
    C("iswalpha", 'i'); I(0x10041); go();
    C("towlower", 'w'); I(0x10041); go();
    C("towupper", 'w'); I(0xffff0061); go();
    C("iswctype", 'i'); I(0x10041); I(0x10103); go();
    C("tolower", 'i'); I(0x141); go();
    C("toupper", 'i'); I(0x161); go();
    C("tolower", 'i'); I((U)-2); go();
    C("toupper", 'i'); I(0x12345); go();
    C("__toascii", 'i'); I(0x1c1); go();
    C("__isascii", 'i'); I(0x80); go();
    C("__iscsym", 'i'); I('_'); go();
    KC("isalpha", 'i'); I(0x100); go();
    KC("isalpha", 'i'); I((U)-2); go();
    KC("isdigit", 'i'); I(0x10030); go();
    KC("isspace", 'i'); I((U)-129); go();
    KC("isupper", 'i'); I(0x7fffffff); go();
    KC("__iscsym", 'i'); I(0x100); go();
}

// ---- conversions ---------------------------------------------------------------

static void run_conversions(void) {
    static const char* const s[] = {"  -123abc", "+42", "0x1F", "077", "2147483647", "2147483648",
        "-2147483648", "-2147483649", "4294967295", "4294967296", "99999999999999999999", "", "   ",
        "zz", "-", "0x", "\t\n\v\f\r 5", "1e5", "-0", "9223372036854775807", "9223372036854775808",
        "-9223372036854775809", "18446744073709551615", "18446744073709551616", "\xa0" "7", "0X7g"};
    static const int bases[] = {10, 0, 16, 8, 36, 2, 1, 37, -1};
    size_t i, b;
    for (i = 0; i < sizeof s / sizeof s[0]; ++i) {
        wchar_t w[40]; size_t j;
        for (j = 0; j <= strlen(s[i]); ++j) w[j] = (unsigned char)s[i][j];
        C("atoi", 'i'); A(s[i]); go();
        C("atol", 'i'); A(s[i]); go();
        C("_atoi64", 'q'); A(s[i]); go();
        C("_wtoi", 'i'); Wd(w); go();
        C("_wtol", 'i'); Wd(w); go();
        C("_wtoi64", 'q'); Wd(w); go();
        for (b = 0; b < 3; ++b) {
            C("strtol", 'i'); A(s[i]); O(); I((U)bases[b]); go();
            C("strtoul", 'i'); A(s[i]); O(); I((U)bases[b]); go();
            C("wcstol", 'i'); Wd(w); O(); I((U)bases[b]); go();
            C("wcstoul", 'i'); Wd(w); O(); I((U)bases[b]); go();
            C("_wcstoi64", 'q'); Wd(w); O(); I((U)bases[b]); go();
            C("_wcstoui64", 'q'); Wd(w); O(); I((U)bases[b]); go();
        }
    }
    {
        wchar_t w2[] = {0xff10, '1', 0};  // FULLWIDTH DIGIT ZERO
        wchar_t w3[] = {0x0661, 0x0662, 0};  // ARABIC-INDIC digits
        C("wcstol", 'i'); Wd(w2); O(); I(10); go();
        C("wcstol", 'i'); Wd(w3); O(); I(10); go();
        C("_wtoi", 'i'); Wd(w3); go();
        C("_wcstoi64", 'q'); Wd(w2); O(); I(0); go();
    }
    for (b = 3; b < sizeof bases / sizeof bases[0]; ++b) {
        C("strtol", 'i'); A("zz17"); O(); I((U)bases[b]); go();
        C("strtoul", 'i'); A("-10"); O(); I((U)bases[b]); go();
        C("wcstol", 'i'); Wd(L"zz17"); O(); I((U)bases[b]); go();
        C("_wcstoui64", 'q'); Wd(L"-10"); O(); I((U)bases[b]); go();
    }
    C("strtol", 'i'); A("12"); I(0); I(10); go();
    KC("strtol", 'i'); I(0); O(); I(10); go();
    KC("atoi", 'i'); I(0); go();
    C("abs", 'i'); I((U)-5); go();
    C("abs", 'i'); I(0x80000000u); go();
    C("labs", 'i'); I((U)-7); go();
    C("labs", 'i'); I(0x80000000u); go();
}

static void run_itoa(void) {
    static const char* const n32[] = {"_itoa", "_ltoa", "_ultoa", "_itow", "_ltow", "_ultow"};
    static const char* const n64[] = {"_i64toa", "_ui64toa", "_i64tow", "_ui64tow"};
    static const char* const s32[] = {"_itoa_s", "_ltoa_s", "_ultoa_s", "_itow_s", "_ltow_s", "_ultow_s"};
    static const char* const s64[] = {"_i64toa_s", "_ui64toa_s", "_i64tow_s", "_ui64tow_s"};
    static const uint32_t v32[] = {0, 123, 0xffffff85u, 0x80000000u, 0xffffffffu, 255};
    static const uint64_t v64[] = {0, 123, 0xffffffffffffff85ull, 0x8000000000000000ull, 0xffffffffffffffffull};
    static const int radix[] = {10, 16, 2, 36, 8};
    size_t i, v, r;
    for (i = 0; i < 6; ++i) {
        for (v = 0; v < 6; ++v) for (r = 0; r < 5; ++r) {
            C(n32[i], 'p'); I(v32[v]); Bf(80); I((U)radix[r]); go();
        }
        KC(n32[i], 'p'); I(5); Bf(8); I(1); go();
        KC(n32[i], 'p'); I(5); Bf(8); I(37); go();
        KC(n32[i], 'p'); I(5); Bf(8); I(0); go();
        KC(n32[i], 'p'); I(5); I(0); I(10); go();
        for (v = 0; v < 6; v += 2) { C(s32[i], 'i'); I(v32[v]); Bf(80); I(40); I(10); go(); }
        C(s32[i], 'i'); I(0xffffff85u); Bf(80); I(40); I(16); go();
        C(s32[i], 'i'); I(123); Bf(16); I(4); I(10); go();
        KC(s32[i], 'i'); I(123); Bf(16); I(3); I(10); go();
        KC(s32[i], 'i'); I(0xffffff85u); Bf(16); I(4); I(10); go();
        KC(s32[i], 'i'); I(123); I(0); I(4); I(10); go();
        KC(s32[i], 'i'); I(123); Bf(16); I(0); I(10); go();
        KC(s32[i], 'i'); I(123); Bf(16); I(8); I(1); go();
        KC(s32[i], 'i'); I(123); Bf(16); I(8); I(37); go();
    }
    for (i = 0; i < 4; ++i) {
        for (v = 0; v < 5; ++v) for (r = 0; r < 5; ++r) {
            C(n64[i], 'p'); Q(v64[v]); Bf(160); I((U)radix[r]); go();
        }
        KC(n64[i], 'p'); Q(5); Bf(8); I(1); go();
        KC(n64[i], 'p'); Q(5); Bf(8); I(37); go();
        for (v = 0; v < 5; v += 2) { C(s64[i], 'i'); Q(v64[v]); Bf(160); I(70); I(10); go(); }
        C(s64[i], 'i'); Q(123); Bf(16); I(4); I(10); go();
        KC(s64[i], 'i'); Q(123); Bf(16); I(3); I(10); go();
        KC(s64[i], 'i'); Q(0xffffffffffffff85ull); Bf(16); I(4); I(10); go();
        KC(s64[i], 'i'); Q(123); I(0); I(4); I(10); go();
        KC(s64[i], 'i'); Q(123); Bf(16); I(8); I(1); go();
    }
}

static void run_mbcs(void) {
    C("mbstowcs", 'z'); Bf(16); A("abc"); I(8); go();
    C("mbstowcs", 'z'); Bf(16); A("abc"); I(2); go();
    C("mbstowcs", 'z'); Bf(16); A("abc"); I(3); go();
    C("mbstowcs", 'z'); I(0); A("abcde"); I(0); go();
    C("mbstowcs", 'z'); I(0); A("abcde"); I(2); go();
    C("mbstowcs", 'z'); Bf(16); A("\xe4\x80\x9f\xff"); I(8); go();
    C("mbstowcs", 'z'); Bf(16); A(""); I(8); go();
    C("mbstowcs", 'z'); Bf(16); A("abc"); I(0); go();
    KC("mbstowcs", 'z'); Bf(16); I(0); I(8); go();
    C("wcstombs", 'z'); Bf(16); Wd(L"abc"); I(8); go();
    C("wcstombs", 'z'); Bf(16); Wd(L"abc"); I(2); go();
    C("wcstombs", 'z'); Bf(16); Wd(L"abc"); I(3); go();
    C("wcstombs", 'z'); I(0); Wd(L"abcde"); I(0); go();
    C("wcstombs", 'z'); I(0); Wd(L"ab\x00e4\x4e00"); I(0); go();
    C("wcstombs", 'z'); Bf(16); Wd(L"\x00e4\x20ac\x4e00\xd800"); I(8); go();
    C("wcstombs", 'z'); Bf(16); Wd(L"abc"); I(0); go();
    KC("wcstombs", 'z'); Bf(16); I(0); I(8); go();
}

static void run_paths(void) {
    static const char* const p[] = {"C:\\dir\\sub\\file.ext", "file", "\\\\server\\share\\a.b.c",
        "dir/file.", "C:", "", "C:file.txt", ".\\.hidden", "a.b\\c", "C:\\dir\\"};
    size_t i;
    for (i = 0; i < sizeof p / sizeof p[0]; ++i) {
        wchar_t w[64]; size_t j;
        for (j = 0; j <= strlen(p[i]); ++j) w[j] = (unsigned char)p[i][j];
        C("_splitpath", 'v'); A(p[i]); Bf(8); Bf(32); Bf(32); Bf(16); go();
        C("_splitpath", 'v'); A(p[i]); I(0); Bf(32); I(0); Bf(16); go();
        C("_splitpath_s", 'i'); A(p[i]); Bf(8); I(3); Bf(32); I(32); Bf(32); I(32); Bf(16); I(16); go();
        C("_wsplitpath_s", 'i'); Wd(w); Bf(8); I(3); Bf(64); I(32); Bf(64); I(32); Bf(32); I(16); go();
    }
    C("_splitpath_s", 'i'); A("C:\\d\\f.e"); I(0); I(0); Bf(32); I(32); I(0); I(0); I(0); I(0); go();
    KC("_splitpath_s", 'i'); A("C:\\dir\\f.e"); Bf(8); I(3); Bf(32); I(4); Bf(32); I(32); Bf(16); I(16); go();
    KC("_splitpath_s", 'i'); A("C:\\d\\f.ext"); Bf(8); I(3); Bf(32); I(32); Bf(32); I(32); Bf(16); I(4); go();
    KC("_splitpath_s", 'i'); A("C:\\d\\f.e"); Bf(8); I(2); Bf(32); I(32); Bf(32); I(32); Bf(16); I(16); go();
    KC("_splitpath_s", 'i'); I(0); Bf(8); I(3); Bf(32); I(32); Bf(32); I(32); Bf(16); I(16); go();
    KC("_splitpath_s", 'i'); A("x"); I(0); I(3); Bf(32); I(32); Bf(32); I(32); Bf(16); I(16); go();
    KC("_splitpath", 'v'); I(0); Bf(8); Bf(32); Bf(32); Bf(16); go();
    C("_makepath_s", 'i'); Bf(64); I(64); A("C"); A("\\dir"); A("file"); A("ext"); go();
    C("_makepath_s", 'i'); Bf(64); I(64); A("C:"); A("dir\\"); A("file"); A(".ext"); go();
    C("_makepath_s", 'i'); Bf(64); I(64); I(0); I(0); A("file"); I(0); go();
    C("_makepath_s", 'i'); Bf(64); I(64); A(""); A("d/"); A(""); A(""); go();
    C("_makepath_s", 'i'); Bf(64); I(64); A("CD"); A("d"); A("f"); A("e"); go();
    KC("_makepath_s", 'i'); Bf(64); I(5); A("C"); A("\\dir"); A("file"); A("ext"); go();
    KC("_makepath_s", 'i'); I(0); I(64); A("C"); A("\\dir"); A("file"); A("ext"); go();
    KC("_makepath_s", 'i'); Bf(64); I(0); A("C"); A("\\dir"); A("file"); A("ext"); go();
    C("_wmakepath_s", 'i'); Bf(128); I(64); Wd(L"C"); Wd(L"\\dir"); Wd(L"file"); Wd(L"ext"); go();
    C("_wmakepath_s", 'i'); Bf(128); I(64); Wd(L"C:"); Wd(L"dir/"); Wd(L"file"); Wd(L".ext"); go();
    KC("_wmakepath_s", 'i'); Bf(128); I(5); Wd(L"C"); Wd(L"\\dir"); Wd(L"file"); Wd(L"ext"); go();
}

// ---- printf --------------------------------------------------------------------

static void pf_cases(const char* name, int kind) {
    // kind 0: (buf, fmt, ...)   1: (buf, count, fmt, ...)   2: (buf, size, count, fmt, ...)
    //      3: (fmt, va_list) count-only   4/5/6: v* forms of 0/1/2
    // wide picks the format and buffer character size.
    int wide = name[1] == 'w' || name[2] == 'w' || name[3] == 'w' || name[4] == 'w' ||
               strstr(name, "wprintf") != 0;
    struct { const char* f; int na; uint64_t a[4]; int q[4]; } cases[] = {
        {"%d %i %u %x %X %o", 4, {(U)-5, 7, 0xffffffff, 255}, {0}},
        {"[%5d|%-5d|%05d|%+d|% d]", 4, {42, 42, 42, 42}, {0}},
        {"%ld %lld %I64d %I32x", 4, {(U)-1, 0x123456789ull, 0xffffffffffffffffull, 0xabc}, {0, 1, 1, 0}},
        {"%Id %Ix %hd %hhx", 4, {(U)-1, 0x1234, 0x12345, 0x1ff}, {0}},
        {"%#x %#o %#X %.3d %.0d|", 4, {255, 8, 255, 5}, {0}},
        {"%p %P", 2, {0x1234abcd, 0x1234abcd}, {0}},
        {"%%|%y|%5%|", 0, {0}, {0}},
        {"%*d|%-*d|%.*d", 4, {6, 3, (U)-4, 7}, {0}},
        {"%f %e %g", 3, {0x3ff8000000000000ull, 0x3ff8000000000000ull, 0x3ff8000000000000ull}, {1, 1, 1}},
        {"%.2f|%10.3e|%G|%a", 4, {0x400921fb54442d18ull, 0x400921fb54442d18ull, 0x7ff0000000000000ull, 0x3ff0000000000000ull}, {1, 1, 1, 1}},
        {"%lu %llu %lx", 3, {0xffffffff, 0xffffffffffffffffull, 0xabcdef}, {0, 1, 0}},
        {"%I %I6 %I64", 0, {0}, {0}},
        {"%z %zd %td %jd", 3, {(U)-2, (U)-3, (U)-4}, {0}},
        {"%Lf|%lf", 2, {0x3ff8000000000000ull, 0x3ff8000000000000ull}, {1, 1}},
        {"%3c|%-3c|%c", 3, {'a', 'b', 0x141}, {0}},
        {"%x %X", 2, {0x7fffffff, 0x80000000}, {0}},
        {"%-08d|%+05d|%+.3x", 3, {(U)-12, 12, 255}, {0}},
        {"%n", 0, {0}, {0}},
    };
    size_t i;
    unsigned bsize = wide ? 2 : 1;
    for (i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        wchar_t wf[64]; size_t j; int k;
        size_t cnt;
        for (j = 0; j <= strlen(cases[i].f); ++j) wf[j] = (unsigned char)cases[i].f[j];
        KC(name, 'i');
        if (kind != 3) Bf(80 * bsize);
        if (kind == 1 || kind == 4 + 1) I(79);
        if (kind == 2 || kind == 4 + 2) { I(80); I((U)-1); }
        if (wide) Wd(wf); else A(cases[i].f);
        if (kind >= 3) L();
        if (strcmp(cases[i].f, "%n") == 0) { Bf(8); }
        for (k = 0; k < cases[i].na; ++k) { if (cases[i].q[k]) Q(cases[i].a[k]); else I((U)cases[i].a[k]); }
        go();
        (void)cnt;
    }
    // Strings: %s %S %ws %hs %ls %wc %C %hc and NULL; %Z %wZ.
    {
        int fi = kind == 3 ? 0 : kind == 1 || kind == 5 ? 2 : kind == 2 || kind == 6 ? 3 : 1;
        int si;
        const char* sf[] = {"%s|%-6s|%.2s|%6.1s", "%S|%hs|%ls|%ws", "%c%C%hc%lc%wc", "%s|%S", "%Z|%wZ", "%wZ|%Z", "%Z", "%10Z|%-8wZ|%.2Z"};
        for (si = 0; si < 8; ++si) {
            wchar_t wf[40]; size_t j; int base = 0;
            for (j = 0; j <= strlen(sf[si]); ++j) wf[j] = (unsigned char)sf[si][j];
            KC(name, 'i');
            if (kind != 3) { Bf(80 * bsize); base++; }
            if (kind == 1 || kind == 5) { I(79); base++; }
            if (kind == 2 || kind == 6) { I(80); I((U)-1); base += 2; }
            if (wide) Wd(wf); else A(sf[si]);
            base++;
            if (kind >= 3) { L(); base++; }
            switch (si) {
            case 0: if (wide) { Wd(L"abc"); Wd(L"de"); Wd(L"xyz"); Wd(L"pq"); } else { A("abc"); A("de"); A("xyz"); A("pq"); } break;
            case 1: if (wide) { A("nar"); A("hs"); Wd(L"ls"); Wd(L"ws"); } else { Wd(L"wid\x00e4\x4e00"); A("hs"); Wd(L"ls"); Wd(L"ws"); } break;
            case 2: I('a'); I(0x4e00); I(0x162); I(0x00e4); I('w'); break;
            case 3: I(0); I(0); break;
            case 4: Hn("ansiXX", 6, 10); Hn(L"uniYY", 10, 16); Ustr(base, 4, 6); Ustr(base + 1, 6, 10); break;
            case 5: Hn(L"uniYY", 10, 16); Hn("ansiXX", 6, 10); Ustr(base, 6, 10); Ustr(base + 1, 4, 6); break;
            case 6: I(0); break;
            case 7: Hn("ansiXX", 6, 10); Hn(L"uniYY", 10, 16); Ustr(base, 4, 6); Ustr(base + 1, 6, 10); Ustr(base, 4, 6); break;
            }
            // The va_list form: the pointer args after L() go into the list; the
            // STRING structs (u args) refer back to buffers by index.
            go();
            (void)fi;
        }
    }
}

// Edge cases of the conversion rules, narrow and wide output.
static void pf_extra(const char* name) {
    int wide = strstr(name, "wprintf") != 0;
    struct { const char* f; int na; uint64_t a[6]; } cases[] = {
        {"%hhd|%hhu|%hd", 3, {300, 300, 70000}},
        {"%#p|%#c|%+u|%+x|% x", 5, {0x12ab, 'q', 5, 5, 5}},
        {"%-#10x|%#.0o|%.0x|%#x|%#o", 5, {255, 0, 0, 0, 0}},
        {"%C|%wc|%lc|%c", 4, {0x20ac, 0x20ac, 0x4e00, 0x80}},
        {"[%c]|[%5c]|[%C]", 3, {0, 0, 0}},
        {"%Ld|%Lx|%wd|%Fd|%Nd", 5, {7, 255, 9, 3, 4}},
        {"%2147483648d|x", 1, {5}},
        {"%.2147483648d|x", 1, {5}},
        {"%1000d", 1, {1}},
        {"%Iu|%I32u|%I64u|%I6", 3, {0xffffffff, 0xffffffff, 0xffffffff}},
        {"%y%d", 1, {9}},
        {"%5y|%-5%|%05%", 0, {0}},
        {"%#s|%05s|%+s", 3, {0, 0, 0}},
        {"%hs|%hS|%lS|%wS", 4, {0, 0, 0, 0}},
        {"%td|%tx|%jx|%zx", 4, {(U)-1, 0x10, 0x11, 0x12}},
        {"%lld|%ll", 1, {7}},
        {"%l%|%h|%I|%w|%L|", 0, {0}},
        {"%*.*d|%-*.*d", 4, {(U)-6, 3, 4, 5}},
        {"%Z|%lZ|%hZ|%wZ", 4, {0, 0, 0, 0}},
        {"%T|%Ts|%t|%j|%z", 1, {0}},
    };
    size_t i;
    for (i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        wchar_t wf[64]; size_t j; int k;
        for (j = 0; j <= strlen(cases[i].f); ++j) wf[j] = (unsigned char)cases[i].f[j];
        KC(name, 'i');
        Bf(2100);
        if (wide) Wd(wf); else A(cases[i].f);
        for (k = 0; k < cases[i].na; ++k) I((U)cases[i].a[k]);
        go();
    }
    // Strings for the remaining width conversions (index 2 = first arg).
    KC(name, 'i'); Bf(200); if (wide) Wd(L"%s|%S"); else A("%s|%S");
    if (wide) { Wd(L"\x20ac\x00e4\x4e00"); A("\x80\xe4\x9f"); } else { A("\x80\xe4\x9f"); Wd(L"\x20ac\x00e4\x4e00\xd800"); } go();
    KC(name, 'i'); Bf(200); if (wide) Wd(L"%lZ|%hZ"); else A("%lZ|%hZ");
    Hn("ansiXX", 6, 10); Hn(L"uniYY", 10, 16); Ustr(3, 6, 10); Ustr(3, 6, 10); go();
    KC(name, 'i'); Bf(200); if (wide) Wd(L"%Z|%wZ"); else A("%Z|%wZ");
    Hn("an\0si", 5, 8); Hn(L"un\0iY", 10, 16); Ustr(2, 5, 8); Ustr(3, 10, 16); go();
    KC(name, 'i'); Bf(200); if (wide) Wd(L"%Z|%wZ"); else A("%Z|%wZ");
    Hn("x", 1, 4); Ustr(2, 0, 0); Ustr(2, 0, 0); go();
    KC(name, 'i'); Bf(200); if (wide) Wd(L"%wZ"); else A("%wZ");
    Hn(L"abc", 6, 8); Ustr(2, 3, 6); go();
}

static void run_printf(void) {
    pf_extra("sprintf");
    pf_extra("swprintf");
    pf_cases("sprintf", 0);
    pf_cases("swprintf", 0);
    pf_cases("_swprintf", 0);
    pf_cases("_snprintf", 1);
    pf_cases("_snwprintf", 1);
    pf_cases("sprintf_s", 1);
    pf_cases("swprintf_s", 1);
    pf_cases("_snprintf_s", 2);
    pf_cases("_snwprintf_s", 2);
    pf_cases("vsprintf", 4);
    pf_cases("_vswprintf", 4);
    pf_cases("_vsnprintf", 5);
    pf_cases("_vsnwprintf", 5);
    pf_cases("vsprintf_s", 5);
    pf_cases("vswprintf_s", 5);
    pf_cases("_vsnprintf_s", 6);
    pf_cases("_vsnwprintf_s", 6);
    pf_cases("_vscprintf", 3);
    pf_cases("_vscwprintf", 3);
    // Truncation and termination.
    C("_snprintf", 'i'); Bf(8); I(5); A("hello"); go();
    C("_snprintf", 'i'); Bf(8); I(4); A("hello"); go();
    C("_snprintf", 'i'); Bf(8); I(0); A("hello"); go();
    C("_snprintf", 'i'); I(0); I(0); A("hello"); go();
    C("_snprintf", 'i'); Bf(8); I(6); A("hello"); go();
    C("_snprintf", 'i'); Bf(8); I(4); A("%s"); A("hello"); go();
    C("_snprintf", 'i'); Bf(8); I((U)-1); A("hey"); go();
    KC("_snprintf", 'i'); Bf(8); I(4); I(0); go();
    KC("_snprintf", 'i'); I(0); I(4); A("x"); go();
    C("_vsnprintf", 'i'); Bf(8); I(3); A("%d"); L(); I(12345); go();
    C("_vsnprintf", 'i'); I(0); I(0); A("%d"); L(); I(12345); go();
    C("_snwprintf", 'i'); Bf(16); I(5); Wd(L"hello"); go();
    C("_snwprintf", 'i'); Bf(16); I(4); Wd(L"hello"); go();
    C("_snwprintf", 'i'); I(0); I(0); Wd(L"hello"); go();
    C("_vsnwprintf", 'i'); Bf(16); I(3); Wd(L"%d"); L(); I(12345); go();
    C("_snprintf_s", 'i'); Bf(8); I(8); I((U)-1); A("hello world"); go();
    C("_snprintf_s", 'i'); Bf(8); I(8); I(3); A("hello"); go();
    C("_snprintf_s", 'i'); Bf(8); I(8); I(7); A("hello"); go();
    C("_snprintf_s", 'i'); Bf(8); I(6); I((U)-1); A("hello"); go();
    KC("_snprintf_s", 'i'); Bf(8); I(4); I(5); A("hello"); go();
    KC("_snprintf_s", 'i'); Bf(8); I(4); I(10); A("hello"); go();
    KC("_snprintf_s", 'i'); Bf(8); I(0); I(1); A("hello"); go();
    KC("_snprintf_s", 'i'); I(0); I(8); I(1); A("hello"); go();
    KC("_snprintf_s", 'i'); Bf(8); I(8); I(1); I(0); go();
    C("_snwprintf_s", 'i'); Bf(16); I(8); I((U)-1); Wd(L"hello world"); go();
    KC("_snwprintf_s", 'i'); Bf(16); I(4); I(5); Wd(L"hello"); go();
    C("sprintf_s", 'i'); Bf(8); I(6); A("hello"); go();
    KC("sprintf_s", 'i'); Bf(8); I(5); A("hello"); go();
    KC("sprintf_s", 'i'); Bf(8); I(0); A("x"); go();
    KC("sprintf_s", 'i'); I(0); I(8); A("x"); go();
    KC("sprintf_s", 'i'); Bf(8); I(8); I(0); go();
    KC("sprintf_s", 'i'); Bf(8); I(8); A("%y"); go();
    KC("swprintf_s", 'i'); Bf(16); I(5); Wd(L"hello"); go();
    KC("vsprintf_s", 'i'); Bf(8); I(5); A("hello"); L(); go();
    KC("_vsnprintf_s", 'i'); Bf(8); I(4); I(5); A("hello"); L(); go();
    KC("sprintf", 'i'); I(0); A("x"); go();
    KC("sprintf", 'i'); Bf(8); I(0); go();
    KC("_vscprintf", 'i'); I(0); L(); go();
    C("_vscprintf", 'i'); A("%s%d"); L(); A("abcd"); I(1234); go();
    C("sprintf", 'i'); Bf(80); A("%s"); I(0); go();
    C("sprintf", 'i'); Bf(80); A("%.1s|%.0s|%5.3s|"); A("xyz"); A("abc"); A("hello"); go();
    C("sprintf", 'i'); Bf(80); A("%x %o %u"); Q(0x1122334455667788ull); go();
}

// ---- scanf ---------------------------------------------------------------------

static void run_scanf(void) {
    KC("sscanf", 'i'); A("12 abc 0x1f"); A("%d %s %x"); Bf(4); Bf(16); Bf(4); go();
    KC("sscanf", 'i'); A("  -7z"); A("%i%c"); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("010 0x10 10"); A("%i %i %i"); Bf(4); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("abcxyz123"); A("%[a-c]%[^0-9]%2d"); Bf(16); Bf(16); Bf(4); go();
    KC("sscanf", 'i'); A("1.5 2e3"); A("%f %lf"); Bf(4); Bf(8); go();
    KC("sscanf", 'i'); A("hello"); A("%3s%n"); Bf(16); Bf(4); go();
    KC("sscanf", 'i'); A(""); A("%d"); Bf(4); go();
    KC("sscanf", 'i'); A("x"); A("%d"); Bf(4); go();
    KC("sscanf", 'i'); A("12 34"); A("%*d %d"); Bf(4); go();
    KC("sscanf", 'i'); A("123456789012"); A("%I64d"); Bf(8); go();
    KC("sscanf", 'i'); A("4294967296 -1"); A("%u %lu"); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("ab"); A("%S"); Bf(16); go();
    KC("sscanf", 'i'); A("ab"); A("%lc%hc"); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("7%x"); A("%d%%x"); Bf(4); go();
    KC("sscanf", 'i'); A("ffZ"); A("%x%c"); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("0x"); A("%x"); Bf(4); go();
    KC("sscanf", 'i'); A("12"); A("%hd%hhd"); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("abc def"); A("%s"); Bf(16); go();
    KC("sscanf_s", 'i'); A("hello world"); A("%s %s"); Bf(16); I(16); Bf(16); I(3); go();
    KC("sscanf_s", 'i'); A("xy"); A("%c%c"); Bf(4); I(1); Bf(4); I(1); go();
    KC("sscanf_s", 'i'); A("abc"); A("%[a-z]"); Bf(16); I(2); go();
    KC("sscanf_s", 'i'); A("42"); A("%d"); Bf(4); go();
    KC("sscanf_s", 'i'); I(0); A("%d"); Bf(4); go();
    KC("sscanf_s", 'i'); A("1"); I(0); Bf(4); go();
    KC("sscanf", 'i'); I(0); A("%d"); Bf(4); go();
    KC("_snscanf_s", 'i'); A("12345"); I(3); A("%d"); Bf(4); go();
    KC("_snscanf_s", 'i'); A("ab cd"); I(5); A("%s %s"); Bf(8); I(8); Bf(8); I(8); go();
    KC("_snscanf_s", 'i'); A("12"); I(0); A("%d"); Bf(4); go();
    KC("swscanf_s", 'i'); Wd(L"12 abc"); Wd(L"%d %s"); Bf(4); Bf(32); I(16); go();
    KC("swscanf_s", 'i'); Wd(L"ab"); Wd(L"%S"); Bf(16); I(16); go();
    KC("swscanf_s", 'i'); Wd(L"\x00e4\x4e00 z"); Wd(L"%s %c"); Bf(32); I(16); Bf(4); I(1); go();
    KC("swscanf_s", 'i'); Wd(L"1.25"); Wd(L"%f"); Bf(4); go();
    KC("_snwscanf_s", 'i'); Wd(L"12345"); I(2); Wd(L"%d"); Bf(4); go();
    KC("_snwscanf_s", 'i'); Wd(L"ab cd"); I(10); Wd(L"%s"); Bf(16); I(8); go();
    // Conversion rules in more detail.
    KC("sscanf", 'i'); A("300 -5 077 0X1a"); A("%hhd %u %o %X"); Bf(4); Bf(4); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("abcdef"); A("%3c%2c"); Bf(8); Bf(8); go();
    KC("sscanf", 'i'); A("]x-y"); A("%[]x]%[-y]"); Bf(8); Bf(8); go();
    KC("sscanf", 'i'); A("zyx"); A("%[z-a]"); Bf(8); go();
    KC("sscanf", 'i'); A("a1"); A("%[^]"); Bf(8); go();
    KC("sscanf", 'i'); A("ab"); A("a%*n%n"); Bf(4); go();
    KC("sscanf", 'i'); A("1 2"); A("%d,%d"); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("   "); A(" %d"); Bf(4); go();
    KC("sscanf", 'i'); A("1"); A("%*d%d"); Bf(4); go();
    KC("sscanf", 'i'); A("-"); A("%d"); Bf(4); go();
    KC("sscanf", 'i'); A("+x"); A("%i"); Bf(4); go();
    KC("sscanf", 'i'); A("0x1g"); A("%i%c"); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("08"); A("%i%c"); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("12345678901"); A("%d"); Bf(4); go();
    KC("sscanf", 'i'); A("123456789012345678901"); A("%lld|"); Bf(8); go();
    KC("sscanf", 'i'); A("ff 10 7"); A("%I32x %Id %I64u"); Bf(4); Bf(8); Bf(8); go();
    KC("sscanf", 'i'); A("12abc"); A("%5[a-z0-9]"); Bf(8); go();
    KC("sscanf", 'i'); A("1234"); A("%2d%d"); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("abc"); A("%ws"); Bf(16); go();
    KC("sscanf", 'i'); A("x y"); A("%c %C"); Bf(4); Bf(4); go();
    KC("sscanf", 'i'); A("12"); A("%p"); Bf(8); go();
    KC("sscanf", 'i'); A("a"); A("%"); Bf(4); go();
    KC("sscanf", 'i'); A("1"); A("%y"); Bf(4); go();
    KC("sscanf", 'i'); A("\x80\xe4"); A("%S"); Bf(16); go();
    KC("sscanf", 'i'); A("\x80"); A("%C"); Bf(4); go();
    KC("sscanf", 'i'); A("5"); A("%0d"); Bf(4); go();
    KC("sscanf", 'i'); A(" x"); A("x"); go();
    KC("sscanf", 'i'); A("x"); A(" x%d"); Bf(4); go();
    KC("swscanf_s", 'i'); Wd(L"abcd"); Wd(L"%S"); Bf(16); I(16); go();
    KC("swscanf_s", 'i'); Wd(L"abcd ef"); Wd(L"%S %d"); Bf(16); I(2); Bf(4); go();
    KC("swscanf_s", 'i'); Wd(L"ab"); Wd(L"%hs"); Bf(16); I(16); go();
    KC("swscanf_s", 'i'); Wd(L"\x20ac\x00e4"); Wd(L"%S"); Bf(16); I(16); go();
    KC("swscanf_s", 'i'); Wd(L"\x20ac"); Wd(L"%C"); Bf(4); I(4); go();
    KC("swscanf_s", 'i'); Wd(L"xyz"); Wd(L"%2c"); Bf(16); I(3); go();
    KC("swscanf_s", 'i'); Wd(L"xyz"); Wd(L"%2c"); Bf(16); I(1); go();
    KC("swscanf_s", 'i'); Wd(L"\xff10"); Wd(L"%d"); Bf(4); go();
    KC("sscanf_s", 'i'); A("abcd"); A("%S"); Bf(16); I(16); go();
    KC("sscanf_s", 'i'); A("abcd"); A("%S"); Bf(16); I(2); go();
    KC("sscanf_s", 'i'); A("abc"); A("%s"); Bf(16); I(0); go();
    KC("sscanf_s", 'i'); A("abc"); A("%2c"); Bf(16); I(1); go();
    KC("sscanf_s", 'i'); A("abc"); A("%*s%n"); Bf(4); go();
    KC("_snscanf_s", 'i'); A("ab"); I(1); A("%s"); Bf(8); I(8); go();
    KC("_snscanf_s", 'i'); A("12 34"); I(4); A("%d %d"); Bf(4); Bf(4); go();
    KC("_snwscanf_s", 'i'); Wd(L"1 2"); I(1); Wd(L"%d %d"); Bf(4); Bf(4); go();
}

// ---- search and sort -----------------------------------------------------------

static void run_sort(void) {
    static const int arr[] = {5, 3, 9, 1, 5, 7, 2, 8, 6, 4, 0, 5};
    static const int many[] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 3, 3, 1, 9, 4, 4, 2, 7, 7, 0, 6, 5, 1, 8};
    static const int sorted[] = {1, 3, 5, 7, 9, 11, 13};
    int key;
    C("qsort", 'v'); Bx(arr, sizeof arr, sizeof arr); I(12); I(4); F(0); go();
    C("qsort", 'v'); Bx(many, sizeof many, sizeof many); I(24); I(4); F(0); go();
    C("qsort", 'v'); Bx(arr, sizeof arr, sizeof arr); I(1); I(4); F(0); go();
    C("qsort", 'v'); Bx(arr, sizeof arr, sizeof arr); I(0); I(4); F(0); go();
    C("qsort", 'v'); Bx(arr, sizeof arr, sizeof arr); I(6); I(8); F(0); go();
    C("qsort", 'v'); Bx(arr, sizeof arr, sizeof arr); I(3); I(0); F(0); go();
    KC("qsort", 'v'); I(0); I(3); I(4); F(0); go();
    KC("qsort", 'v'); Bx(arr, sizeof arr, sizeof arr); I(3); I(4); I(0); go();
    C("qsort_s", 'v'); Bx(arr, sizeof arr, sizeof arr); I(12); I(4); F(1); Bx("\0\0\0\0", 4, 4); go();
    C("qsort_s", 'v'); Bx(many, sizeof many, sizeof many); I(24); I(4); F(1); I(0); go();
    C("qsort_s", 'v'); Bx(arr, sizeof arr, sizeof arr); I(0); I(4); F(1); I(0); go();
    KC("qsort_s", 'v'); I(0); I(3); I(4); F(1); I(0); go();
    KC("qsort_s", 'v'); Bx(arr, sizeof arr, sizeof arr); I(3); I(0); F(1); I(0); go();
    KC("qsort_s", 'v'); Bx(arr, sizeof arr, sizeof arr); I(3); I(4); I(0); I(0); go();
    for (key = 0; key <= 14; key += 1) {
        C("bsearch", 'p'); Bx(&key, 4, 4); Bx(sorted, sizeof sorted, sizeof sorted); I(7); I(4); F(0); go();
    }
    C("bsearch", 'p'); Bx(&key, 4, 4); Bx(sorted, sizeof sorted, sizeof sorted); I(0); I(4); F(0); go();
    key = 7;
    C("bsearch_s", 'p'); Bx(&key, 4, 4); Bx(sorted, sizeof sorted, sizeof sorted); I(7); I(4); F(1); Bx("\0\0\0\0", 4, 4); go();
    key = 8;
    C("bsearch_s", 'p'); Bx(&key, 4, 4); Bx(sorted, sizeof sorted, sizeof sorted); I(7); I(4); F(1); I(0); go();
    KC("bsearch_s", 'p'); Bx(&key, 4, 4); I(0); I(7); I(4); F(1); I(0); go();
    KC("bsearch_s", 'p'); Bx(&key, 4, 4); Bx(sorted, sizeof sorted, sizeof sorted); I(7); I(0); F(1); I(0); go();
    KC("bsearch_s", 'p'); Bx(&key, 4, 4); Bx(sorted, sizeof sorted, sizeof sorted); I(7); I(4); I(0); I(0); go();
    KC("bsearch", 'p'); Bx(&key, 4, 4); I(0); I(7); I(4); F(0); go();
    key = 9;
    { unsigned n = 12;
      C("_lfind", 'p'); Bx(&key, 4, 4); Bx(arr, sizeof arr, sizeof arr); Bx(&n, 4, 4); I(4); F(0); go();
      key = 42;
      C("_lfind", 'p'); Bx(&key, 4, 4); Bx(arr, sizeof arr, sizeof arr); Bx(&n, 4, 4); I(4); F(0); go();
      n = 0;
      C("_lfind", 'p'); Bx(&key, 4, 4); Bx(arr, sizeof arr, sizeof arr); Bx(&n, 4, 4); I(4); F(0); go();
      KC("_lfind", 'p'); Bx(&key, 4, 4); Bx(arr, sizeof arr, sizeof arr); I(0); I(4); F(0); go();
      n = 3;
      KC("_lfind", 'p'); Bx(&key, 4, 4); Bx(arr, sizeof arr, sizeof arr); Bx(&n, 4, 4); I(4); I(0); go();
      KC("_lfind", 'p'); Bx(&key, 4, 4); I(0); Bx(&n, 4, 4); I(4); F(0); go();
    }
}

// ---- math ----------------------------------------------------------------------

static uint64_t bits(double d) { uint64_t b; memcpy(&b, &d, 8); return b; }
static double dbl(uint64_t b) { double d; memcpy(&d, &b, 8); return d; }

static void run_math(void) {
    static const uint64_t v[] = {0, 0x8000000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull,
        0x3fe0000000000000ull, 0x4000000000000000ull, 0x4024000000000000ull, 0x7e37e43c8800759cull,
        0xfe37e43c8800759cull, 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull,
        0xfff8000000000000ull, 0x7ff4000000000000ull, 0x0000000000000001ull, 0x000fffffffffffffull,
        0x400921fb54442d18ull, 0x3ff921fb54442d18ull, 0x4341c37937e08000ull, 0x3fb999999999999aull,
        0xc00c000000000000ull, 0x3fefffffffffffffull, 0x4086232bdd7abcd2ull, 0x7fefffffffffffffull,
        0x43e0000000000000ull, 0x4415af1d78b58c40ull, 0x3e45798ee2308c3aull, 0xc0590ccccccccccdull};
    static const char* const one[] = {"atan", "ceil", "cos", "fabs", "floor", "log", "sin", "sqrt", "tan"};
    static const uint64_t p[][2] = {{0x4000000000000000ull, 0x4024000000000000ull}, {0xc000000000000000ull, 0x4008000000000000ull},
        {0xc000000000000000ull, 0x3fe0000000000000ull}, {0, 0}, {0, 0xbff0000000000000ull}, {0x8000000000000000ull, 0xbff0000000000000ull},
        {0x3ff0000000000000ull, 0x7ff8000000000000ull}, {0x7ff8000000000000ull, 0}, {0xbff0000000000000ull, 0x7ff0000000000000ull},
        {0x3fe0000000000000ull, 0xfff0000000000000ull}, {0x4024000000000000ull, 0x4073400000000000ull}, {0x4024000000000000ull, 0xc073400000000000ull},
        {0x7ff0000000000000ull, 0x3fe0000000000000ull}, {0xfff0000000000000ull, 0x4008000000000000ull}, {0xfff0000000000000ull, 0xc008000000000000ull},
        {0x3ff199999999999aull, 0x4059000000000000ull}, {0x400921fb54442d18ull, 0x400921fb54442d18ull}, {0x3ff0000000000000ull, 0x7ff0000000000000ull},
        {0x0000000000000001ull, 0x3fe0000000000000ull}, {0x4000000000000000ull, 0x408f400000000000ull}};
    size_t i, j;
    if (child_mode) return;
    for (i = 0; i < sizeof one / sizeof one[0]; ++i) {
        D1 f = (D1)fn(one[i]);
        for (j = 0; j < sizeof v / sizeof v[0]; ++j) {
            double r; unsigned e;
            *nterr() = 0x1234;
            r = f(dbl(v[j]));
            e = (unsigned)*nterr();
            put("m\t"); put(one[i]); tab(++ccase); tab(v[j]); tab(0); tab(bits(r)); tab(e); put("\n");
        }
    }
    for (i = 0; i < 2; ++i) {
        D2 f = (D2)fn(i ? "atan2" : "pow");
        for (j = 0; j < sizeof p / sizeof p[0]; ++j) {
            double r; unsigned e;
            *nterr() = 0x1234;
            r = f(dbl(p[j][0]), dbl(p[j][1]));
            e = (unsigned)*nterr();
            put("m\t"); put(i ? "atan2" : "pow"); tab(++ccase); tab(p[j][0]); tab(p[j][1]); tab(bits(r)); tab(e); put("\n");
        }
        for (j = 0; j < sizeof v / sizeof v[0]; j += 3) {
            double r; unsigned e;
            *nterr() = 0x1234;
            r = f(dbl(v[j]), dbl(v[(j * 7 + 3) % (sizeof v / sizeof v[0])]));
            e = (unsigned)*nterr();
            put("m\t"); put(i ? "atan2" : "pow"); tab(++ccase); tab(v[j]); tab(v[(j * 7 + 3) % (sizeof v / sizeof v[0])]); tab(bits(r)); tab(e); put("\n");
        }
    }
#ifdef __i386__
    // x87 register forms: argument(s) on the FPU stack, result in ST(0).
    {
        static const char* const ci[] = {"_CIcos", "_CIlog", "_CIsin", "_CIsqrt", "_CIpow"};
        for (i = 0; i < 5; ++i) {
            void* f = (void*)fn(ci[i]);
            size_t n = i == 4 ? sizeof p / sizeof p[0] : sizeof v / sizeof v[0];
            for (j = 0; j < n; ++j) {
                double a = dbl(i == 4 ? p[j][0] : v[j]), b = dbl(i == 4 ? p[j][1] : 0), r;
                unsigned short sw0, sw1;
                unsigned e;
                unsigned char env[28];
                *nterr() = 0x1234;
                if (i == 4) {
                    __asm__ __volatile__("fnstenv %6\n\tfldcw 0(%7)\n\tfnstsw %1\n\tfldl %3\n\tfldl %4\n\tcall *%5\n\tfstl %0\n\tfnstsw %2\n\tfldenv %6"
                                         : "=m"(r), "=m"(sw0), "=m"(sw1) : "m"(a), "m"(b), "r"(f), "m"(env), "r"(env) : "eax", "ecx", "edx", "memory");
                } else {
                    __asm__ __volatile__("fnstenv %5\n\tfldcw 0(%6)\n\tfnstsw %1\n\tfldl %3\n\tcall *%4\n\tfstl %0\n\tfnstsw %2\n\tfldenv %5"
                                         : "=m"(r), "=m"(sw0), "=m"(sw1) : "m"(a), "r"(f), "m"(env), "r"(env) : "eax", "ecx", "edx", "memory");
                }
                e = (unsigned)*nterr();
                put("m\t"); put(ci[i]); tab(++ccase); tab(bits(a)); tab(bits(b)); tab(bits(r)); tab(e);
                tab((((sw1 >> 11) & 7) - ((sw0 >> 11) & 7)) & 7); put("\n");
            }
        }
    }
    // SSE2 register forms: argument and result in XMM0.
    {
        static const char* const ls[] = {"_libm_sse2_cos_precise", "_libm_sse2_sin_precise", "_libm_sse2_sqrt_precise"};
        for (i = 0; i < 3; ++i) {
            void* f = (void*)fn(ls[i]);
            for (j = 0; j < sizeof v / sizeof v[0]; ++j) {
                double a = dbl(v[j]), r; unsigned e;
                *nterr() = 0x1234;
                __asm__ __volatile__("movsd %1, %%xmm0\n\tcall *%2\n\tmovsd %%xmm0, %0"
                                     : "=m"(r) : "m"(a), "r"(f) : "eax", "ecx", "edx", "memory");  // no SSE codegen at -O0 without -msse2
                e = (unsigned)*nterr();
                put("m\t"); put(ls[i]); tab(++ccase); tab(v[j]); tab(0); tab(bits(r)); tab(e); put("\n");
            }
        }
    }
#endif
}

// ---- x86 compiler helpers ------------------------------------------------------

#ifdef __i386__
static void run_x86_helpers(void) {
    static const uint64_t a[] = {0, 1, 7, 0xffffffffffffffffull, 0x8000000000000000ull, 0x123456789abcdefull,
        0xfffffffffffffff9ull, 0x7fffffffffffffffull, 100, 0xffffffff, 0x100000000ull};
    static const uint64_t b[] = {1, 3, 0xffffffffffffffffull, 0xfffffffffffffffdull, 0x100000000ull, 7, 0x8000000000000000ull, 0xffffffff};
    static const char* const dv[] = {"_alldiv", "_allrem", "_aulldiv", "_aullrem", "_allmul", "_alldvrm", "_aulldvrm"};
    size_t i, j, k;
    if (child_mode) return;
    for (k = 0; k < 7; ++k) {
        void* f = (void*)fn(dv[k]);
        for (i = 0; i < sizeof a / sizeof a[0]; ++i) for (j = 0; j < sizeof b / sizeof b[0]; ++j) {
            uint32_t alo = (uint32_t)a[i], ahi = (uint32_t)(a[i] >> 32), blo = (uint32_t)b[j], bhi = (uint32_t)(b[j] >> 32);
            uint32_t eax, edx, ecx, ebx, esp0, esp1;
            __asm__ __volatile__(
                "push %%ebx\n\t"
                "mov %%esp, %5\n\t"
                "push %9\n\tpush %8\n\tpush %7\n\tpush %6\n\t"
                "call *%10\n\t"
                "mov %%esp, %4\n\t"
                "mov %%ebx, %3\n\t"
                "mov %5, %%esp\n\t"
                "pop %%ebx\n\t"
                : "=a"(eax), "=d"(edx), "=c"(ecx), "=m"(ebx), "=m"(esp1), "=m"(esp0)
                : "m"(alo), "m"(ahi), "m"(blo), "m"(bhi), "m"(f)
                : "memory", "esi", "edi");
            put("x\t"); put(dv[k]); tab(++ccase); tab(a[i]); tab(b[j]); put("\t=");
            tab(((uint64_t)edx << 32) | eax);
            tab(k >= 5 ? (((uint64_t)ebx << 32) | ecx) : 0);
            tab(esp0 - esp1); put("\n");
        }
    }
    {
        static const char* const sh[] = {"_allshl", "_allshr", "_aullshr"};
        static const unsigned cnt[] = {0, 1, 4, 31, 32, 33, 63, 64, 65, 100, 255, 256, 0x120};
        for (k = 0; k < 3; ++k) {
            void* f = (void*)fn(sh[k]);
            for (i = 0; i < sizeof a / sizeof a[0]; ++i) for (j = 0; j < sizeof cnt / sizeof cnt[0]; ++j) {
                uint32_t lo = (uint32_t)a[i], hi = (uint32_t)(a[i] >> 32), c = cnt[j], eax, edx;
                __asm__ __volatile__("mov %2, %%eax\n\tmov %3, %%edx\n\tmov %4, %%ecx\n\tcall *%5"
                                     : "=a"(eax), "=d"(edx) : "m"(lo), "m"(hi), "m"(c), "m"(f) : "ecx", "memory");
                put("x\t"); put(sh[k]); tab(++ccase); tab(a[i]); tab(c); put("\t="); tab(((uint64_t)edx << 32) | eax); tab(0); tab(0); put("\n");
            }
        }
    }
    {
        static const char* const pr[] = {"_chkstk", "_alloca_probe", "_alloca_probe_16", "_alloca_probe_8"};
        static const uint32_t sizes[] = {0, 1, 4, 5, 8, 15, 16, 17, 0x23, 0xfff, 0x1000, 0x1001, 0x2345, 0x3000};
        for (k = 0; k < 4; ++k) {
            void* f = (void*)fn(pr[k]);
            for (i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
                uint32_t sz = sizes[i], esp0, esp1, eax_after;
                // Start from a 16-aligned ESP and from one 4 past it.
                for (j = 0; j < 2; ++j) {
                    uint32_t skew = (uint32_t)j * 4;
                    __asm__ __volatile__(
                        "push %%ebp\n\t"
                        "mov %%esp, %%ebp\n\t"
                        "and $-16, %%esp\n\t"
                        "sub %%ecx, %%esp\n\t"
                        "mov %%esp, %%esi\n\t"
                        "call *%%ebx\n\t"
                        "mov %%esp, %%edi\n\t"
                        "mov %%ebp, %%esp\n\t"
                        "pop %%ebp\n\t"
                        : "=S"(esp0), "=D"(esp1), "=a"(eax_after), "+c"(skew)
                        : "a"(sz), "b"(f)
                        : "edx", "memory");
                    skew = (uint32_t)j * 4;
                    put("x\t"); put(pr[k]); tab(++ccase); tab(sz); tab(skew); put("\t=");
                    tab(esp0 - esp1); tab(esp1 & 15); tab(eax_after == sz ? 0 : 0x80000000u | eax_after); put("\n");
                }
            }
        }
    }
    {
        static const char* const ft[] = {"_ftol", "_ftol2", "_ftol2_sse"};
        static const uint64_t fv[] = {0x3ff8000000000000ull, 0xbff8000000000000ull, 0x43e0000000000000ull, 0xc3e0000000000000ull,
            0x7ff8000000000000ull, 0xbfeccccccccccccdull, 0x41efffffffe66666ull, 0x441158e460913d00ull, 0x7ff0000000000000ull,
            0, 0x8000000000000000ull, 0x4415af1d78b58c40ull, 0xc1e0000000000000ull, 0x41dfffffffc00000ull, 0x4330000000000001ull};
        for (k = 0; k < 3; ++k) {
            void* f = (void*)fn(ft[k]);
            for (i = 0; i < sizeof fv / sizeof fv[0]; ++i) {
                double d = dbl(fv[i]); uint32_t eax, edx; unsigned short sw0, sw1, cw0, cw1;
                unsigned char env[28];
                __asm__ __volatile__("fnstenv %8\n\tfldcw 0(%9)\n\tfnstcw %4\n\tfnstsw %2\n\tfldl %6\n\tcall *%7\n\tfnstsw %3\n\tfnstcw %5\n\tfldenv %8"
                                     : "=a"(eax), "=d"(edx), "=m"(sw0), "=m"(sw1), "=m"(cw0), "=m"(cw1)
                                     : "m"(d), "m"(f), "m"(env), "r"(env) : "ecx", "memory");
                put("x\t"); put(ft[k]); tab(++ccase); tab(fv[i]); tab(0); put("\t="); tab(((uint64_t)edx << 32) | eax);
                tab((((sw1 >> 11) & 7) - ((sw0 >> 11) & 7)) & 7); tab(cw1 ^ cw0); put("\n");
            }
        }
    }
}
#endif

#ifdef __x86_64__
// x64 _setjmp(jmp_buf, frame) / longjmp. jmp_buf is _JUMP_BUFFER (setjmp.h):
// Frame Rbx Rsp Rbp Rsi Rdi R12..R15 Rip MxCsr(u32) FpCsr(u16) Spare(u16) Xmm6..15.
typedef int (__cdecl *SetJmp)(void*, void*);
typedef void (__cdecl *LongJmp)(void*, int);
static volatile int jmp_hits;
static unsigned long long jb[32] __attribute__((aligned(16)));
static void run_setjmp(void) {
    SetJmp sj = (SetJmp)fn("_setjmp");
    SetJmp sjx = (SetJmp)fn("_setjmpex");
    LongJmp lj = (LongJmp)fn("longjmp");
    volatile int r;
    if (child_mode) return;
    memset(jb, 0xcc, sizeof jb);
    jmp_hits = 0;
    r = sj(jb, 0);
    ++jmp_hits;
    if (jmp_hits == 1) {
        put("j\t1\tframe"); tab(jb[0]); put("\tmxcsr"); tab((uint32_t)jb[11]); put("\tfpcsr"); tab((uint16_t)(jb[11] >> 32));
        put("\tspare"); tab((uint16_t)(jb[11] >> 48)); put("\tret"); tab((unsigned)r); put("\n");
        lj(jb, 0);
    }
    if (jmp_hits == 2) { put("j\t2\tlongjmp0"); tab((unsigned)r); put("\n"); lj(jb, 7); }
    if (jmp_hits == 3) { put("j\t3\tlongjmp7"); tab((unsigned)r); put("\n"); }
    memset(jb, 0xcc, sizeof jb);
    jmp_hits = 0;
    r = sjx(jb, 0);
    ++jmp_hits;
    if (jmp_hits == 1) { put("j\t4\tsetjmpex frame"); tab(jb[0]); put("\n"); lj(jb, -1); }
    if (jmp_hits == 2) { put("j\t5\tlongjmp-1"); tab((unsigned)r); put("\n"); }
}
#endif

// ---- facts ---------------------------------------------------------------------

static void run_facts(void) {
    HMODULE ms = LoadLibraryA("msvcrt.dll");
    ErrnoFn mserr = (ErrnoFn)GetProcAddress(ms, "_errno");
    char* teb = (char*)NtCurrentTeb();
    char* e = (char*)nterr();
    int* fl = (int*)fn("_fltused");
    if (child_mode) return;
    put("t\terrno_teb_offset"); tab((e >= teb && e < teb + 0x2000) ? (U)(e - teb) : 0xffffffff); put("\n");
    put("t\terrno_is_msvcrt"); tab(mserr && mserr() == (int*)e); put("\n");
    put("t\terrno_value_at_start"); tab((unsigned)*nterr()); put("\n");
    put("t\tfltused"); tab(fl ? (unsigned)*fl : 0xffffffff); put("\n");
    put("t\tacp"); tab(GetACP()); put("\n");
    // The errno cell is a TEB field: is it TlsSlots[16], and does TlsAlloc
    // ever hand that slot out?
    {
        DWORD idx[40]; int n, got16 = 0;
        *nterr() = 0x777;
        put("t\ttls16_after_errno_777"); tab((U)TlsGetValue(16)); put("\n");
        for (n = 0; n < 40; ++n) { idx[n] = TlsAlloc(); if (idx[n] == 16) got16 = 1; }
        put("t\ttlsalloc_returned_16"); tab(got16); put("\n");
        put("t\ttlsalloc_first"); tab(idx[0]); put("\n");
        for (n = 0; n < 40; ++n) TlsFree(idx[n]);
        *nterr() = 0;
    }
    // ntdll's errno is not msvcrt's: setting one leaves the other.
    if (mserr) {
        *mserr() = 11; *nterr() = 22;
        put("t\terrno_independent"); tab(*mserr() == 11 && *nterr() == 22); put("\n");
    }
}

// msvcrt.dll's locale must not reach ntdll's CRT.
static void run_locale_independence(void) {
    HMODULE ms = LoadLibraryA("msvcrt.dll");
    typedef char* (__cdecl *SetLocale)(int, const char*);
    SetLocale sl = (SetLocale)GetProcAddress(ms, "setlocale");
    char* r;
    if (child_mode) return;
    r = sl(0 /*LC_ALL*/, "German_Germany.1252");
    put("t\tmsvcrt_setlocale_ok"); tab(r != 0); put("\n");
    C("tolower", 'i'); I(0xc4); go();
    C("toupper", 'i'); I(0xe4); go();
    C("isalpha", 'i'); I(0xe4); go();
    C("_stricmp", 'i'); A("\xc4"); A("\xe4"); go();
    C("_strlwr", 'p'); A("\xc4\xd6Z"); go();
    C("sprintf", 'i'); Bf(32); A("%.1f|%d"); Q(0x3ff8000000000000ull); I(1234567); go();
    C("mbstowcs", 'z'); Bf(16); A("\xe4\x80"); I(8); go();
    C("strtol", 'i'); A("  12"); O(); I(10); go();
    sl(0, "C");
}

int main(int argc, char** argv) {
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    GetModuleFileNameA(0, self_path, MAX_PATH);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    nt = GetModuleHandleA("ntdll.dll");
    nterr = (ErrnoFn)GetProcAddress(nt, "_errno");
    if (argc >= 3 && argv[1][0] == 'k') {
        child_mode = 1; quiet = 1; child_target = (unsigned)atoi(argv[2]);
    }
    if (!child_mode) {
        put("b"); tab(sizeof(void*)); put("\n");
        run_exports();
    }
    run_facts();
    run_memory();
    run_narrow_strings();
    run_wide_strings();
    run_tokens();
    run_ctype();
    run_conversions();
    run_itoa();
    run_mbcs();
    run_paths();
    run_printf();
    run_scanf();
    run_sort();
    run_math();
#ifdef __i386__
    run_x86_helpers();
#endif
#ifdef __x86_64__
    run_setjmp();
#endif
    run_locale_independence();
    return child_mode ? 0x66 : 0;
}
