// Secure memory copies, wcstok_s, the 64-bit _s integer-to-string family, the
// intmax/_l strto* family and _strerror_s, on real Windows msvcrt.dll AND
// ucrtbase.dll (x86 and x64).
//
// Measures: return values, errno, invalid-parameter-handler calls (and errno
// as the handler saw it), and the full output buffer after every success and
// failure (what is zeroed / NUL'd / left alone), memmove_s overlap, radix and
// size edges of the _s conversions, endptr and ERANGE of strto*.
//
// msvcrt.dll exports no _set_invalid_parameter_handler, so its rows always
// show iph_calls 0; the handler is installed through ucrtbase only.
//
//   i686-w64-mingw32-gcc   -O0 -o crt_m1a_32.exe crt_m1a_probe.c
//   x86_64-w64-mingw32-gcc -O0 -o crt_m1a_64.exe crt_m1a_probe.c
//   ssh -4 winoracle 'C:\vprobe\crt_m1a_32.exe' > crt_m1a_probe32.expected
//   ssh -4 winoracle 'C:\vprobe\crt_m1a_64.exe' > crt_m1a_probe64.expected
//   python3 gen_crt_m1a_oracle.py   (writes ../crt_m1a_oracle.inc)
//
// Row formats (tab-separated, hex; dll 0 = msvcrt.dll, 1 = ucrtbase.dll):
//   x <dll> <name>                                     export missing
//   m <dll> <fn> <case> <ret> <errno> <iph> <iph_errno> <dest bytes as one hex string>
//   o <dll> <fn> <case> <ret> <errno> <iph> <iph_errno> <buffer bytes as one hex string>
//   t <dll> <case> <step> <ret offset|ff> <ctx offset|ffff> <errno> <iph> <iph_errno> <units...>
//   a <dll> <fn> <case> <ret> <errno> <iph> <iph_errno> <buffer bytes as one hex string>
//   n <dll> <fn> <loc> <case> <ret> <errno> <iph> <iph_errno> <end offset|ffff NULL|5e5e untouched>
//   e <dll> <case> <ret> <errno> <iph> <iph_errno> <buffer bytes as one hex string>
//   E <dll> <case> <child exit code>          (each e case runs in a child)
//   h <dll> <errno>                            handler call inside an e child
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef void (__cdecl *IPH)(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t);
typedef IPH (__cdecl *SetIPH)(IPH);
typedef int* (__cdecl *ErrnoFn)(void);
typedef void* (__cdecl *CreateLocale)(int, const char*);
typedef void (__cdecl *FreeLocale)(void*);
typedef int (__cdecl *MemS)(void*, size_t, const void*, size_t);
typedef wchar_t* (__cdecl *WcstokS)(wchar_t*, const wchar_t*, wchar_t**);
typedef int (__cdecl *XtoaS)(long long, void*, size_t, int);
typedef long (__cdecl *Strto32)(const void*, void**, int);
typedef long long (__cdecl *Strto64)(const void*, void**, int);
typedef long (__cdecl *Strto32L)(const void*, void**, int, void*);
typedef long long (__cdecl *Strto64L)(const void*, void**, int, void*);
typedef int (__cdecl *StrerrorS)(char*, size_t, const char*);

