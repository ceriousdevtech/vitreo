// BeginUpdateResource / UpdateResource / EndUpdateResource: the exact file
// Windows writes for a set of small synthetic PE images, plus the failure
// cases (last error primed with 0xDEAD). The inputs are generated here,
// byte for byte, by make_pe(); tests/winapi/kernel32 rebuilds the same
// inputs and compares Vitreo's output with the files dumped below.
// Works only on files it creates under %TEMP%.
// Build (CRT-free):
//   x86_64-w64-mingw32-gcc -O1 -nostdlib -e probe_main -o update_resource_probe64.exe update_resource_probe.c -lkernel32
//   i686-w64-mingw32-gcc -O1 -nostdlib -e _probe_main@0 -o update_resource_probe32.exe update_resource_probe.c -lkernel32
// Run: update_resource_probe64.exe <outfile>
#include "s1win_probe_common.h"

void* memset(void* d, int c, size_t n) { unsigned char* p = (unsigned char*)d; while (n--) *p++ = (unsigned char)c; return d; }
void* memcpy(void* d, const void* s, size_t n) { unsigned char* p = (unsigned char*)d; const unsigned char* q = (const unsigned char*)s; while (n--) *p++ = *q++; return d; }

static void kv(const char* k, unsigned long long v, int digits) { put(" "); put(k); put("="); hexn(v, digits); }
static void endl(void) { put("\r\n"); }

static WCHAR g_dir[MAX_PATH];
static void path_of(WCHAR* out, const WCHAR* name) { lstrcpyW(out, g_dir); lstrcatW(out, name); }

static unsigned char g_img[0x4000];
static void w16(unsigned off, unsigned v) { g_img[off] = (unsigned char)v; g_img[off + 1] = (unsigned char)(v >> 8); }
static void w32(unsigned off, unsigned v) { w16(off, v & 0xFFFF); w16(off + 2, v >> 16); }

