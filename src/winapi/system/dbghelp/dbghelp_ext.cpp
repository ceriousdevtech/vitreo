// SPDX-License-Identifier: LGPL-2.1-only
/// @file dbghelp_ext.cpp
/// @brief The rest of dbghelp's documented surface that Dr. Mingw's
/// mgwhelp.dll forwards (GIMP's crash handler): image helpers, API
/// versions, name matching, file search helpers, module enumeration and
/// loading, callback registration, and the symbol queries.
///
/// Contract: Microsoft Learn (dbghelp / imagehlp pages) and the SDK
/// DbgHelp.h (structure layouts; IMAGEHLP_MODULE 572 / IMAGEHLP_MODULEW 1116
/// on x86, IMAGEHLP_MODULE64 1680 / IMAGEHLP_MODULEW64 3264 on both), and
/// tools/oracle_probe/dbghelp_gimp_probe.c on Windows 11
/// (tests/oracle_data/dbghelp_gimp_probe{32,64}.expected, x86 = x64 except
/// where noted), which records every return value and last error for a
/// process handle with no symbol session, a session with no modules, and the
/// image and file helpers.
///
/// Vitreo's symbol handler has no symbol source (no PDB reader and no
/// export-table symbols): with modules in the session a symbol query fails
/// with the measured "not found" error and a one-time UNIMPLEMENTED line
/// (dbghelp.cpp report_no_symbols).

#include "winapi/system/dbghelp/dbghelp.hpp"
#include "winapi/system/dbghelp/dbghelp_internal.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline dbghelp {

namespace {

constexpr u32 kErrNoMoreFiles = 18;
constexpr u32 kErrInvalidAddress = 487;
constexpr u32 kErrDirectory = 267;

std::mutex& lookup_mutex() {
    static std::mutex m;
    return m;
}
std::function<GuestAddr(const char*, const char*)>& export_lookup() {
    static std::function<GuestAddr(const char*, const char*)> f;
    return f;
}

/// Walks a stdcall argument list: DWORD64 takes two slots on x86.
struct Args {
    Marshaler& m;
    usize i{0};
    bool x64;
    explicit Args(Marshaler& mm) : m(mm), x64(mm.cpu_is_64bit()) {}
    u64 ptr() { return x64 ? m.arg(i++) : m.arg32(i++); }
    u32 dword() { return m.arg32(i++); }
    u64 qword() {
        if (x64) return m.arg(i++);
        const u64 lo = m.arg32(i++);
        const u64 hi = m.arg32(i++);
        return lo | (hi << 32);
    }
};

/// Guest scratch for strings handed to kernel32, freed at scope end.
struct Scratch {
    GuestMemory& mem;
    GuestAddr base{0};
    usize size;
    Scratch(GuestMemory& m, usize n) : mem(m), size(n) {
        base = mem.map_first_fit(0x10780000, size, MemoryProtection::ReadWrite);
    }
    ~Scratch() {
        if (base) (void)mem.unmap_region(base, size);
    }
};

std::string read_ansi(Marshaler& m, GuestAddr p) {
    if (p == 0) return {};
    return m.read_ansi_string(p, 32768).value_or("");
}

std::u16string read_wide(Marshaler& m, GuestAddr p) {
    std::u16string out;
    for (usize i = 0; p != 0 && i < 32768; ++i) {
        const auto c = m.read_u16(p + 2 * i);
        if (c.is_err() || c.value() == 0) break;
        out.push_back(static_cast<char16_t>(c.value()));
    }
    return out;
}

std::u16string widen(const std::string& s) {
    std::u16string out;
    for (char c : s) out.push_back(static_cast<char16_t>(static_cast<unsigned char>(c)));
    return out;
}

std::string narrow(std::u16string_view s) {
    std::string out;
    for (char16_t c : s) out.push_back(c < 0x100 ? static_cast<char>(c) : '?');
    return out;
}

void write_ansi(Marshaler& m, GuestAddr at, const std::string& s, usize cap) {
    if (at == 0 || cap == 0) return;
    const usize n = std::min(s.size(), cap - 1);
    (void)m.memory().write_bytes(at, reinterpret_cast<const Byte*>(s.data()), n);
    (void)m.write_u8(at + n, 0);
}

void write_wide(Marshaler& m, GuestAddr at, std::u16string_view s, usize cap) {
    if (at == 0 || cap == 0) return;
    const usize n = std::min(s.size(), cap - 1);
    for (usize i = 0; i < n; ++i) (void)m.write_u16(at + 2 * i, s[i]);
    (void)m.write_u16(at + 2 * n, 0);
}

/// Call a kernel32 export from the host (a guest call through its thunk).
std::optional<u64> k32(Marshaler& m, const char* name, std::initializer_list<u64> args) {
    std::function<GuestAddr(const char*, const char*)> lookup;
    {
        std::lock_guard lock(lookup_mutex());
        lookup = export_lookup();
    }
    const auto call = detail::guest_call();
    const GuestAddr fn = lookup ? lookup("kernel32.dll", name) : 0;
    if (!call || fn == 0) return std::nullopt;
    std::vector<u64> v(args);
    const u64 r = call(fn, v.data(), v.size(), m.cpu_is_64bit());
    return m.cpu_is_64bit() ? r : (r & 0xFFFFFFFFu);
}

}  // namespace

std::optional<u64> detail::kernel32_call(Marshaler& m, const char* name,
                                         std::initializer_list<u64> args) {
    return k32(m, name, args);
}

u64& detail::parent_window() {
    static u64 window = 0;
    return window;
}