static HANDLE out;
static HMODULE dll;
static unsigned dll_index;
static ErrnoFn err;
static unsigned iph_calls, iph_errno, child_mode;
static void put(const char* s) { DWORD n; WriteFile(out, s, lstrlenA(s), &n, 0); }
static void hex(uint64_t n) { char b[17]; int i = 16; b[i] = 0; do { b[--i] = "0123456789abcdef"[n & 15]; n >>= 4; } while (n); put(b + i); }
static void tab(uint64_t n) { put("\t"); hex(n); }
static void bytes(const void* p, size_t n) {
    char b[3]; size_t i; const unsigned char* c = (const unsigned char*)p;
    put("\t");
    for (i = 0; i < n; ++i) { b[0] = "0123456789abcdef"[c[i] >> 4]; b[1] = "0123456789abcdef"[c[i] & 15]; b[2] = 0; put(b); }
}
static void __cdecl handler(const wchar_t* e, const wchar_t* f, const wchar_t* fi, unsigned l, uintptr_t r) {
    (void)e; (void)f; (void)fi; (void)l; (void)r; ++iph_calls; iph_errno = (unsigned)*err();
    // A child (see run_strerror) reports each handler call as it happens, so a
    // call followed by a fast-fail is still visible.
    if (child_mode) { put("h"); tab(dll_index); tab(iph_errno); put("\n"); }
}
static void reset(void) { iph_calls = 0; iph_errno = 0; *err() = 0x1234; }
static void head(const char* kind) { put(kind); tab(dll_index); }
static FARPROC fn(const char* name) {
    FARPROC p = GetProcAddress(dll, name);
    if (!p) { head("x"); put("\t"); put(name); put("\n"); }
    return p;
}
static void status(int r) { tab((unsigned)r); tab((unsigned)*err()); tab(iph_calls); tab(iph_errno); }

// ---- memcpy_s / memmove_s / wmemcpy_s / wmemmove_s ------------------------------
static const char* const mem_names[] = {"memcpy_s", "memmove_s", "wmemcpy_s", "wmemmove_s"};
struct MemCase { int null_dest; size_t dest_size; int null_src; size_t count; };
static const struct MemCase mem_cases[] = {
    {0, 8, 0, 4}, {0, 8, 0, 8}, {0, 8, 0, 9}, {0, 8, 1, 4}, {1, 8, 0, 4}, {0, 0, 0, 0},
    {1, 0, 1, 0}, {0, 8, 1, 0}, {0, 0, 0, 1}, {1, 0, 0, 1}, {0, 8, 1, 9}, {0, 4, 0, 0},
    {0, 4, 0, 5}, {1, 8, 1, 4},
};

static void run_mem(void) {
    unsigned f, c, i;
    for (f = 0; f < 4; ++f) {
        MemS op = (MemS)fn(mem_names[f]);
        const unsigned unit = f >= 2 ? 2 : 1;
        if (!op) continue;
        for (c = 0; c < sizeof(mem_cases) / sizeof(mem_cases[0]); ++c) {
            unsigned char dest[24], src[24];
            int r;
            memset(dest, 0xaa, sizeof(dest));
            for (i = 0; i < 12; ++i) {
                if (unit == 1) src[i] = (unsigned char)('A' + i);
                else ((uint16_t*)src)[i] = (uint16_t)('A' + i);
            }
            reset();
            r = op(mem_cases[c].null_dest ? 0 : dest, mem_cases[c].dest_size,
                   mem_cases[c].null_src ? 0 : src, mem_cases[c].count);
            head("m"); tab(f); tab(c); status(r); bytes(dest, 12 * unit); put("\n");
        }
        if (f == 1 || f == 3) {
            // Overlap: 0 = forward (dest after src), 1 = backward (dest before src).
            for (c = 0; c < 2; ++c) {
                unsigned char buf[24];
                int r;
                for (i = 0; i < 12; ++i) {
                    if (unit == 1) buf[i] = (unsigned char)('0' + i);
                    else ((uint16_t*)buf)[i] = (uint16_t)('0' + i);
                }
                reset();
                if (c == 0) r = op(buf + 2 * unit, 8, buf, 6);
                else r = op(buf, 8, buf + 2 * unit, 6);
                head("o"); tab(f); tab(c); status(r); bytes(buf, 12 * unit); put("\n");
            }
        }
    }
}

// ---- wcstok_s -----------------------------------------------------------------
struct TokSeq { const wchar_t* text; const wchar_t* delims; unsigned steps; };
static const struct TokSeq seqs[] = {
    {L"  ab,,cd e ", L" ,", 5}, {L"", L" ", 2}, {L",,,", L",", 2}, {L"abc", L"", 2},
    {L"a b", L" ", 3}, {L"x", L"x", 2}, {L"\x4e2d\x3000\x6587", L"\x3000", 3},
};