// make_pe layout (kept identical in tests/winapi/kernel32/test_update_resource.cpp):
//   0x000 DOS header (e_magic MZ, e_lfanew 0x40)
//   0x040 PE signature, COFF header, optional header (PE32 or PE32+),
//         section table
//   .text  RVA 0x1000, raw 0x200 (size 0x200), one RET (C3), VirtualSize 0x10
//   .rsrc  (with_rsrc) next RVA, next raw, raw size 0x200: one RT_RCDATA
//          resource id 1, language 0x0409, data "DATA"
//   .reloc (with_reloc) next RVA, next raw, raw size 0x200: one block for
//          page 0x1000 with two IMAGE_REL_BASED_ABSOLUTE entries
// Returns the file size.
static unsigned make_pe(int is64, int with_rsrc, int with_reloc) {
    zero(g_img, sizeof g_img);
    w16(0, 0x5A4D); w32(0x3C, 0x40);
    unsigned pe = 0x40;
    w32(pe, 0x00004550);
    unsigned coff = pe + 4;
    unsigned nsec = 1 + (with_rsrc ? 1 : 0) + (with_reloc ? 1 : 0);
    unsigned opt_size = is64 ? 0xF0 : 0xE0;
    w16(coff + 0, is64 ? 0x8664 : 0x014C);
    w16(coff + 2, nsec);
    w16(coff + 16, opt_size);
    w16(coff + 18, is64 ? 0x0022 : 0x0102);
    unsigned opt = coff + 20;
    unsigned rva = 0x1000, raw = 0x200;
    unsigned text_rva = rva, text_raw = raw; rva += 0x1000; raw += 0x200;
    unsigned rsrc_rva = 0, rsrc_raw = 0, rsrc_vsize = 0;
    if (with_rsrc) { rsrc_rva = rva; rsrc_raw = raw; rva += 0x1000; raw += 0x200; rsrc_vsize = 0x74; }
    unsigned reloc_rva = 0, reloc_raw = 0;
    if (with_reloc) { reloc_rva = rva; reloc_raw = raw; rva += 0x1000; raw += 0x200; }
    unsigned size_of_image = rva;
    unsigned init_data = (with_rsrc ? 0x200 : 0) + (with_reloc ? 0x200 : 0);
    w16(opt + 0, is64 ? 0x020B : 0x010B);
    g_img[opt + 2] = 14;
    w32(opt + 4, 0x200);          // SizeOfCode
    w32(opt + 8, init_data);      // SizeOfInitializedData
    w32(opt + 16, text_rva);      // AddressOfEntryPoint
    w32(opt + 20, text_rva);      // BaseOfCode
    unsigned dd;
    if (is64) {
        w32(opt + 24, 0x40000000); w32(opt + 28, 0x1);  // ImageBase 0x140000000
        dd = opt + 112;
    } else {
        w32(opt + 24, with_rsrc ? rsrc_rva : text_rva);  // BaseOfData
        w32(opt + 28, 0x00400000);
        dd = opt + 96;
    }
    w32(opt + 32, 0x1000);        // SectionAlignment
    w32(opt + 36, 0x200);         // FileAlignment
    w16(opt + 40, 6);             // OS version 6.0
    w16(opt + 48, 6);             // subsystem version 6.0
    w32(opt + 56, size_of_image);
    w32(opt + 60, 0x200);         // SizeOfHeaders
    w16(opt + 68, 3);             // console
    if (is64) {
        w32(opt + 72, 0x100000); w32(opt + 80, 0x1000); w32(opt + 88, 0x100000); w32(opt + 96, 0x1000);
        w32(opt + 108, 16);
    } else {
        w32(opt + 72, 0x100000); w32(opt + 76, 0x1000); w32(opt + 80, 0x100000); w32(opt + 84, 0x1000);
        w32(opt + 92, 16);
    }
    if (with_rsrc) { w32(dd + 2 * 8, rsrc_rva); w32(dd + 2 * 8 + 4, rsrc_vsize); }
    if (with_reloc) { w32(dd + 5 * 8, reloc_rva); w32(dd + 5 * 8 + 4, 12); }
    unsigned sec = opt + opt_size;
    // .text
    lstrcpyA((char*)g_img + sec, ".text");
    w32(sec + 8, 0x10); w32(sec + 12, text_rva); w32(sec + 16, 0x200); w32(sec + 20, text_raw);
    w32(sec + 36, 0x60000020);
    g_img[text_raw] = 0xC3;
    sec += 40;
    if (with_rsrc) {
        lstrcpyA((char*)g_img + sec, ".rsrc");
        w32(sec + 8, rsrc_vsize); w32(sec + 12, rsrc_rva); w32(sec + 16, 0x200); w32(sec + 20, rsrc_raw);
        w32(sec + 36, 0x40000040);
        unsigned r = rsrc_raw;
        // root: 1 id entry -> type 10
        w16(r + 14, 1); w32(r + 16, 10); w32(r + 20, 0x80000018);
        // type dir: 1 id entry -> name 1
        w16(r + 0x18 + 14, 1); w32(r + 0x18 + 16, 1); w32(r + 0x18 + 20, 0x80000030);
        // name dir: 1 id entry -> language 0x409 -> data entry 0x60
        w16(r + 0x30 + 14, 1); w32(r + 0x30 + 16, 0x409); w32(r + 0x30 + 20, 0x48);
        // data entry at 0x48
        w32(r + 0x48, rsrc_rva + 0x58); w32(r + 0x4C, 4);
        // data at 0x58
        g_img[r + 0x58] = 'D'; g_img[r + 0x59] = 'A'; g_img[r + 0x5A] = 'T'; g_img[r + 0x5B] = 'A';
        rsrc_vsize = 0x5C;
        w32(sec + 8, rsrc_vsize);
        w32(dd + 2 * 8 + 4, rsrc_vsize);
        sec += 40;
    }
    if (with_reloc) {
        lstrcpyA((char*)g_img + sec, ".reloc");
        w32(sec + 8, 12); w32(sec + 12, reloc_rva); w32(sec + 16, 0x200); w32(sec + 20, reloc_raw);
        w32(sec + 36, 0x42000040);
        w32(reloc_raw, 0x1000); w32(reloc_raw + 4, 12);
        sec += 40;
    }
    return raw;
}

static void write_file_bytes(const WCHAR* name, const void* data, unsigned n) {
    WCHAR p[MAX_PATH]; path_of(p, name);
    HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
    DWORD w = 0; WriteFile(h, data, n, &w, 0); CloseHandle(h);
}