namespace {

void unimplemented_once(const char* api, const char* what) {
    static std::mutex mu;
    static std::vector<std::string> seen;
    std::lock_guard lock(mu);
    const std::string key = std::string(api) + what;
    if (std::find(seen.begin(), seen.end(), key) != seen.end()) return;
    seen.push_back(key);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED dbghelp!%s: %s\n", api, what);
}

/// The guest-side kernel32 path for the file helpers is not wired:
/// FALSE with ERROR_CALL_NOT_IMPLEMENTED, loudly.
void no_kernel32(Marshaler& m, const char* api) {
    unimplemented_once(api, "no kernel32 call path from dbghelp");
    set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    m.set_return(0);
}

// --------------------------------------------------------------- versions

/// Per-process static API_VERSION / EXT_API_VERSION blocks (8 bytes each).
GuestAddr static_block(Marshaler& m) {
    static std::mutex mu;
    static GuestMemory* owner = nullptr;
    static GuestAddr block = 0;
    std::lock_guard lock(mu);
    if (owner != &m.memory() || block == 0) {
        owner = &m.memory();
        block = m.memory().map_first_fit(0x10790000, 0x1000, MemoryProtection::ReadWrite);
        if (block) {
            // ImagehlpApiVersion 4.0.5.0; ExtensionApiVersion 10.0.6.0 (measured).
            const u16 api[4] = {4, 0, 5, 0};
            const u16 ext[4] = {10, 0, 6, 0};
            for (u32 i = 0; i < 4; ++i) {
                (void)m.write_u16(block + 2 * i, api[i]);
                (void)m.write_u16(block + 16 + 2 * i, ext[i]);
            }
        }
    }
    return block;
}

// LPAPI_VERSION ImagehlpApiVersion(void)
void dbghelp_ImagehlpApiVersion(Marshaler& m) { m.set_return(static_block(m)); }

// LPAPI_VERSION ImagehlpApiVersionEx(LPAPI_VERSION AppVersion): measured,
// the returned block (not ImagehlpApiVersion's) holds the caller's version.
void dbghelp_ImagehlpApiVersionEx(Marshaler& m) {
    const GuestAddr app = m.arg_ptr(0);
    const GuestAddr block = static_block(m);
    if (block && app) {
        for (u32 i = 0; i < 4; ++i) (void)m.write_u16(block + 8 + 2 * i, m.read_u16(app + 2 * i).value_or(0));
    }
    m.set_return(block ? block + 8 : 0);
}

// LPEXT_API_VERSION ExtensionApiVersion(void)
void dbghelp_ExtensionApiVersion(Marshaler& m) {
    const GuestAddr block = static_block(m);
    m.set_return(block ? block + 16 : 0);
}

// VOID WinDbgExtensionDllInit(PWINDBG_EXTENSION_APIS, USHORT, USHORT): the
// debugger-extension entry point; dbghelp keeps the callbacks for its own
// extension commands, which nothing in a process calls. No last error.
void dbghelp_WinDbgExtensionDllInit(Marshaler& m) {
    (void)m.arg_ptr(0);
    (void)m.arg(1);
    (void)m.arg(2);
}

// BOOL SymSetParentWindow(HWND): TRUE for any window, NULL included; the
// window is what SymGetParentWindow then reads (dbgeng_dbghelp_probe).
void dbghelp_SymSetParentWindow(Marshaler& m) {
    detail::parent_window() = m.arg_ptr(0);
    m.set_return(1);
}

// ------------------------------------------------------------- matching

char16_t fold(char16_t c) { return (c >= 'A' && c <= 'Z') ? static_cast<char16_t>(c + 32) : c; }

/// SymMatchString's wildcard grammar (measured): '*' any run, '?' one
/// character, "[...]" a character set (ranges with '-'), and '+' or '#'
/// after an element repeats that element zero or more times ("a+" matches
/// "a" and "aaa" but not "a+"; a leading '+' or '#' matches only the empty
/// string; dbgeng_dbghelp_probe case 209); everything else literal ('!'
/// too). An empty expression matches nothing.
bool glob(std::u16string_view s, std::u16string_view p, bool case_sensitive) {
    if (p.empty()) return s.empty();
    const auto eq = [&](char16_t a, char16_t b) { return case_sensitive ? a == b : fold(a) == fold(b); };
    const auto repeat = [](char16_t c) { return c == u'+' || c == u'#'; };
    if (repeat(p[0])) return glob(s, p.substr(1), case_sensitive);
    // One element ('?', "[...]" or a literal) and whether s[0] matches it.
    usize element = 1;
    if (p[0] == u'[') {
        const usize close = p.find(u']', 1);
        if (close != std::u16string_view::npos) element = close + 1;
    }
    if (p[0] != u'*' && element < p.size() && repeat(p[element])) {
        const auto one = p.substr(0, element);
        const auto rest = p.substr(element + 1);
        usize i = 0;
        while (true) {
            if (glob(s.substr(i), rest, case_sensitive)) return true;
            if (i >= s.size() || !glob(s.substr(i, 1), one, case_sensitive)) return false;
            ++i;
        }
    }
    if (p[0] == u'*') {
        for (usize i = 0; i <= s.size(); ++i)
            if (glob(s.substr(i), p.substr(1), case_sensitive)) return true;
        return false;
    }
    if (s.empty()) return false;
    if (p[0] == u'?') return glob(s.substr(1), p.substr(1), case_sensitive);
    if (p[0] == u'[') {
        const usize close = p.find(u']', 1);
        if (close != std::u16string_view::npos) {
            const auto set = p.substr(1, close - 1);
            bool hit = false;
            for (usize k = 0; k < set.size(); ++k) {
                if (k + 2 < set.size() && set[k + 1] == u'-') {
                    const char16_t lo = case_sensitive ? set[k] : fold(set[k]);
                    const char16_t hi = case_sensitive ? set[k + 2] : fold(set[k + 2]);
                    const char16_t c = case_sensitive ? s[0] : fold(s[0]);
                    hit = hit || (c >= lo && c <= hi);
                    k += 2;
                } else {
                    hit = hit || eq(s[0], set[k]);
                }
            }
            return hit && glob(s.substr(1), p.substr(close + 1), case_sensitive);
        }
    }
    return eq(s[0], p[0]) && glob(s.substr(1), p.substr(1), case_sensitive);
}

// BOOL SymMatchString(PCSTR string, PCSTR expression, BOOL fCase)
void dbghelp_SymMatchString(Marshaler& m) {
    // dbgeng_dbghelp_probe: a NULL string or expression is FALSE with
    // ERROR_INVALID_HANDLE (6).
    if (m.arg_ptr(0) == 0 || m.arg_ptr(1) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const std::string s = read_ansi(m, m.arg_ptr(0));
    const std::string p = read_ansi(m, m.arg_ptr(1));
    const bool cs = m.arg32(2) != 0;
    m.set_return(!p.empty() && glob(widen(s), widen(p), cs) ? 1u : 0u);
}

/// SymMatchFileName(W): compare from the ends backwards, case-insensitive,
/// '/' equal to '\\'; TRUE when the whole Match was consumed. The stop
/// pointers are where the comparison ended (one before the start when a
/// string was consumed) (measured, SymMatchFileName lines).
template <bool Wide>
void sym_match_file_name(Marshaler& m) {
    const GuestAddr f = m.arg_ptr(0), p = m.arg_ptr(1), fstop = m.arg_ptr(2), mstop = m.arg_ptr(3);
    const std::u16string file = Wide ? read_wide(m, f) : widen(read_ansi(m, f));
    const std::u16string match = Wide ? read_wide(m, p) : widen(read_ansi(m, p));
    const auto norm = [](char16_t c) { return c == u'/' ? u'\\' : fold(c); };
    i64 i = static_cast<i64>(file.size()) - 1, j = static_cast<i64>(match.size()) - 1;
    while (i >= 0 && j >= 0 && norm(file[static_cast<usize>(i)]) == norm(match[static_cast<usize>(j)])) {
        --i;
        --j;
    }
    const u64 unit = Wide ? 2 : 1;
    if (fstop) (void)m.write_ptr(fstop, f + static_cast<u64>(i) * unit);
    if (mstop) (void)m.write_ptr(mstop, p + static_cast<u64>(j) * unit);
    m.set_return(j < 0 ? 1u : 0u);
}

// BOOL SymUnDName(PIMAGEHLP_SYMBOL sym, PSTR out, DWORD len) / SymUnDName64:
// Name (offset 20 / 28) undecorated to the bare name (UNDNAME_NAME_ONLY);
// an undecorated name is copied; the result is cut to fit (measured).
template <bool Sym64>
void sym_undname(Marshaler& m) {
    constexpr u32 UNDNAME_NAME_ONLY = 0x1000;
    const GuestAddr sym = m.arg_ptr(0), out = m.arg_ptr(1);
    const u32 len = m.arg32(2);
    if (sym == 0 || out == 0 || len == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const std::string name = read_ansi(m, sym + (Sym64 ? 28 : 20));
    std::string text = detail::undecorate(name, UNDNAME_NAME_ONLY);
    if (text.empty()) text = name;
    write_ansi(m, out, text, len);
    m.set_return(1);
}

// --------------------------------------------------------- image helpers

struct Image {
    GuestAddr nt{0};
    bool pe64{false};
    u16 sections{0};
    GuestAddr first_section{0};
};

std::optional<Image> image_at(Marshaler& m, GuestAddr nt) {
    if (nt == 0 || m.read_u32(nt).value_or(0) != 0x00004550u) return std::nullopt;
    Image img;
    img.nt = nt;
    const u16 magic = m.read_u16(nt + 24).value_or(0);
    img.pe64 = magic == 0x20B;
    img.sections = m.read_u16(nt + 6).value_or(0);
    img.first_section = nt + 24 + m.read_u16(nt + 20).value_or(0);
    return img;
}

/// The section holding @p rva (VirtualAddress <= rva < VirtualAddress +
/// max(VirtualSize, SizeOfRawData)), or 0.
GuestAddr section_for(Marshaler& m, const Image& img, u32 rva) {
    GuestAddr sec = img.first_section;
    for (u16 i = 0; i < img.sections; ++i, sec += 40) {
        const u32 vsize = m.read_u32(sec + 8).value_or(0);
        const u32 va = m.read_u32(sec + 12).value_or(0);
        const u32 raw = m.read_u32(sec + 16).value_or(0);
        const u32 span = std::max(vsize, raw);
        if (rva >= va && rva - va < span) return sec;
    }
    return 0;
}

// PIMAGE_SECTION_HEADER ImageRvaToSection(PIMAGE_NT_HEADERS, PVOID, ULONG)
void dbghelp_ImageRvaToSection(Marshaler& m) {
    const auto img = image_at(m, m.arg_ptr(0));
    (void)m.arg_ptr(1);
    m.set_return(img ? section_for(m, *img, m.arg32(2)) : 0);
}

// PVOID ImageRvaToVa(PIMAGE_NT_HEADERS, PVOID Base, ULONG Rva,
//                    PIMAGE_SECTION_HEADER* LastRvaSection): the file-layout
// address Base + PointerToRawData + (Rva - VirtualAddress) (measured).
void dbghelp_ImageRvaToVa(Marshaler& m) {
    const auto img = image_at(m, m.arg_ptr(0));
    const GuestAddr base = m.arg_ptr(1);
    const u32 rva = m.arg32(2);
    const GuestAddr last = m.arg_ptr(3);
    const GuestAddr sec = img ? section_for(m, *img, rva) : 0;
    if (sec == 0) {
        m.set_return(0);
        return;
    }
    if (last) (void)m.write_ptr(last, sec);
    const u32 va = m.read_u32(sec + 12).value_or(0);
    const u32 raw_ptr = m.read_u32(sec + 20).value_or(0);
    m.set_return(base + raw_ptr + (rva - va));
}

// PVOID ImageDirectoryEntryToDataEx(PVOID Base, BOOLEAN MappedAsImage,
//     USHORT DirectoryEntry, PULONG Size, PIMAGE_SECTION_HEADER* FoundHeader):
// ImageDirectoryEntryToData plus FoundHeader, which is NULL for a mapped
// image and the section header for a file; untouched when the directory is
// empty (measured).
void dbghelp_ImageDirectoryEntryToDataEx(Marshaler& m) {
    const GuestAddr base = m.arg_ptr(0);
    const bool mapped = (m.arg32(1) & 0xFFu) != 0;
    const u32 entry = m.arg32(2) & 0xFFFFu;
    const GuestAddr size_out = m.arg_ptr(3);
    const GuestAddr header_out = m.arg_ptr(4);
    auto give = [&](GuestAddr p, u32 size) {
        if (size_out) (void)m.write_u32(size_out, size);
        m.set_return(p);
    };
    if (base == 0 || m.read_u16(base).is_err()) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const u32 lfanew = m.read_u32(base + 0x3C).value_or(0);
    const auto img = m.read_u16(base).value_or(0) == 0x5A4D && lfanew < 0x10000000u ? image_at(m, base + lfanew)
                                                                                   : std::nullopt;
    if (!img) {
        set_last_error(error_codes::ERROR_BAD_EXE_FORMAT);
        give(0, 0);
        return;
    }
    const GuestAddr opt = img->nt + 24;
    const u32 dir_count = m.read_u32(opt + (img->pe64 ? 108 : 92)).value_or(0);
    if (entry >= dir_count) return give(0, 0);
    const GuestAddr dir = opt + (img->pe64 ? 112 : 96) + 8ull * entry;
    const u32 rva = m.read_u32(dir).value_or(0);
    const u32 size = m.read_u32(dir + 4).value_or(0);
    if (rva == 0) return give(0, 0);
    if (entry == 4 /* SECURITY: a file offset */) {
        if (header_out) (void)m.write_ptr(header_out, 0);
        return mapped ? give(0, 0) : give(base + rva, size);
    }
    if (mapped) {
        if (header_out) (void)m.write_ptr(header_out, 0);
        return give(base + rva, size);
    }
    const u32 headers = m.read_u32(opt + 60).value_or(0);
    if (rva < headers) {
        if (header_out) (void)m.write_ptr(header_out, 0);
        return give(base + rva, size);
    }
    const GuestAddr sec = section_for(m, *img, rva);
    if (sec == 0) return give(0, 0);
    if (header_out) (void)m.write_ptr(header_out, sec);
    give(base + m.read_u32(sec + 20).value_or(0) + (rva - m.read_u32(sec + 12).value_or(0)), size);
}

// DWORD GetTimestampForLoadedLibrary(HMODULE): the PE TimeDateStamp,
// last error 0; an unreadable module is 0 with ERROR_INVALID_ADDRESS
// (measured).
void dbghelp_GetTimestampForLoadedLibrary(Marshaler& m) {
    const GuestAddr base = m.arg_ptr(0);
    const auto dos = base ? m.read_u16(base) : decltype(m.read_u16(0)){VResult<u16>::err(Error::NotFound)};
    const u32 lfanew = base ? m.read_u32(base + 0x3C).value_or(0) : 0;
    if (base == 0 || dos.is_err() || dos.value() != 0x5A4D || m.read_u32(base + lfanew).value_or(0) != 0x00004550u) {
        set_last_error(kErrInvalidAddress);
        m.set_return(0);
        return;
    }
    set_last_error(0);
    m.set_return(m.read_u32(base + lfanew + 8).value_or(0));
}

// ----------------------------------------------------------- file helpers

/// MakeSureDirectoryPathExists(PCSTR DirPath): every directory up to the
/// last separator, through CreateDirectoryA (measured: the last component
/// without a trailing separator is not created; NULL is
/// ERROR_INVALID_PARAMETER; an impossible path the CreateDirectory error).
void dbghelp_MakeSureDirectoryPathExists(Marshaler& m) {
    const GuestAddr p = m.arg_ptr(0);
    if (p == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const std::string path = read_ansi(m, p);
    Scratch scratch(m.memory(), 0x10000);
    if (!scratch.base) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        m.set_return(0);
        return;
    }
    usize start = 0;
    if (path.size() >= 2 && path[1] == ':') start = 3;
    else if (path.rfind("\\\\", 0) == 0) {
        // \\server\share\ is not created.
        usize k = path.find('\\', 2);
        k = k == std::string::npos ? k : path.find('\\', k + 1);
        start = k == std::string::npos ? path.size() : k + 1;
    }
    for (usize k = start; k < path.size(); ++k) {
        if (path[k] != '\\' && path[k] != '/') continue;
        const std::string prefix = path.substr(0, k);
        write_ansi(m, scratch.base, prefix, 0x10000);
        const auto attrs = k32(m, "GetFileAttributesA", {scratch.base});
        if (!attrs) return no_kernel32(m, "MakeSureDirectoryPathExists");
        if (static_cast<u32>(*attrs) != 0xFFFFFFFFu && (*attrs & 0x10) != 0) continue;
        const auto made = k32(m, "CreateDirectoryA", {scratch.base, 0});
        if (!made) return no_kernel32(m, "MakeSureDirectoryPathExists");
        if (*made == 0) {
            const u32 error = get_last_error();
            if (error != 183 /* ERROR_ALREADY_EXISTS */) {
                m.set_return(0);
                return;
            }
        }
    }
    m.set_return(1);
}

/// Find @p name below @p root (depth-first, files before subdirectories as
/// FindFirstFile lists them), through FindFirstFileW / FindNextFileW.
/// Returns the path found, or nullopt (with no kernel32 path, @p missing set).
std::optional<std::u16string> find_below(Marshaler& m, const std::u16string& root, const std::u16string& name,
                                         int depth, bool* no_k32) {
    if (depth > 32) return std::nullopt;
    Scratch scratch(m.memory(), 0x2000);
    if (!scratch.base) return std::nullopt;
    const GuestAddr data = scratch.base + 0x1000;  // WIN32_FIND_DATAW (592 bytes)
    std::u16string dir = root;
    if (!dir.empty() && dir.back() != u'\\' && dir.back() != u'/') dir.push_back(u'\\');
    std::vector<std::u16string> subdirs;
    std::optional<std::u16string> found;
    write_wide(m, scratch.base, dir + u"*", 0x800);
    const auto handle = k32(m, "FindFirstFileW", {scratch.base, data});
    if (!handle) {
        *no_k32 = true;
        return std::nullopt;
    }
    const u64 invalid = m.cpu_is_64bit() ? ~0ull : 0xFFFFFFFFull;
    if (*handle == invalid) return std::nullopt;
    for (;;) {
        const u32 attrs = m.read_u32(data).value_or(0);
        const std::u16string entry = read_wide(m, data + 44);
        if (entry != u"." && entry != u"..") {
            if ((attrs & 0x10) != 0) subdirs.push_back(dir + entry);
            else if (!found && glob(entry, name, false)) found = dir + entry;
        }
        const auto more = k32(m, "FindNextFileW", {*handle, data});
        if (!more || *more == 0) break;
    }
    (void)k32(m, "FindClose", {*handle});
    if (found) return found;
    for (const auto& sub : subdirs) {
        if (auto hit = find_below(m, sub, name, depth + 1, no_k32)) return hit;
        if (*no_k32) return std::nullopt;
    }
    return std::nullopt;
}

std::u16string file_part(const std::u16string& p) {
    const usize k = p.find_last_of(u"\\/");
    return k == std::u16string::npos ? p : p.substr(k + 1);
}

/// SearchTreeForFile(W)(Root, InputPathName, OutputPathBuffer) and
/// EnumDirTree(W)(hProcess, Root, InputPathName, OutputPathBuffer, Callback,
/// CallerData): the first file named InputPathName's file part (wildcards
/// allowed) below Root, as Root\...\name; none is FALSE with
/// ERROR_NO_MORE_FILES and an empty output (measured). EnumDirTree calls
/// Callback(path, CallerData) for each match and stops when it returns TRUE.
template <bool Wide, bool Enum>
void search_tree(Marshaler& m) {
    usize a = 0;
    if (Enum) (void)m.arg_ptr(a++);
    const GuestAddr root_p = m.arg_ptr(a++), name_p = m.arg_ptr(a++), out = m.arg_ptr(a++);
    const GuestAddr callback = Enum ? m.arg_ptr(a++) : 0;
    const u64 data = Enum ? m.arg_ptr(a++) : 0;
    const std::u16string root = Wide ? read_wide(m, root_p) : widen(read_ansi(m, root_p));
    const std::u16string name = file_part(Wide ? read_wide(m, name_p) : widen(read_ansi(m, name_p)));
    bool no_k32 = false;
    const auto hit = find_below(m, root, name, 0, &no_k32);
    if (no_k32) return no_kernel32(m, Enum ? "EnumDirTree" : "SearchTreeForFile");
    if (!hit) {
        if (out) {
            if (Wide) (void)m.write_u16(out, 0);
            else (void)m.write_u8(out, 0);
        }
        set_last_error(kErrNoMoreFiles);
        m.set_return(0);
        return;
    }
    if (Wide) write_wide(m, out, *hit, 260);
    else write_ansi(m, out, narrow(*hit), 260);
    if (Enum && callback) {
        if (const auto call = detail::guest_call()) {
            const u64 args[2] = {out, data};
            (void)call(callback, args, 2, m.cpu_is_64bit());
        }
    }
    set_last_error(0);
    m.set_return(1);
}

/// FindExecutableImage(Ex)(W)(FileName, SymbolPath, ImageFilePath[,
/// Callback, CallerData]): the file in one of SymbolPath's directories
/// (searched as SearchTreeForFile), opened for reading: the handle, the path
/// in ImageFilePath. None is NULL with ERROR_NO_MORE_FILES (measured).
template <bool Wide, bool Ex>
void find_executable(Marshaler& m) {
    const std::u16string file = Wide ? read_wide(m, m.arg_ptr(0)) : widen(read_ansi(m, m.arg_ptr(0)));
    const std::u16string path = Wide ? read_wide(m, m.arg_ptr(1)) : widen(read_ansi(m, m.arg_ptr(1)));
    const GuestAddr out = m.arg_ptr(2);
    const GuestAddr callback = Ex ? m.arg_ptr(3) : 0;
    const u64 data = Ex ? m.arg_ptr(4) : 0;
    usize start = 0;
    bool no_k32 = false;
    while (start <= path.size()) {
        usize end = path.find(u';', start);
        if (end == std::u16string::npos) end = path.size();
        const std::u16string dir = path.substr(start, end - start);
        start = end + 1;
        if (dir.empty()) continue;
        const auto hit = find_below(m, dir, file_part(file), 0, &no_k32);
        if (no_k32) return no_kernel32(m, "FindExecutableImage");
        if (!hit) continue;
        Scratch scratch(m.memory(), 0x1000);
        write_wide(m, scratch.base, *hit, 0x800);
        // CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        // NULL, OPEN_EXISTING, 0, NULL)
        const auto handle = k32(m, "CreateFileW", {scratch.base, 0x80000000u, 3, 0, 3, 0, 0});
        if (!handle) return no_kernel32(m, "FindExecutableImage");
        const u64 invalid = m.cpu_is_64bit() ? ~0ull : 0xFFFFFFFFull;
        if (*handle == invalid) continue;
        if (Wide) write_wide(m, out, *hit, 260);
        else write_ansi(m, out, narrow(*hit), 260);
        if (callback) {
            if (const auto call = detail::guest_call()) {
                const u64 args[3] = {*handle, out, data};
                const u64 keep = call(callback, args, 3, m.cpu_is_64bit()) & 0xFFFFFFFFu;
                if (keep == 0) {
                    (void)k32(m, "CloseHandle", {*handle});
                    continue;
                }
            }
        }
        set_last_error(0);
        m.set_return(*handle);
        return;
    }
    set_last_error(kErrNoMoreFiles);
    m.set_return(0);
}

/// FindDebugInfoFile(Ex)(FileName, SymbolPath, DebugFilePath[, Callback,
/// CallerData]): a .dbg file is looked for in SymbolPath's "symbols\<ext>"
/// layout; Vitreo has no .dbg reader, and measured Windows finds none for a
/// plain file either: NULL with ERROR_PATH_NOT_FOUND, or ERROR_FILE_NOT_FOUND
/// when the named file is absent, and an empty DebugFilePath.
template <bool Ex>
void find_debug_info(Marshaler& m) {
    const std::string file = read_ansi(m, m.arg_ptr(0));
    const std::string path = read_ansi(m, m.arg_ptr(1));
    const GuestAddr out = m.arg_ptr(2);
    if (Ex) {
        (void)m.arg_ptr(3);
        (void)m.arg_ptr(4);
    }
    if (out) (void)m.write_u8(out, 0);
    bool exists = false;
    Scratch scratch(m.memory(), 0x1000);
    usize start = 0;
    while (start <= path.size() && scratch.base) {
        usize end = path.find(';', start);
        if (end == std::string::npos) end = path.size();
        const std::string dir = path.substr(start, end - start);
        start = end + 1;
        if (dir.empty()) continue;
        write_ansi(m, scratch.base, dir + "\\" + file, 0x1000);
        const auto attrs = k32(m, "GetFileAttributesA", {scratch.base});
        if (!attrs) return no_kernel32(m, "FindDebugInfoFile");
        exists = exists || static_cast<u32>(*attrs) != 0xFFFFFFFFu;
    }
    set_last_error(exists ? error_codes::ERROR_PATH_NOT_FOUND : error_codes::ERROR_FILE_NOT_FOUND);
    m.set_return(0);
}

/// SymFindFileInPath(W)(hProcess, SearchPath, FileName, id, two, three,
/// flags, FoundFile, Callback, context): FileName in one of SearchPath's
/// directories ("srv*" entries need the symbol server, which Vitreo does not
/// have). The callback, when given, is called with the found path and
/// rejects it by returning TRUE. Measured: found is TRUE with the last error
/// ERROR_DIRECTORY; not found FALSE with ERROR_FILE_NOT_FOUND; no symbol
/// session is needed.
template <bool Wide>
void sym_find_file_in_path(Marshaler& m) {
    Args a(m);
    (void)a.ptr();
    const GuestAddr search_p = a.ptr(), name_p = a.ptr();
    (void)a.ptr();
    (void)a.dword();
    (void)a.dword();
    (void)a.dword();
    const GuestAddr found = a.ptr(), callback = a.ptr();
    const u64 context = a.ptr();
    const std::u16string search = Wide ? read_wide(m, search_p) : widen(read_ansi(m, search_p));
    const std::u16string name = file_part(Wide ? read_wide(m, name_p) : widen(read_ansi(m, name_p)));
    Scratch scratch(m.memory(), 0x1000);
    usize start = 0;
    bool server = false;
    while (start <= search.size() && scratch.base) {
        usize end = search.find(u';', start);
        if (end == std::u16string::npos) end = search.size();
        std::u16string dir = search.substr(start, end - start);
        start = end + 1;
        if (dir.empty()) continue;
        if (dir.size() >= 4 && fold(dir[0]) == u's' && fold(dir[1]) == u'r' && fold(dir[2]) == u'v' && dir[3] == u'*') {
            server = true;
            continue;
        }
        if (dir.back() != u'\\' && dir.back() != u'/') dir.push_back(u'\\');
        const std::u16string candidate = dir + name;
        write_wide(m, scratch.base, candidate, 0x800);
        const auto attrs = k32(m, "GetFileAttributesW", {scratch.base});
        if (!attrs) return no_kernel32(m, "SymFindFileInPath");
        if (static_cast<u32>(*attrs) == 0xFFFFFFFFu || (*attrs & 0x10) != 0) continue;
        if (Wide) write_wide(m, found, candidate, 260);
        else write_ansi(m, found, narrow(candidate), 260);
        if (callback) {
            if (const auto call = detail::guest_call()) {
                const u64 args[2] = {found, context};
                if ((call(callback, args, 2, m.cpu_is_64bit()) & 0xFFFFFFFFu) != 0) continue;
            }
        }
        set_last_error(kErrDirectory);
        m.set_return(1);
        return;
    }
    if (server) unimplemented_once("SymFindFileInPath", "symbol server (srv*) path elements");
    set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
    m.set_return(0);
}

// --------------------------------------------------------------- modules

u32 image_size_of(Marshaler& m, u64 base) {
    const u32 lfanew = m.read_u32(base + 0x3C).value_or(0);
    return m.read_u32(base + lfanew + 24 + 56).value_or(0);  // SizeOfImage
}

/// EnumerateLoadedModules / EnumerateLoadedModulesW64 /
/// EnumerateLoadedModules64(hProcess, Callback, UserContext): the process's
/// modules in load order, Callback(name, base, size, context) until it
/// returns FALSE; no symbol session is needed (measured). A NULL callback
/// is FALSE with the last error STATUS_ACCESS_VIOLATION on x64 and
/// STATUS_PARTIAL_COPY on x86 (measured).
template <bool Wide, bool Base64>
void enumerate_loaded_modules(Marshaler& m) {
    (void)m.arg(0);
    const GuestAddr callback = m.arg_ptr(1);
    const u64 context = m.arg_ptr(2);
    const bool x64 = m.cpu_is_64bit();
    if (callback == 0) {
        set_last_error(x64 ? 0xC0000005u : 0x8000000Du);
        m.set_return(0);
        return;
    }
    const auto call = detail::guest_call();
    if (!call) {
        unimplemented_once("EnumerateLoadedModules", "no guest callback path");
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0);
        return;
    }
    Scratch scratch(m.memory(), 0x1000);
    for (const auto& [base, path] : detail::process_modules()) {
        if (Wide) write_wide(m, scratch.base, widen(path), 0x400);
        else write_ansi(m, scratch.base, path, 0x800);
        const u64 size = image_size_of(m, base);
        u64 ret;
        if (x64) {
            const u64 args[4] = {scratch.base, base, size, context};
            ret = call(callback, args, 4, true);
        } else if (Base64) {
            const u64 args[5] = {scratch.base, base & 0xFFFFFFFFu, base >> 32, size, context};
            ret = call(callback, args, 5, false);
        } else {
            const u64 args[4] = {scratch.base, base & 0xFFFFFFFFu, size, context};
            ret = call(callback, args, 4, false);
        }
        if ((ret & 0xFFFFFFFFu) == 0) break;
    }
    m.set_return(1);
}

/// SymGetModuleInfo / SymGetModuleInfoW / SymGetModuleInfoW64 (Learn;
/// layouts from the SDK DbgHelp.h). No session ERROR_INVALID_HANDLE, an
/// address no session module covers ERROR_MOD_NOT_FOUND (measured). A
/// module in the session is reported with SymType SymNone and no symbols
/// (Vitreo loads none).
template <bool Wide, bool Addr64>
void sym_get_module_info(Marshaler& m) {
    Args a(m);
    const u64 key = detail::key_for(a.ptr(), a.x64);
    const u64 address = Addr64 ? a.qword() : a.dword();
    const GuestAddr info = a.ptr();
    const auto base = detail::module_base_in_session(key, address);
    if (!base) {
        m.set_return(0);
        return;
    }
    if (*base == 0) {
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
        m.set_return(0);
        return;
    }
    const u32 cb = info ? m.read_u32(info).value_or(0) : 0;
    // The structure sizes dbghelp accepts are its own and its predecessors';
    // anything smaller than the base layout is ERROR_INVALID_PARAMETER.
    const u32 minimum = Addr64 ? (Wide ? 1116u + 4u : 572u + 4u) : (Wide ? 1116u : 572u);
    if (info == 0 || cb < minimum) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    std::string path;
    for (const auto& [b, p] : detail::process_modules())
        if (b == *base) path = p;
    std::string file = path;
    if (const usize k = file.find_last_of("\\/"); k != std::string::npos) file = file.substr(k + 1);
    std::string module = file;
    if (const usize dot = module.rfind('.'); dot != std::string::npos && dot > 0) module.resize(dot);
    const u32 lfanew = m.read_u32(*base + 0x3C).value_or(0);
    const GuestAddr nt = *base + lfanew;
    const u32 size = image_size_of(m, *base);
    const u32 stamp = m.read_u32(nt + 8).value_or(0);
    const u32 checksum = m.read_u32(nt + 24 + 64).value_or(0);
    const u16 machine = m.read_u16(nt + 4).value_or(0);
    // Offsets: [base, size, stamp, checksum, numsyms, symtype, module, image, loaded]
    struct Layout {
        u32 base, size, module, image, loaded, pdb, machine;
        bool base64;
    };
    const Layout lay = Addr64 ? (Wide ? Layout{8, 16, 36, 100, 612, 1124, 3252, true}
                                      : Layout{8, 16, 36, 68, 324, 580, 1672, true})
                              : (Wide ? Layout{4, 8, 28, 92, 604, 0, 0, false} : Layout{4, 8, 28, 60, 316, 0, 0, false});
    std::vector<u8> zero(std::min<u32>(cb, 0x4000), 0);
    (void)m.memory().write_bytes(info + 4, zero.data(), zero.size() - 4);
    if (lay.base64) (void)m.write_u64(info + lay.base, *base);
    else (void)m.write_u32(info + lay.base, static_cast<u32>(*base));
    (void)m.write_u32(info + lay.size, size);
    (void)m.write_u32(info + lay.size + 4, stamp);
    (void)m.write_u32(info + lay.size + 8, checksum);
    (void)m.write_u32(info + lay.size + 12, 0);  // NumSyms
    (void)m.write_u32(info + lay.size + 16, 0);  // SymType: SymNone
    if (Wide) {
        write_wide(m, info + lay.module, widen(module), 32);
        write_wide(m, info + lay.image, widen(path), 256);
    } else {
        write_ansi(m, info + lay.module, module, 32);
        write_ansi(m, info + lay.image, path, 256);
    }
    if (lay.machine != 0 && cb >= lay.machine + 8) (void)m.write_u32(info + lay.machine, machine);
    detail::no_symbols("SymGetModuleInfo");
    m.set_return(1);
}

/// SymLoadModuleEx(W)(hProcess, hFile, ImageName, ModuleName, BaseOfDll,
/// DllSize, Data, Flags): no session ERROR_INVALID_HANDLE; a module of the
/// process at BaseOfDll joins the session and its base is returned; one
/// already there is 0 with ERROR_SUCCESS (Learn); with SLMFLAG_VIRTUAL a
/// virtual module is made at BaseOfDll; a named image that is not loaded
/// in the process would be read from disk, which needs a PE symbol reader
/// Vitreo lacks (measured for a file that does not exist: 0 with
/// ERROR_NO_MORE_FILES); nameless and not loaded is 0 with ERROR_SUCCESS.
template <bool Wide>
void sym_load_module_ex(Marshaler& m) {
    constexpr u32 SLMFLAG_VIRTUAL = 0x1;
    Args a(m);
    const u64 key = detail::key_for(a.ptr(), a.x64);
    const GuestAddr file = a.ptr(), image = a.ptr(), module = a.ptr();
    const u64 base = a.qword();
    (void)a.dword();
    (void)a.ptr();
    const u32 flags = a.dword();
    if (!detail::session_exists(key)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return_i64(0);
        return;
    }
    if ((flags & SLMFLAG_VIRTUAL) != 0 && base != 0) {
        const bool added = detail::session_load(key, base);
        set_last_error(0);
        m.set_return_i64(added ? base : 0);
        return;
    }
    const u64 actual = base ? detail::module_base_of(base) : 0;
    if (actual != 0 && actual == base) {
        const bool added = detail::session_load(key, base);
        set_last_error(0);
        m.set_return_i64(added ? base : 0);
        return;
    }
    const bool named = file != 0 || image != 0 || module != 0;
    if (named) {
        detail::no_symbols(Wide ? "SymLoadModuleExW" : "SymLoadModuleEx");
        set_last_error(kErrNoMoreFiles);
    } else {
        set_last_error(0);
    }
    m.set_return_i64(0);
}

// BOOL SymUnloadModule(HANDLE, DWORD) / SymUnloadModule64(HANDLE, DWORD64):
// no session ERROR_INVALID_HANDLE, a base the session does not hold
// ERROR_INVALID_PARAMETER (measured).
template <bool Base64>
void sym_unload_module(Marshaler& m) {
    Args a(m);
    const u64 key = detail::key_for(a.ptr(), a.x64);
    const u64 base = Base64 ? a.qword() : a.dword();
    if (!detail::session_exists(key)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (!detail::session_unload(key, base)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

// BOOL SymRefreshModuleList(HANDLE): the session takes every module the
// process has loaded. Measured: no session ERROR_INVALID_HANDLE; otherwise
// a nonzero return (the module count) and last error 0.
void dbghelp_SymRefreshModuleList(Marshaler& m) {
    const u64 key = detail::key_for(m.arg(0), m.cpu_is_64bit());
    if (!detail::session_exists(key)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    detail::session_invade(key);
    const usize count = detail::process_modules().size();
    set_last_error(0);
    m.set_return(count ? count : 1);
}

// DWORD SymGetModuleBase(HANDLE, DWORD) and PVOID SymFunctionTableAccess(
// HANDLE, DWORD): the 32-bit forms of the 64-bit functions (dbghelp.cpp).
void dbghelp_SymGetModuleBase(Marshaler& m) {
    const u64 key = detail::key_for(m.arg(0), m.cpu_is_64bit());
    const auto base = detail::module_base_in_session(key, m.arg32(1));
    if (base) set_last_error(0);
    m.set_return(static_cast<u32>(base.value_or(0)));
}

void dbghelp_SymFunctionTableAccess(Marshaler& m) {
    const bool x64 = m.cpu_is_64bit();
    const u64 key = detail::key_for(m.arg(0), x64);
    const u64 address = m.arg32(1);
    const auto base = detail::module_base_in_session(key, address);
    const u64 entry = base && *base != 0 && x64 ? detail::runtime_function_of(address) : 0;
    if (base) set_last_error(entry != 0 ? 0u : kErrInvalidAddress);
    m.set_return(entry);
}

// ------------------------------------------------------ callbacks / scope

/// SymRegisterCallback(64)(W64) / SymRegisterFunctionEntryCallback(64):
/// a NULL callback is ERROR_INVALID_PARAMETER (measured, before the session
/// check); otherwise the session keeps it. Vitreo's symbol handler loads no
/// symbols, so it raises no CBA_* events and asks for no function entries.
template <bool Ctx64>
void register_callback(Marshaler& m) {
    Args a(m);
    const u64 key = detail::key_for(a.ptr(), a.x64);
    const GuestAddr callback = a.ptr();
    (void)(Ctx64 ? a.qword() : a.ptr());
    if (callback == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (!detail::session_exists(key)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

// ------------------------------------------------------ symbol queries

enum class NoSessionRule { InvalidHandle };

/// The common shape of the symbol lookups (measured): no session is
/// ERROR_INVALID_HANDLE; a session (with or without modules, since Vitreo
/// has no symbols) is ERROR_MOD_NOT_FOUND.
void lookup_fails(Marshaler& m, u64 handle, const char* api) {
    const u64 key = detail::key_for(handle, m.cpu_is_64bit());
    if (!detail::session_exists(key)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (!detail::session_modules(key).empty()) detail::no_symbols(api);
    set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
    m.set_return(0);
}

template <const char* Api>
void symbol_lookup(Marshaler& m) {
    lookup_fails(m, m.arg(0), Api);
}

/// The enumerations (SymEnumSymbols(W), SymEnumTypes(W),
/// SymEnumerateSymbols, SymEnumLines): a NULL callback is TRUE with the last
/// error untouched with or without a session (dbghelp_gimp_probe); with a
/// callback, no session is ERROR_INVALID_HANDLE and an empty session
/// ERROR_MR_MID_NOT_FOUND (symbols), ERROR_INVALID_PARAMETER (types) or
/// ERROR_MOD_NOT_FOUND (lines) (dbgeng_dbghelp_probe case 211).
template <const char* Api, const char* Layout, u32 SessionError>
void enumerate_nothing(Marshaler& m) {
    detail::enumerate_rule(m, Layout, SessionError, true, Api);
}
constexpr char kLayoutEnumSymbols[] = "pqpcp";
constexpr char kLayoutEnumTypes[] = "pqcp";
constexpr char kLayoutEnumerateSymbols[] = "ppcp";
constexpr char kLayoutEnumLines[] = "pqppcp";

// BOOL SymEnumSourceFiles(HANDLE, ULONG64, PCSTR Mask, callback, PVOID):
// a NULL callback is ERROR_INVALID_PARAMETER (measured); otherwise no
// session ERROR_INVALID_HANDLE, else TRUE with no source files.
void dbghelp_SymEnumSourceFiles(Marshaler& m) {
    Args a(m);
    const u64 key = detail::key_for(a.ptr(), a.x64);
    (void)a.qword();
    (void)a.ptr();
    const GuestAddr callback = a.ptr();
    if (callback == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (!detail::session_exists(key)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

// BOOL SymSearch(W): no session ERROR_INVALID_HANDLE; a session TRUE with
// the last error 0 (measured): nothing matches.
void dbghelp_SymSearch(Marshaler& m) {
    const u64 key = detail::key_for(m.arg(0), m.cpu_is_64bit());
    if (!detail::session_exists(key)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (!detail::session_modules(key).empty()) detail::no_symbols("SymSearch");
    set_last_error(0);
    m.set_return(1);
}

// BOOL SymGetTypeFromName / SymSetContext: no session ERROR_INVALID_HANDLE;
// a session FALSE with the last error 0 (measured).
template <const char* Api>
void fails_quietly(Marshaler& m) {
    const u64 key = detail::key_for(m.arg(0), m.cpu_is_64bit());
    if (!detail::session_exists(key)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (!detail::session_modules(key).empty()) detail::no_symbols(Api);
    set_last_error(0);
    m.set_return(0);
}

// BOOL SymGetTypeInfo(...): FALSE with the last error
// HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER) with or without a session
// (measured): there is no type information.
void dbghelp_SymGetTypeInfo(Marshaler& m) {
    for (u32 i = 0; i < 6; ++i) (void)m.arg(i);
    set_last_error(0x80070057u);
    m.set_return(0);
}

// BOOL StackWalk(MachineType, ...): the 32-bit form of StackWalk64, which
// Vitreo does not walk: FALSE, loudly.
// Measured: an unknown machine type is FALSE with the last error untouched;
// a known one walks (Windows returns TRUE for the first frame).
void dbghelp_StackWalk(Marshaler& m) {
    const u32 machine = m.arg32(0);
    for (u32 i = 1; i < 9; ++i) (void)m.arg(i);
    if (machine == 0x014C || machine == 0x8664 || machine == 0x0200 || machine == 0xAA64)
        unimplemented_once("StackWalk", "stack walking (StackWalk64 is not implemented either)");
    m.set_return(0);
}

constexpr char kSymFromName[] = "SymFromName";
constexpr char kSymGetSymFromName[] = "SymGetSymFromName";
constexpr char kSymGetSymFromName64[] = "SymGetSymFromName64";
constexpr char kSymGetSymNext[] = "SymGetSymNext";
constexpr char kSymGetSymPrev[] = "SymGetSymPrev";
constexpr char kSymGetSymNext64[] = "SymGetSymNext64";
constexpr char kSymGetSymPrev64[] = "SymGetSymPrev64";
constexpr char kSymGetLineFromAddr[] = "SymGetLineFromAddr";
constexpr char kSymGetLineNext[] = "SymGetLineNext";
constexpr char kSymGetLinePrev[] = "SymGetLinePrev";
constexpr char kSymGetLineNext64[] = "SymGetLineNext64";
constexpr char kSymGetLinePrev64[] = "SymGetLinePrev64";
constexpr char kSymAddSymbol[] = "SymAddSymbol";
constexpr char kSymSetScopeFromAddr[] = "SymSetScopeFromAddr";
constexpr char kSymGetSourceFileToken[] = "SymGetSourceFileToken";
constexpr char kSymEnumSymbols[] = "SymEnumSymbols";
constexpr char kSymEnumTypes[] = "SymEnumTypes";
constexpr char kSymEnumerateSymbols[] = "SymEnumerateSymbols";
constexpr char kSymEnumLines[] = "SymEnumLines";
constexpr char kSymGetTypeFromName[] = "SymGetTypeFromName";
constexpr char kSymSetContext[] = "SymSetContext";

// Stack bytes: the SDK DbgHelp.h prototypes, 4 per DWORD/pointer, 8 per
// DWORD64 / ULONG64 on x86.
constexpr ExportRow<void> kExtExports[] = {
    row<void, dbghelp_ImagehlpApiVersion>("ImagehlpApiVersion", 0, 0),
    row<void, dbghelp_ImagehlpApiVersionEx>("ImagehlpApiVersionEx", 0, 4),
    row<void, dbghelp_ExtensionApiVersion>("ExtensionApiVersion", 0, 0),
    row<void, dbghelp_WinDbgExtensionDllInit>("WinDbgExtensionDllInit", 0, 12),
    row<void, dbghelp_SymSetParentWindow>("SymSetParentWindow", 0, 4),
    row<void, dbghelp_SymMatchString>("SymMatchString", 0, 12),
    row<void, dbghelp_SymMatchString>("SymMatchStringA", 0, 12),
    row<void, sym_match_file_name<false>>("SymMatchFileName", 0, 16),
    row<void, sym_match_file_name<true>>("SymMatchFileNameW", 0, 16),
    row<void, sym_undname<false>>("SymUnDName", 0, 12),
    row<void, sym_undname<true>>("SymUnDName64", 0, 12),
    row<void, dbghelp_ImageRvaToSection>("ImageRvaToSection", 0, 12),
    row<void, dbghelp_ImageRvaToVa>("ImageRvaToVa", 0, 16),
    row<void, dbghelp_ImageDirectoryEntryToDataEx>("ImageDirectoryEntryToDataEx", 0, 20),
    row<void, dbghelp_GetTimestampForLoadedLibrary>("GetTimestampForLoadedLibrary", 0, 4),
    row<void, dbghelp_MakeSureDirectoryPathExists>("MakeSureDirectoryPathExists", 0, 4),
    row<void, search_tree<false, false>>("SearchTreeForFile", 0, 12),
    row<void, search_tree<true, false>>("SearchTreeForFileW", 0, 12),
    row<void, search_tree<false, true>>("EnumDirTree", 0, 24),
    row<void, search_tree<true, true>>("EnumDirTreeW", 0, 24),
    row<void, find_executable<false, false>>("FindExecutableImage", 0, 12),
    row<void, find_executable<false, true>>("FindExecutableImageEx", 0, 20),
    row<void, find_executable<true, true>>("FindExecutableImageExW", 0, 20),
    row<void, find_debug_info<false>>("FindDebugInfoFile", 0, 12),
    row<void, find_debug_info<true>>("FindDebugInfoFileEx", 0, 20),
    row<void, sym_find_file_in_path<false>>("SymFindFileInPath", 0, 40),
    row<void, sym_find_file_in_path<true>>("SymFindFileInPathW", 0, 40),
    row<void, enumerate_loaded_modules<false, false>>("EnumerateLoadedModules", 0, 12),
    row<void, enumerate_loaded_modules<true, true>>("EnumerateLoadedModulesW64", 0, 12),
    row<void, sym_get_module_info<false, false>>("SymGetModuleInfo", 0, 12),
    row<void, sym_get_module_info<true, false>>("SymGetModuleInfoW", 0, 12),
    row<void, sym_get_module_info<true, true>>("SymGetModuleInfoW64", 0, 16),
    row<void, sym_load_module_ex<false>>("SymLoadModuleEx", 0, 36),
    row<void, sym_load_module_ex<true>>("SymLoadModuleExW", 0, 36),
    row<void, sym_unload_module<false>>("SymUnloadModule", 0, 8),
    row<void, sym_unload_module<true>>("SymUnloadModule64", 0, 12),
    row<void, dbghelp_SymRefreshModuleList>("SymRefreshModuleList", 0, 4),
    row<void, dbghelp_SymGetModuleBase>("SymGetModuleBase", 0, 8),
    row<void, dbghelp_SymFunctionTableAccess>("SymFunctionTableAccess", 0, 8),
    row<void, register_callback<false>>("SymRegisterCallback", 0, 12),
    row<void, register_callback<true>>("SymRegisterCallback64", 0, 16),
    row<void, register_callback<true>>("SymRegisterCallbackW64", 0, 16),
    row<void, register_callback<false>>("SymRegisterFunctionEntryCallback", 0, 12),
    row<void, register_callback<true>>("SymRegisterFunctionEntryCallback64", 0, 16),
    row<void, symbol_lookup<kSymFromName>>("SymFromName", 0, 12),
    row<void, symbol_lookup<kSymGetSymFromName>>("SymGetSymFromName", 0, 12),
    row<void, symbol_lookup<kSymGetSymFromName64>>("SymGetSymFromName64", 0, 12),
    row<void, symbol_lookup<kSymGetSymNext>>("SymGetSymNext", 0, 8),
    row<void, symbol_lookup<kSymGetSymPrev>>("SymGetSymPrev", 0, 8),
    row<void, symbol_lookup<kSymGetSymNext64>>("SymGetSymNext64", 0, 8),
    row<void, symbol_lookup<kSymGetSymPrev64>>("SymGetSymPrev64", 0, 8),
    row<void, symbol_lookup<kSymGetLineFromAddr>>("SymGetLineFromAddr", 0, 16),
    row<void, symbol_lookup<kSymGetLineNext>>("SymGetLineNext", 0, 8),
    row<void, symbol_lookup<kSymGetLinePrev>>("SymGetLinePrev", 0, 8),
    row<void, symbol_lookup<kSymGetLineNext64>>("SymGetLineNext64", 0, 8),
    row<void, symbol_lookup<kSymGetLinePrev64>>("SymGetLinePrev64", 0, 8),
    row<void, symbol_lookup<kSymAddSymbol>>("SymAddSymbol", 0, 32),
    row<void, symbol_lookup<kSymAddSymbol>>("SymAddSymbolW", 0, 32),
    row<void, symbol_lookup<kSymSetScopeFromAddr>>("SymSetScopeFromAddr", 0, 12),
    row<void, symbol_lookup<kSymGetSourceFileToken>>("SymGetSourceFileToken", 0, 24),
    row<void, symbol_lookup<kSymGetSourceFileToken>>("SymGetSourceFileTokenW", 0, 24),
    row<void, enumerate_nothing<kSymEnumSymbols, kLayoutEnumSymbols, 0x13E>>("SymEnumSymbols", 0, 24),
    row<void, enumerate_nothing<kSymEnumSymbols, kLayoutEnumSymbols, 0x13E>>("SymEnumSymbolsW", 0, 24),
    row<void, enumerate_nothing<kSymEnumTypes, kLayoutEnumTypes, 0x57>>("SymEnumTypes", 0, 20),
    row<void, enumerate_nothing<kSymEnumTypes, kLayoutEnumTypes, 0x57>>("SymEnumTypesW", 0, 20),
    row<void, enumerate_nothing<kSymEnumerateSymbols, kLayoutEnumerateSymbols, 0x13E>>("SymEnumerateSymbols", 0, 16),
    row<void, enumerate_nothing<kSymEnumLines, kLayoutEnumLines, 0x7E>>("SymEnumLines", 0, 28),
    row<void, dbghelp_SymEnumSourceFiles>("SymEnumSourceFiles", 0, 24),
    row<void, dbghelp_SymSearch>("SymSearch", 0, 44),
    row<void, dbghelp_SymSearch>("SymSearchW", 0, 44),
    row<void, fails_quietly<kSymGetTypeFromName>>("SymGetTypeFromName", 0, 20),
    row<void, fails_quietly<kSymSetContext>>("SymSetContext", 0, 12),
    row<void, dbghelp_SymGetTypeInfo>("SymGetTypeInfo", 0, 24),
    row<void, dbghelp_StackWalk>("StackWalk", 0, 36),
};

} // namespace

void set_dbghelp_export_lookup(std::function<GuestAddr(const char* dll, const char* name)> lookup) {
    std::lock_guard lock(lookup_mutex());
    export_lookup() = std::move(lookup);
}

bool detail::match_string(std::u16string_view text, std::u16string_view expression,
                          bool case_sensitive) {
    return glob(text, expression, case_sensitive);
}

void add_dbghelp_ext_exports(DllExports& exports) { append_rows(exports, kExtExports); }

} // namespace vitreo::winapi::dbghelp