static void run_tok(void) {
    WcstokS tok = (WcstokS)fn("wcstok_s");
    unsigned c, s, i;
    if (!tok) return;
    for (c = 0; c < sizeof(seqs) / sizeof(seqs[0]); ++c) {
        wchar_t buf[16];
        wchar_t* ctx = 0;
        size_t len = wcslen(seqs[c].text);
        for (i = 0; i < 16; ++i) buf[i] = 0xcccc;
        memcpy(buf, seqs[c].text, (len + 1) * sizeof(wchar_t));
        for (s = 0; s < seqs[c].steps; ++s) {
            wchar_t* r;
            reset();
            r = tok(s == 0 ? buf : 0, seqs[c].delims, &ctx);
            head("t"); tab(c); tab(s); tab(r ? (uint64_t)(r - buf) : 0xff);
            tab(ctx ? (uint64_t)(ctx - buf) : 0xffff); tab((unsigned)*err()); tab(iph_calls); tab(iph_errno);
            for (i = 0; i < len + 1; ++i) tab((unsigned)buf[i]);
            put("\n");
        }
    }
    // Error cases: 0 (NULL, d, &NULL), 1 (s, NULL, &ctx), 2 (s, d, NULL),
    // 3 (NULL, d, NULL), 4 (NULL, NULL, &ctx valid), 5 (NULL, d, &ctx valid),
    // 6 (s, d, &ctx valid: str restarts).
    for (c = 0; c < 7; ++c) {
        wchar_t buf[8] = L"p q";
        wchar_t other[8] = L"x y";
        wchar_t* ctx = c >= 4 ? other + 2 : 0;
        wchar_t* r;
        reset();
        switch (c) {
        case 0: r = tok(0, L" ", &ctx); break;
        case 1: r = tok(buf, 0, &ctx); break;
        case 2: r = tok(buf, L" ", 0); break;
        case 3: r = tok(0, L" ", 0); break;
        case 4: r = tok(0, 0, &ctx); break;
        case 5: r = tok(0, L" ", &ctx); break;
        default: r = tok(buf, L" ", &ctx); break;
        }
        head("t"); tab(0x10 + c); tab(0);
        tab(!r ? 0xff : (r >= buf && r < buf + 8) ? (uint64_t)(r - buf) : 0x100 + (uint64_t)(r - other));
        tab(!ctx ? 0xffff : (ctx >= buf && ctx < buf + 8) ? (uint64_t)(ctx - buf) : 0x100 + (uint64_t)(ctx - other));
        tab((unsigned)*err()); tab(iph_calls); tab(iph_errno);
        for (i = 0; i < 4; ++i) tab((unsigned)buf[i]);
        put("\n");
    }
}

// ---- _i64toa_s / _ui64toa_s / _i64tow_s / _ui64tow_s ----------------------------
static const char* const xtoa_names[] = {"_i64toa_s", "_ui64toa_s", "_i64tow_s", "_ui64tow_s"};
struct XtoaCase { long long value; int null_buf; size_t size; int radix; };
static const struct XtoaCase xtoa_cases[] = {
    {0, 0, 32, 10}, {12345, 0, 32, 10}, {-1, 0, 32, 10}, {-1, 0, 32, 16}, {-1, 0, 72, 2},
    {INT64_MIN, 0, 32, 10}, {INT64_MIN, 0, 21, 10}, {INT64_MIN, 0, 20, 10}, {0, 0, 1, 10},
    {0, 0, 2, 10}, {-5, 0, 2, 10}, {-5, 0, 3, 10}, {255, 0, 3, 16}, {255, 0, 2, 16},
    {35, 0, 32, 36}, {12345, 1, 32, 10}, {12345, 0, 0, 10}, {12345, 0, 32, 1},
    {12345, 0, 32, 37}, {12345, 0, 32, 0}, {12345, 0, 3, 1}, {-1, 0, 65, 2}, {-1, 0, 64, 2},
    {1234567, 0, 4, 10}, {-1234567, 0, 4, 10}, {12345, 1, 0, 10}, {-1, 0, 32, 8},
    {INT64_MAX, 0, 20, 10}, {-1, 0, 21, 10}, {-1, 0, 20, 10}, {-1, 0, 2, 36},
};