static void dump_file(const char* tag, const WCHAR* name) {
    static unsigned char buf[0x10000];
    WCHAR p[MAX_PATH]; path_of(p, name);
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    DWORD n = 0; ReadFile(h, buf, sizeof buf, &n, 0); CloseHandle(h);
    put("file "); put(tag); kv("size", n, 8); endl();
    for (DWORD off = 0; off < n; off += 32) {
        // Skip all-zero rows to keep the dump small; the reader fills zeros.
        int all_zero = 1;
        for (DWORD i = off; i < off + 32 && i < n; ++i) if (buf[i]) { all_zero = 0; break; }
        if (all_zero) continue;
        put("  "); hexn(off, 6); put(":");
        for (DWORD i = off; i < off + 32 && i < n; ++i) hexn(buf[i], 2);
        endl();
    }
    put("end "); put(tag); endl();
}

#define BEGIN(tag, name, del) do { WCHAR p_[MAX_PATH]; path_of(p_, name); SetLastError(0xDEAD); hu = BeginUpdateResourceW(p_, del); \
    put("begin "); put(tag); kv("ok", hu != 0, 1); kv("err", GetLastError(), 8); endl(); } while (0)
#define UPD(tag, type, nm, lang, data, cb) do { SetLastError(0xDEAD); BOOL r_ = UpdateResourceW(hu, type, nm, lang, (LPVOID)(data), cb); \
    put("update "); put(tag); kv("ret", r_, 8); kv("err", GetLastError(), 8); endl(); } while (0)
#define END(tag, discard) do { SetLastError(0xDEAD); BOOL r_ = EndUpdateResourceW(hu, discard); \
    put("end_update "); put(tag); kv("ret", r_, 8); kv("err", GetLastError(), 8); endl(); } while (0)

static void run_bitness(int is64) {
    const char* b = is64 ? "pe64" : "pe32";
    HANDLE hu;
    put("== image "); put(b); endl();
    // A: no .rsrc, add one RT_RCDATA.
    unsigned n = make_pe(is64, 0, 0);
    write_file_bytes(L"a.exe", g_img, n);
    BEGIN("a", L"a.exe", FALSE);
    UPD("a_add", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, "hello", 5);
    END("a", FALSE);
    put(b); dump_file("_a", L"a.exe");
    // B: on A's output: named type, named resource, numeric "#258" type
    // string, a second language, replace and delete.
    BEGIN("b", L"a.exe", FALSE);
    UPD("b_named_type", L"Custom", L"Name", 0x409, "named!", 6);
    UPD("b_named_lower", L"Custom", L"aname", 0x407, "lower", 5);
    UPD("b_hash_type", L"#258", MAKEINTRESOURCEW(7), 0, "258", 3);
    UPD("b_second_lang", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x407, "hallo", 5);
    UPD("b_replace", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, "HELLO world", 11);
    UPD("b_big_id", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(0xFFFF), 0x409, "x", 1);
    UPD("b_string", MAKEINTRESOURCEW(6), MAKEINTRESOURCEW(1), 0x409, L"\x0002hi", 6);
    END("b", FALSE);
    put(b); dump_file("_b", L"a.exe");
    BEGIN("c", L"a.exe", FALSE);
    UPD("c_delete", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x407, 0, 0);
    UPD("c_delete_missing", MAKEINTRESOURCEW(11), MAKEINTRESOURCEW(1), 0x409, 0, 0);
    UPD("c_delete_named", L"CUSTOM", L"NAME", 0x409, 0, 0);
    END("c", FALSE);
    put(b); dump_file("_c", L"a.exe");
    // D: existing .rsrc (last section), bDeleteExistingResources TRUE.
    n = make_pe(is64, 1, 0);
    write_file_bytes(L"d.exe", g_img, n);
    BEGIN("d", L"d.exe", TRUE);
    UPD("d_add", MAKEINTRESOURCEW(3), MAKEINTRESOURCEW(2), 0x409, "icon", 4);
    END("d", FALSE);
    put(b); dump_file("_d", L"d.exe");
    // E: existing .rsrc followed by .reloc; keep and grow past the raw size.
    n = make_pe(is64, 1, 1);
    write_file_bytes(L"e.exe", g_img, n);
    static char big[0x900];
    for (int i = 0; i < 0x900; ++i) big[i] = (char)(i & 0x7F);
    BEGIN("e", L"e.exe", FALSE);
    UPD("e_big", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(2), 0x409, big, 0x900);
    END("e", FALSE);
    put(b); dump_file("_e", L"e.exe");
    // E2: existing .rsrc followed by .reloc; a small addition.
    n = make_pe(is64, 1, 1);
    write_file_bytes(L"e2.exe", g_img, n);
    BEGIN("e2", L"e2.exe", FALSE);
    UPD("e2_small", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(2), 0x409, "small", 5);
    END("e2", FALSE);
    put(b); dump_file("_e2", L"e2.exe");
    // F: discard leaves the file untouched.
    n = make_pe(is64, 0, 0);
    write_file_bytes(L"f.exe", g_img, n);
    BEGIN("f", L"f.exe", TRUE);
    UPD("f_add", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, "zz", 2);
    END("f", TRUE);
    put(b); dump_file("_f", L"f.exe");
    // G: delete everything (bDelete TRUE, no updates).
    n = make_pe(is64, 1, 0);
    write_file_bytes(L"g.exe", g_img, n);
    BEGIN("g", L"g.exe", TRUE);
    END("g", FALSE);
    put(b); dump_file("_g", L"g.exe");
    // H: empty data (cb 0, lpData non-NULL) and odd sizes.
    n = make_pe(is64, 0, 0);
    write_file_bytes(L"h.exe", g_img, n);
    BEGIN("h", L"h.exe", FALSE);
    UPD("h_cb0", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, "q", 0);
    UPD("h_cb3", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(2), 0x409, "abc", 3);
    UPD("h_cb1", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(3), 0x409, "z", 1);
    END("h", FALSE);
    put(b); dump_file("_h", L"h.exe");
}


// Round two: section placement when .rsrc must grow past the next section,
// header fields, named-entry deletes, name ordering, string alignment and
// overlay data.
static void set_section_after_rsrc_name(const char* name, unsigned characteristics) {
    // The third section header follows .text and .rsrc.
    unsigned opt = 0x40 + 4 + 20;
    unsigned opt_size = *(unsigned short*)(g_img + 0x40 + 4 + 16);
    unsigned sec = opt + opt_size + 80;
    zero(g_img + sec, 8);
    lstrcpyA((char*)g_img + sec, name);
    *(unsigned*)(g_img + sec + 36) = characteristics;
}
static void round_two(void) {
    HANDLE hu;
    static char big[0x1800];
    for (int i = 0; i < 0x1800; ++i) big[i] = (char)(i & 0x7F);
    for (int is64 = 1; is64 >= 0; --is64) {
        const char* b = is64 ? "r2_pe64" : "r2_pe32";
        put("== round2 "); put(b); endl();
        unsigned n = make_pe(is64, 1, 1);
        write_file_bytes(L"e3.exe", g_img, n);
        BEGIN("e3", L"e3.exe", FALSE);
        UPD("e3_huge", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(2), 0x409, big, 0x1800);
        END("e3", FALSE);
        put(b); dump_file("_e3", L"e3.exe");
        n = make_pe(is64, 1, 1);
        set_section_after_rsrc_name(".data", 0xC0000040);
        { unsigned opt = 0x40 + 4 + 20; unsigned dd = opt + (is64 ? 112 : 96); *(unsigned*)(g_img + dd + 40) = 0; *(unsigned*)(g_img + dd + 44) = 0; }
        write_file_bytes(L"i.exe", g_img, n);
        BEGIN("i_small", L"i.exe", FALSE);
        UPD("i_small", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(2), 0x409, "small", 5);
        END("i_small", FALSE);
        put(b); dump_file("_i_small", L"i.exe");
        write_file_bytes(L"i.exe", g_img, n);
        BEGIN("i_big", L"i.exe", FALSE);
        UPD("i_big", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(2), 0x409, big, 0x900);
        END("i_big", FALSE);
        put(b); dump_file("_i_big", L"i.exe");
        // J: nonzero CheckSum, COFF TimeDateStamp and resource-directory header fields.
        n = make_pe(is64, 1, 0);
        { unsigned opt = 0x40 + 4 + 20; *(unsigned*)(g_img + opt + 64) = 0x12345; *(unsigned*)(g_img + 0x40 + 4 + 4) = 0x5F5E1000;
          *(unsigned*)(g_img + 0x400) = 0x11; *(unsigned*)(g_img + 0x404) = 0x22334455; *(unsigned short*)(g_img + 0x408) = 7; *(unsigned short*)(g_img + 0x40A) = 3;
          *(unsigned*)(g_img + 0x418 + 4) = 0x66778899; }
        write_file_bytes(L"j.exe", g_img, n);
        BEGIN("j", L"j.exe", FALSE);
        UPD("j_add", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(3), 0x409, "j", 1);
        END("j", FALSE);
        put(b); dump_file("_j", L"j.exe");
        write_file_bytes(L"j.exe", g_img, n);
        BEGIN("j_noop", L"j.exe", FALSE);
        END("j_noop", FALSE);
        put(b); dump_file("_j_noop", L"j.exe");
        // K: named resources: add, then delete / replace in later sessions.
        n = make_pe(is64, 0, 0);
        write_file_bytes(L"k.exe", g_img, n);
        BEGIN("k1", L"k.exe", FALSE);
        UPD("k1_add", L"Abc", L"Def", 0x409, "named", 5);
        UPD("k1_add2", L"Abc", L"Ghi", 0x409, "other", 5);
        END("k1", FALSE);
        put(b); dump_file("_k1", L"k.exe");
        BEGIN("k2", L"k.exe", FALSE);
        UPD("k2_delete_upper", L"ABC", L"DEF", 0x409, 0, 0);
        END("k2", FALSE);
        put(b); dump_file("_k2", L"k.exe");
        BEGIN("k3", L"k.exe", FALSE);
        UPD("k3_delete_lower", L"abc", L"ghi", 0x409, 0, 0);
        END("k3", FALSE);
        put(b); dump_file("_k3", L"k.exe");
        BEGIN("k4", L"k.exe", FALSE);
        UPD("k4_replace", L"abc", L"ghi", 0x409, "replaced", 8);
        UPD("k4_add_lang", L"ABC", L"GHI", 0x407, "de", 2);
        END("k4", FALSE);
        put(b); dump_file("_k4", L"k.exe");
        BEGIN("k5", L"k.exe", FALSE);
        UPD("k5_delete_id_name_in_named_type", L"ABC", MAKEINTRESOURCEW(1), 0x409, 0, 0);
        END("k5", FALSE);
        BEGIN("k6", L"k.exe", FALSE);
        UPD("k6_session_add", L"New", L"One", 0x409, "1", 1);
        UPD("k6_session_delete", L"NEW", L"ONE", 0x409, 0, 0);
        END("k6", FALSE);
        put(b); dump_file("_k6", L"k.exe");
        BEGIN("k7", L"k.exe", FALSE);
        UPD("k7_delete_wrong_lang", L"ABC", L"GHI", 0x40C, 0, 0);
        END("k7", FALSE);
        put(b); dump_file("_k7", L"k.exe");
        BEGIN("k8", L"k.exe", FALSE);
        UPD("k8_delete_all_langs_1", L"ABC", L"GHI", 0x409, 0, 0);
        UPD("k8_delete_all_langs_2", L"ABC", L"GHI", 0x407, 0, 0);
        END("k8", FALSE);
        put(b); dump_file("_k8", L"k.exe");
        // L: delete an id resource loaded from the file, leaving empty dirs.
        n = make_pe(is64, 1, 0);
        write_file_bytes(L"l.exe", g_img, n);
        BEGIN("l", L"l.exe", FALSE);
        UPD("l_delete_loaded", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, 0, 0);
        UPD("l_add_other", MAKEINTRESOURCEW(5), MAKEINTRESOURCEW(1), 0x409, "dlg", 3);
        END("l", FALSE);
        put(b); dump_file("_l", L"l.exe");
        // M: ordering of named entries and string alignment.
        n = make_pe(is64, 0, 0);
        write_file_bytes(L"m.exe", g_img, n);
        BEGIN("m", L"m.exe", FALSE);
        UPD("m1", L"b", MAKEINTRESOURCEW(1), 0x409, "1", 1);
        UPD("m2", L"a_b", MAKEINTRESOURCEW(1), 0x409, "2", 1);
        UPD("m3", L"A[B", MAKEINTRESOURCEW(1), 0x409, "3", 1);
        UPD("m4", L"AB", MAKEINTRESOURCEW(1), 0x409, "4", 1);
        UPD("m5", L"ABC", MAKEINTRESOURCEW(1), 0x409, "5", 1);
        UPD("m6", L"\x00e9t\x00e9", MAKEINTRESOURCEW(1), 0x409, "6", 1);
        UPD("m7", L"1x", MAKEINTRESOURCEW(1), 0x409, "7", 1);
        UPD("m8", MAKEINTRESOURCEW(10), L"zz", 0x409, "8", 1);
        UPD("m9", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(4), 0x409, "9", 1);
        END("m", FALSE);
        put(b); dump_file("_m", L"m.exe");
        n = make_pe(is64, 0, 0);
        write_file_bytes(L"n.exe", g_img, n);
        BEGIN("n", L"n.exe", FALSE);
        UPD("n_odd_string", L"AB", MAKEINTRESOURCEW(1), 0x409, "abcdefgh", 8);
        END("n", FALSE);
        put(b); dump_file("_n", L"n.exe");
        // O: overlay bytes after the last section.
        n = make_pe(is64, 0, 0);
        for (int i = 0; i < 16; ++i) g_img[n + i] = (unsigned char)("OVERLAY-OVERLAY!"[i]);
        write_file_bytes(L"o.exe", g_img, n + 16);
        BEGIN("o", L"o.exe", FALSE);
        UPD("o_add", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, "o", 1);
        END("o", FALSE);
        put(b); dump_file("_o", L"o.exe");
        n = make_pe(is64, 1, 0);
        for (int i = 0; i < 16; ++i) g_img[n + i] = (unsigned char)("OVERLAY-OVERLAY!"[i]);
        write_file_bytes(L"o2.exe", g_img, n + 16);
        BEGIN("o2", L"o2.exe", FALSE);
        UPD("o2_add", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(2), 0x409, big, 0x300);
        END("o2", FALSE);
        put(b); dump_file("_o2", L"o2.exe");
    }
}