static void run_xtoa(void) {
    unsigned f, c;
    for (f = 0; f < 4; ++f) {
        XtoaS op = (XtoaS)fn(xtoa_names[f]);
        const unsigned unit = f >= 2 ? 2 : 1;
        if (!op) continue;
        for (c = 0; c < sizeof(xtoa_cases) / sizeof(xtoa_cases[0]); ++c) {
            unsigned char buf[160];
            int r;
            memset(buf, 0xaa, sizeof(buf));
            reset();
            r = op(xtoa_cases[c].value, xtoa_cases[c].null_buf ? 0 : buf, xtoa_cases[c].size, xtoa_cases[c].radix);
            head("a"); tab(f); tab(c); status(r); bytes(buf, 72 * unit); put("\n");
        }
    }
}

// ---- strto*: intmax and the _l forms ------------------------------------------
// kind: 0 long, 1 unsigned long, 2 64-bit signed, 3 64-bit unsigned.
struct StrtoFn { const char* name; unsigned kind, wide, locale; };
static const struct StrtoFn strto_fns[] = {
    {"strtoimax", 2, 0, 0}, {"strtoumax", 3, 0, 0}, {"wcstoimax", 2, 1, 0}, {"wcstoumax", 3, 1, 0},
    {"_strtol_l", 0, 0, 1}, {"_strtoul_l", 1, 0, 1}, {"_strtoi64_l", 2, 0, 1}, {"_strtoui64_l", 3, 0, 1},
    {"_strtoll_l", 2, 0, 1}, {"_strtoull_l", 3, 0, 1}, {"_strtoimax_l", 2, 0, 1}, {"_strtoumax_l", 3, 0, 1},
    {"_wcstol_l", 0, 1, 1}, {"_wcstoul_l", 1, 1, 1}, {"_wcstoi64_l", 2, 1, 1}, {"_wcstoui64_l", 3, 1, 1},
    {"_wcstoll_l", 2, 1, 1}, {"_wcstoull_l", 3, 1, 1}, {"_wcstoimax_l", 2, 1, 1}, {"_wcstoumax_l", 3, 1, 1},
    // The plain forms, for comparison with their _l twins.
    {"strtol", 0, 0, 0}, {"strtoul", 1, 0, 0}, {"wcstol", 0, 1, 0}, {"wcstoul", 1, 1, 0},
    {"_strtoi64", 2, 0, 0}, {"_strtoui64", 3, 0, 0},
};
struct StrtoCase { const char* text; int base; int null_end; };
static const struct StrtoCase strto_cases[] = {
    {"123", 10, 0}, {"  -42xyz", 10, 0}, {"0x1fz", 0, 0}, {"0x", 16, 0}, {"077", 0, 0},
    {"zz", 36, 0}, {"2147483647", 10, 0}, {"2147483648", 10, 0}, {"-2147483648", 10, 0},
    {"-2147483649", 10, 0}, {"4294967295", 10, 0}, {"4294967296", 10, 0}, {"-1", 10, 0},
    {"9223372036854775807", 10, 0}, {"9223372036854775808", 10, 0},
    {"-9223372036854775808", 10, 0}, {"-9223372036854775809", 10, 0},
    {"18446744073709551615", 10, 0}, {"18446744073709551616", 10, 0}, {"abc", 10, 0},
    {"", 10, 0}, {"12", 1, 0}, {"12", 37, 0}, {0, 10, 0}, {"12", -1, 0}, {"+7", 10, 1},
    {"\t\n 0X7fffffffffffffffff", 16, 0}, {"-0x10", 0, 0}, {"0x", 0, 0}, {"0xg", 16, 0},
    {"0xg", 0, 0}, {" -0x", 16, 0}, {"0x", 10, 0}, {"08", 0, 0}, {"1z", 36, 0}, {"-", 10, 0},
};