// Round three: alignment after the name strings, header bookkeeping from
// bogus inputs, a following non-relocation section that must move, and a
// shrinking resource section.
static void round_three(void) {
    HANDLE hu;
    static char big[0x1800];
    for (int i = 0; i < 0x1800; ++i) big[i] = (char)(i & 0x7F);
    for (int is64 = 1; is64 >= 0; --is64) {
        const char* b = is64 ? "r3_pe64" : "r3_pe32";
        put("== round3 "); put(b); endl();
        unsigned n = make_pe(is64, 0, 0);
        write_file_bytes(L"r.exe", g_img, n);
        BEGIN("r", L"r.exe", FALSE);
        UPD("r_one_char_type", L"A", MAKEINTRESOURCEW(1), 0x409, "rr", 2);
        END("r", FALSE);
        put(b); dump_file("_r", L"r.exe");
        n = make_pe(is64, 0, 0);
        write_file_bytes(L"r2.exe", g_img, n);
        BEGIN("r2", L"r2.exe", FALSE);
        UPD("r2_three_char_type", L"ABC", MAKEINTRESOURCEW(1), 0x409, "rr", 2);
        UPD("r2_one_char_name", MAKEINTRESOURCEW(10), L"Q", 0x409, "q", 1);
        END("r2", FALSE);
        put(b); dump_file("_r2", L"r2.exe");
        n = make_pe(is64, 1, 0);
        { unsigned opt = 0x40 + 4 + 20; *(unsigned*)(g_img + opt + 8) = 0x12340; *(unsigned*)(g_img + opt + 56) = 0x9000; *(unsigned*)(g_img + opt + 4) = 0x777; }
        write_file_bytes(L"s.exe", g_img, n);
        BEGIN("s", L"s.exe", FALSE);
        UPD("s_add", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(2), 0x409, big, 0x300);
        END("s", FALSE);
        put(b); dump_file("_s", L"s.exe");
        n = make_pe(is64, 1, 1);
        set_section_after_rsrc_name(".data", 0xC0000040);
        { unsigned opt = 0x40 + 4 + 20; unsigned dd = opt + (is64 ? 112 : 96); *(unsigned*)(g_img + dd + 40) = 0; *(unsigned*)(g_img + dd + 44) = 0;
          *(unsigned*)(g_img + dd + 8 * 9) = 0x3004; *(unsigned*)(g_img + dd + 8 * 9 + 4) = 4; }
        write_file_bytes(L"t.exe", g_img, n);
        BEGIN("t", L"t.exe", FALSE);
        UPD("t_huge", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(2), 0x409, big, 0x1800);
        END("t", FALSE);
        put(b); dump_file("_t", L"t.exe");
        // t2: which data directories follow a moved section: one at its
        // start (IAT, 12), one inside it (debug, 6), one in .reloc itself.
        n = make_pe(is64, 1, 1);
        { unsigned opt = 0x40 + 4 + 20; unsigned dd = opt + (is64 ? 112 : 96);
          *(unsigned*)(g_img + dd + 8 * 12) = 0x3000; *(unsigned*)(g_img + dd + 8 * 12 + 4) = 8;
          *(unsigned*)(g_img + dd + 8 * 6) = 0x3004; *(unsigned*)(g_img + dd + 8 * 6 + 4) = 4;
          *(unsigned*)(g_img + dd + 8 * 1) = 0x1008; *(unsigned*)(g_img + dd + 8 * 1 + 4) = 4; }
        write_file_bytes(L"t2.exe", g_img, n);
        BEGIN("t2", L"t2.exe", FALSE);
        UPD("t2_huge", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(2), 0x409, big, 0x1800);
        END("t2", FALSE);
        put(b); dump_file("_t2", L"t2.exe");
        n = make_pe(is64, 1, 1);
        write_file_bytes(L"u.exe", g_img, n);
        BEGIN("u1", L"u.exe", FALSE);
        UPD("u1_big", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(2), 0x409, big, 0x1800);
        END("u1", FALSE);
        BEGIN("u2", L"u.exe", TRUE);
        UPD("u2_small", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(3), 0x409, "x", 1);
        END("u2", FALSE);
        put(b); dump_file("_u", L"u.exe");
    }
}