static void run_strto(void) {
    CreateLocale create = (CreateLocale)fn("_create_locale");
    FreeLocale free_ = (FreeLocale)fn("_free_locale");
    void* c_locale = create ? create(0 /* LC_ALL */, "C") : 0;
    unsigned f, c, loc, i;
    char sentinel[1];
    for (f = 0; f < sizeof(strto_fns) / sizeof(strto_fns[0]); ++f) {
        const struct StrtoFn* d = &strto_fns[f];
        FARPROC p = fn(d->name);
        if (!p) continue;
        for (loc = 0; loc < (d->locale ? 2u : 1u); ++loc) {
            for (c = 0; c < sizeof(strto_cases) / sizeof(strto_cases[0]); ++c) {
                char narrow[40];
                wchar_t wide[40];
                const void* str = 0;
                void* end = sentinel;
                void** endp;
                uint64_t ret;
                unsigned char_size = d->wide ? 2 : 1;
                if (strto_cases[c].text) {
                    size_t n = strlen(strto_cases[c].text);
                    memcpy(narrow, strto_cases[c].text, n + 1);
                    for (i = 0; i <= n; ++i) wide[i] = (unsigned char)narrow[i];
                    str = d->wide ? (const void*)wide : (const void*)narrow;
                }
                endp = strto_cases[c].null_end ? 0 : &end;
                reset();
                if (d->locale) {
                    void* l = loc ? c_locale : 0;
                    if (d->kind < 2) ret = (uint32_t)((Strto32L)p)(str, endp, strto_cases[c].base, l);
                    else ret = (uint64_t)((Strto64L)p)(str, endp, strto_cases[c].base, l);
                } else {
                    if (d->kind < 2) ret = (uint32_t)((Strto32)p)(str, endp, strto_cases[c].base);
                    else ret = (uint64_t)((Strto64)p)(str, endp, strto_cases[c].base);
                }
                head("n"); tab(f); tab(loc); tab(c); tab(ret); tab((unsigned)*err()); tab(iph_calls); tab(iph_errno);
                if (strto_cases[c].null_end || end == sentinel) tab(0x5e5e);
                else if (end == 0) tab(0xffff);
                else tab((uint64_t)((const char*)end - (const char*)str) / char_size);
                put("\n");
            }
        }
    }
    if (c_locale && free_) free_(c_locale);
}

// ---- _strerror_s --------------------------------------------------------------
static const char long_prefix[] =
    "0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789";
struct ErrCase { int errnum; int null_buf; size_t size; const char* msg; };
static const struct ErrCase err_cases[] = {
    {2, 0, 128, 0}, {2, 0, 128, ""}, {2, 0, 128, "pfx"}, {22, 0, 128, "open"}, {0, 0, 128, 0},
    {100, 0, 128, 0}, {200, 0, 128, 0}, {-1, 0, 128, 0}, {2, 0, 10, "pfx"}, {2, 0, 10, 0},
    {2, 1, 128, "pfx"}, {2, 0, 0, "pfx"}, {2, 0, 160, long_prefix}, {2, 0, 1, 0}, {2, 0, 27, 0},
    {2, 0, 26, 0}, {42, 0, 128, "x"}, {43, 0, 128, 0}, {140, 0, 128, 0}, {2, 0, 32, "pfx"},
    {2, 0, 31, "pfx"}, {2, 0, 128, long_prefix}, {2, 0, 2, "pfx"}, {2, 0, 4, "pfx"},
    {2, 0, 5, "pfx"}, {2, 0, 6, "pfx"}, {2, 0, 7, "pfx"}, {2, 0, 8, "pfx"}, {2, 0, 12, "pfx"},
    {2, 0, 20, "pfx"}, {2, 0, 25, "pfx"}, {2, 0, 26, "pfx"}, {2, 0, 27, "pfx"}, {2, 0, 29, "pfx"},
    {2, 0, 30, "pfx"}, {2, 0, 110, long_prefix}, {2, 0, 127, long_prefix}, {2, 0, 102, long_prefix},
    {2, 0, 103, long_prefix}, {100, 1, 0, 0},
};