void WINAPI probe_main(void) {
    LPWSTR cmd = GetCommandLineW();
    WCHAR path[260]; int pi = 0; int inq = 0; LPWSTR p = cmd;
    if (*p == L'"') { ++p; while (*p && *p != L'"') ++p; if (*p) ++p; } else { while (*p && *p != L' ') ++p; }
    while (*p == L' ') ++p;
    if (*p == L'"') { inq = 1; ++p; }
    while (*p && pi < 259 && (inq ? *p != L'"' : *p != L' ')) path[pi++] = *p++;
    path[pi] = 0;
    g_out = CreateFileW(path, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
    put(BITS_BANNER);
    GetTempPathW(MAX_PATH, g_dir);
    lstrcatW(g_dir, L"vitreo_updres_probe\\");
    CreateDirectoryW(g_dir, 0);

    run_bitness(1);
    run_bitness(0);

    put("== errors\r\n");
    HANDLE hu;
    BEGIN("missing", L"missing.exe", FALSE);
    write_file_bytes(L"text.txt", "not a pe file at all, just text bytes", 37);
    BEGIN("not_pe", L"text.txt", FALSE);
    zero(g_img, 0x40); g_img[0] = 'M'; g_img[1] = 'Z';
    write_file_bytes(L"mzonly.exe", g_img, 0x40);
    BEGIN("mz_only", L"mzonly.exe", FALSE);
    write_file_bytes(L"empty.exe", g_img, 0);
    BEGIN("empty_file", L"empty.exe", FALSE);
    {
        unsigned n = make_pe(1, 0, 0);
        write_file_bytes(L"ro.exe", g_img, n);
        WCHAR q[MAX_PATH]; path_of(q, L"ro.exe");
        SetFileAttributesW(q, FILE_ATTRIBUTE_READONLY);
        BEGIN("readonly", L"ro.exe", FALSE);
        if (hu) EndUpdateResourceW(hu, TRUE);
        SetFileAttributesW(q, FILE_ATTRIBUTE_NORMAL);
        HANDLE locked = CreateFileW(q, GENERIC_READ, 0, 0, OPEN_EXISTING, 0, 0);
        BEGIN("share_locked", L"ro.exe", FALSE);
        if (hu) {
            UPD("share_locked_add", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, "x", 1);
            END("share_locked", FALSE);
        }
        CloseHandle(locked);
        HANDLE shared = CreateFileW(q, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
        BEGIN("share_readers", L"ro.exe", FALSE);
        if (hu) {
            UPD("share_readers_add", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, "x", 1);
            END("share_readers", FALSE);
        }
        CloseHandle(shared);
    }
    SetLastError(0xDEAD); hu = BeginUpdateResourceW(0, FALSE);
    put("begin null"); kv("ok", hu != 0, 1); kv("err", GetLastError(), 8); endl();
    SetLastError(0xDEAD); hu = BeginUpdateResourceA("", FALSE);
    put("begin empty_a"); kv("ok", hu != 0, 1); kv("err", GetLastError(), 8); endl();
    {
        unsigned n = make_pe(1, 0, 0);
        write_file_bytes(L"args.exe", g_img, n);
        BEGIN("args", L"args.exe", FALSE);
        UPD("null_type", 0, MAKEINTRESOURCEW(1), 0x409, "x", 1);
        UPD("null_name", MAKEINTRESOURCEW(10), 0, 0x409, "x", 1);
        UPD("null_data_cb", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, 0, 4);
        UPD("empty_type", L"", MAKEINTRESOURCEW(1), 0x409, "x", 1);
        UPD("empty_name", MAKEINTRESOURCEW(10), L"", 0x409, "x", 1);
        UPD("hash_name", MAKEINTRESOURCEW(10), L"#12", 0x409, "x", 1);
        UPD("hash_bad", L"#abc", MAKEINTRESOURCEW(1), 0x409, "x", 1);
        UPD("type_zero_id", MAKEINTRESOURCEW(0), MAKEINTRESOURCEW(1), 0x409, "x", 1);
        UPD("lang_ffff", MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(5), 0xFFFF, "x", 1);
        END("args", FALSE);
        dump_file("args", L"args.exe");
        SetLastError(0xDEAD);
        BOOL r = UpdateResourceW(hu, MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, "x", 1);
        put("update after_end"); kv("ret", r, 8); kv("err", GetLastError(), 8); endl();
        SetLastError(0xDEAD); r = EndUpdateResourceW(hu, FALSE);
        put("end_update after_end"); kv("ret", r, 8); kv("err", GetLastError(), 8); endl();
    }
    {
        // ANSI entry points.
        unsigned n = make_pe(1, 0, 0);
        write_file_bytes(L"ansi.exe", g_img, n);
        char ap[MAX_PATH]; WCHAR wp[MAX_PATH]; path_of(wp, L"ansi.exe");
        int i = 0; for (; wp[i]; ++i) ap[i] = (char)wp[i];
        ap[i] = 0;
        BOOL r;
        SetLastError(0xDEAD); hu = BeginUpdateResourceA(ap, FALSE);
        put("begin ansi"); kv("ok", hu != 0, 1); kv("err", GetLastError(), 8); endl();
        SetLastError(0xDEAD); r = UpdateResourceA(hu, "Typ", "nm", 0x409, "ansi", 4);
        put("update ansi_named"); kv("ret", r, 8); kv("err", GetLastError(), 8); endl();
        SetLastError(0xDEAD); r = UpdateResourceA(hu, MAKEINTRESOURCEA(10), "#5", 0x409, "five", 4);
        put("update ansi_hash"); kv("ret", r, 8); kv("err", GetLastError(), 8); endl();
        SetLastError(0xDEAD); r = EndUpdateResourceA(hu, FALSE);
        put("end_update ansi"); kv("ret", r, 8); kv("err", GetLastError(), 8); endl();
        dump_file("ansi", L"ansi.exe");
    }
    round_two();
    round_three();
    BOOL r;
    SetLastError(0xDEAD); r = UpdateResourceW(0, MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, "x", 1);
    put("update null"); kv("ret", r, 8); kv("err", GetLastError(), 8); endl();
    SetLastError(0xDEAD); r = EndUpdateResourceW(0, TRUE);
    put("end_update null"); kv("ret", r, 8); kv("err", GetLastError(), 8); endl();
    SetLastError(0xDEAD); r = EndUpdateResourceW(0, FALSE);
    put("end_update null_commit"); kv("ret", r, 8); kv("err", GetLastError(), 8); endl();
#ifndef _WIN64
    // x64 dereferences a bogus update handle (access violation); x86 checks it.
    SetLastError(0xDEAD); r = UpdateResourceW((HANDLE)(ULONG_PTR)0x1234, MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(1), 0x409, "x", 1);
    put("update bogus"); kv("ret", r, 8); kv("err", GetLastError(), 8); endl();
    SetLastError(0xDEAD); r = EndUpdateResourceW((HANDLE)(ULONG_PTR)0x1234, FALSE);
    put("end_update bogus"); kv("ret", r, 8); kv("err", GetLastError(), 8); endl();
#endif
    CloseHandle(g_out);
    ExitProcess(0);
}