// The UCRT fast-fails (__fastfail, 0xC0000409) on some _strerror_s sizes, so
// every case runs in a child process: the child prints the "e" row (if it
// returns) and the parent prints "E <dll> <case> <exit code>".
// Past the table: size sweeps 0..sweep_sizes[k]-1 for each sweep_prefixes[k].
static const char* const sweep_prefixes[] = {"pfx", "p", "0123456789", "01234567890123456789", long_prefix, "pfx", "0123456789"};
static const unsigned sweep_sizes[] = {33, 30, 40, 50, 130, 20, 25};
static const int sweep_errnos[] = {2, 2, 2, 2, 2, 0, 22};
static unsigned err_case_count(void) {
    unsigned n = sizeof(err_cases) / sizeof(err_cases[0]), k;
    for (k = 0; k < sizeof(sweep_sizes) / sizeof(sweep_sizes[0]); ++k) n += sweep_sizes[k];
    return n;
}
static void run_strerror_case(unsigned c) {
    StrerrorS op = (StrerrorS)fn("_strerror_s");
    struct ErrCase ec;
    char buf[160];
    int r;
    if (!op) return;
    if (c < sizeof(err_cases) / sizeof(err_cases[0])) {
        ec = err_cases[c];
    } else {
        unsigned rest = c - sizeof(err_cases) / sizeof(err_cases[0]), k = 0;
        while (rest >= sweep_sizes[k]) rest -= sweep_sizes[k++];
        ec.errnum = sweep_errnos[k]; ec.null_buf = 0; ec.size = rest; ec.msg = sweep_prefixes[k];
    }
    memset(buf, 0xaa, sizeof(buf));
    reset();
    *err() = ec.errnum;
    r = op(ec.null_buf ? 0 : buf, ec.size, ec.msg);
    head("e"); tab(c); status(r); bytes(buf, sizeof(buf)); put("\n");
}

static void run_strerror(const char* self) {
    unsigned c;
    for (c = 0; c < err_case_count(); ++c) {
        char cmd[MAX_PATH * 2];
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        DWORD code = 0xFFFFFFFF;
        wsprintfA(cmd, "\"%s\" e %u %u", self, dll_index, c);
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = out;
        si.hStdError = out;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        if (CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, INFINITE);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        head("E"); tab(c); tab(code); put("\n");
    }
}

static void open_dll(unsigned index) {
    static const char* const names[] = {"msvcrt.dll", "ucrtbase.dll"};
    SetIPH set;
    dll_index = index;
    dll = LoadLibraryA(names[index]);
    err = (ErrnoFn)GetProcAddress(dll, "_errno");
    set = (SetIPH)GetProcAddress(dll, "_set_invalid_parameter_handler");
    if (set) set(handler);
}

int main(int argc, char** argv) {
    unsigned index;
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (argc == 4 && argv[1][0] == 'e') {
        child_mode = 1;
        open_dll((unsigned)(argv[2][0] - '0'));
        run_strerror_case((unsigned)atoi(argv[3]));
        return 0;
    }
    for (index = 0; index < 2; ++index) {
        open_dll(index);
        run_mem();
        run_tok();
        run_xtoa();
        run_strto();
        run_strerror(argv[0]);
    }
    return 0;
}
