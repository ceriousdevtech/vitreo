// SPDX-License-Identifier: LGPL-2.1-only

/// @file dbghelp.cpp
/// @brief dbghelp.dll exports (symbols, stack walking, minidumps).
///
/// Moved out of the CLI's DLL registry: dbghelp is a Windows DLL like any
/// other, so it belongs beside the modules it is contract-equivalent to, where
/// its failure codes can be covered by a focused test.

#include "winapi/system/dbghelp/dbghelp.hpp"
#include "winapi/system/dbghelp/dbghelp_internal.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/dbghelp/msvc_demangle.hpp"
#include "winapi/system/dbghelp/dbghelp_file_index.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <mutex>
#include <string>

namespace vitreo::winapi::inline dbghelp {

namespace {

// ---------------------------------------------------------------------------
// Symbol handler state: SymInitialize opens a session per process handle and
// records its search path; SymCleanup ends it (tools/oracle_probe/
// dbghelp_searchpath_probe.expected).
// ---------------------------------------------------------------------------
struct SymbolSessions {
    std::mutex mutex;
    std::map<u64, std::u16string> search_path; ///< keyed by process handle
    std::map<u64, bool> invaded;               ///< SymInitialize fInvadeProcess
    std::map<u64, std::set<u64>> loaded;       ///< SymLoadModule bases
    std::function<std::optional<std::string>(std::string_view)> env;
    DbghelpModuleLookup modules;
    std::function<u64(u64, const u64*, usize, bool)> guest_call;
    /// SymSetOptions/SymGetOptions: process-global, not per session (Learn);
    /// measured initial value SYMOPT_UNDNAME (2).
    u32 options{2};
};

SymbolSessions& sym_sessions() {
    static auto* sessions = new SymbolSessions();
    return *sessions;
}

u64 process_key(u64 handle, bool is64) {
    // GetCurrentProcess() is -1 at the guest's pointer width.
    return is64 ? handle : (handle & 0xFFFFFFFFull);
}

/// Default path when the caller passes none: "." plus _NT_SYMBOL_PATH when
/// it is set (probe get_default / get_env).
std::u16string default_search_path() {
    std::u16string path = u".";
    auto& s = sym_sessions();
    if (s.env) {
        if (auto v = s.env("_NT_SYMBOL_PATH"); v && !v->empty()) {
            path += u';';
            for (unsigned char c : *v) path.push_back(static_cast<char16_t>(c));
        }
    }
    return path;
}

std::u16string read_guest_text(Marshaler& m, GuestAddr p, bool wide) {
    if (wide) return guest_text::read_u16z(m.memory(), p, 32768, guest_text::OnFault::Truncate, guest_text::OnCap::Truncate).value_or(u"");
    std::u16string out;
    for (GuestAddr a = p; p != 0 && out.size() < 32768; ++a) {
        const u16 ch = m.read_u8(a).value_or(0);
        if (ch == 0) break;
        out.push_back(static_cast<char16_t>(ch));
    }
    return out;
}

void sym_initialize(Marshaler& m, bool wide) {
    const u64 key = process_key(m.arg(0), m.cpu_is_64bit());
    const GuestAddr user_path = m.arg_ptr(1);
    std::u16string path = user_path != 0 ? read_guest_text(m, user_path, wide)
                                         : default_search_path();
    const bool invade = m.arg32(2) != 0;
    std::lock_guard lock(sym_sessions().mutex);
    auto& s = sym_sessions();
    // Measured (tools/oracle_probe/s7_dbghelp_probe.expected): a second
    // SymInitialize for the same process succeeds but leaves
    // ERROR_INVALID_HANDLE; fInvadeProcess leaves ERROR_SUCCESS; a
    // non-invading default-path init leaves ERROR_ENVVAR_NOT_FOUND from the
    // missing _NT_SYMBOL_PATH lookup.
    const bool again = s.search_path.contains(key);
    s.search_path[key] = std::move(path);
    // fInvadeProcess: "enumerates the loaded modules for the process" into
    // the handler, so address lookups cover them.
    s.invaded[key] = invade;
    s.loaded[key].clear();
    if (again) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
    } else if (invade) {
        set_last_error(error_codes::ERROR_SUCCESS);
    } else if (user_path == 0 && !(s.env && s.env("_NT_SYMBOL_PATH"))) {
        set_last_error(error_codes::ERROR_ENVVAR_NOT_FOUND);
    }
    m.set_return(1);
}

void sym_set_search_path(Marshaler& m, bool wide) {
    const u64 key = process_key(m.arg(0), m.cpu_is_64bit());
    const GuestAddr p = m.arg_ptr(1);
    std::u16string path = p != 0 ? read_guest_text(m, p, wide) : default_search_path();
    std::lock_guard lock(sym_sessions().mutex);
    auto it = sym_sessions().search_path.find(key);
    if (it == sym_sessions().search_path.end()) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    it->second = std::move(path);
    m.set_return(1);
}

void sym_get_search_path(Marshaler& m, bool wide) {
    const u64 key = process_key(m.arg(0), m.cpu_is_64bit());
    const GuestAddr buf = m.arg_ptr(1);
    const u32 size = m.arg32(2);
    std::u16string path;
    {
        std::lock_guard lock(sym_sessions().mutex);
        auto it = sym_sessions().search_path.find(key);
        if (it == sym_sessions().search_path.end()) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        path = it->second;
    }
    // A buffer that cannot hold the path receives an empty string and the
    // call still succeeds (probe get_short5).
    if (buf != 0 && size != 0) {
        if (path.size() + 1 > size) {
            if (wide) (void)m.write_u16(buf, 0); else (void)m.write_u8(buf, 0);
        } else {
            for (usize i = 0; i < path.size(); ++i) {
                if (wide) (void)m.write_u16(buf + i * 2, path[i]);
                else (void)m.write_u8(buf + i, static_cast<u8>(path[i]));
            }
            if (wide) (void)m.write_u16(buf + path.size() * 2, 0);
            else (void)m.write_u8(buf + path.size(), 0);
        }
    }
    set_last_error(error_codes::ERROR_SUCCESS); // probe: gle=0 on success
    m.set_return(1);
}

// BOOL MiniDumpWriteDump(HANDLE hProcess, DWORD ProcessId, HANDLE hFile,
//   MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
//   PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION)
// x86 stdcall: 4 + 4 + 4 + 4 + 4 + 4 + 4 = 28.
//
// Vitreo writes no minidump. FALSE is the correct answer, and the caller
// has normally created the destination file already -- which is why a
// crash directory fills up with zero-byte .dmp files. What was missing is
// the error code: Learn says to call GetLastError on failure, and a
// reporter that reads zero there cannot tell a failed dump from a written
// one. ERROR_CALL_NOT_IMPLEMENTED is what Windows reports for an export
// that exists but is not implemented on this platform.
//
// Emitting a synthetic MINIDUMP_HEADER instead would be worse than
// failing: every consumer treats a well-formed dump as a genuine crash
// record, so a header with no thread, module, or memory streams would
// turn a visible gap into silently corrupt crash reports.
void dbghelp_MiniDumpWriteDump(Marshaler& m) {
    // Learn: on failure "the last error will be an HRESULT value".
    // A bad hFile is HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE)
    // (measured, s7_dbghelp_probe); otherwise the dump cannot be
    // produced: HRESULT_FROM_WIN32(ERROR_CALL_NOT_IMPLEMENTED).
    const u64 file = m.arg(2);
    std::function<bool(u64)> is_open;
    {
        std::lock_guard lock(sym_sessions().mutex);
        is_open = sym_sessions().modules.is_open_handle;
    }
    if (is_open && !is_open(m.cpu_is_64bit() ? file : (file & 0xFFFFFFFFull))) {
        set_last_error(0x80070006u);
        m.set_return(0);
        return;
    }
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED dbghelp!MiniDumpWriteDump: "
                             "minidump streams\n");
    });
    set_last_error(0x80070078u);
    m.set_return(0);
}

// BOOL MiniDumpReadDumpStream(PVOID BaseOfDump, ULONG StreamNumber,
//   PMINIDUMP_DIRECTORY* Dir, PVOID* StreamPointer, ULONG* StreamSize)
// x86 stdcall: 4 + 4 + 4 + 4 + 4 = 20.
//
// This one reads a dump the CALLER mapped, so it does not depend on
// Vitreo having written anything -- but Vitreo parses no minidump format,
// so it fails. Learn: FALSE on failure with GetLastError set. The out
// parameters are cleared first, because a caller that ignores the return
// value would otherwise dereference whatever the stack held.
void dbghelp_MiniDumpReadDumpStream(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg(1);
    for (u32 i = 2; i < 5; ++i) {
        const GuestAddr out = m.arg_ptr(i);
        if (out != 0) (void)m.write_ptr(out, 0);
    }
    set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    m.set_return(0);
}

constexpr ExportRow<void> kMinidumpExports[] = {
    row<void, dbghelp_MiniDumpWriteDump>("MiniDumpWriteDump", 0, 28),
    row<void, dbghelp_MiniDumpReadDumpStream>("MiniDumpReadDumpStream", 0, 20),
};

/// The minidump pair, shared by dbghelp.dll and dbgcore.dll.
///
/// Since Windows 8.1 these two live in **dbgcore.dll**, and dbghelp.dll
/// exports them as forwarders to it (confirmed by reading the export table of
/// a real C:\Windows\System32\dbgcore.dll: exactly two named exports,
/// MiniDumpWriteDump and MiniDumpReadDumpStream, and nothing else). A guest
/// may therefore reach either name through either DLL, so one definition feeds
/// both tables and they cannot drift apart.
void add_minidump_exports(DllExports& db) {
    append_rows(db, kMinidumpExports);
}

}  // namespace

DllExports create_dbgcore_thunks() {
    // dbgcore.dll is exactly these two exports and nothing else -- measured
    // from the real DLL, not assumed. UE loads it on its exit/crash-report
    // path right after dbghelp, and a LoadLibrary that returns NULL there
    // makes the reporter abandon setup.
    DllExports db;
    add_minidump_exports(db);
    return db;
}

void set_dbghelp_guest_call(std::function<u64(u64, const u64*, usize, bool)> call) {
    std::lock_guard lock(sym_sessions().mutex);
    sym_sessions().guest_call = std::move(call);
}

void set_dbghelp_module_lookup(DbghelpModuleLookup lookup) {
    std::lock_guard lock(sym_sessions().mutex);
    sym_sessions().modules = std::move(lookup);
}

namespace {
/// Base of the module holding @p address when that module is known to the
/// session for @p key (invaded process or SymLoadModule); 0 otherwise, with
/// the last error set as Windows' symbol handler does.
/// The base of the session's module containing @p address; nullopt when
/// there is no session (ERROR_INVALID_HANDLE, set here), 0 when no module the
/// session knows covers it (the caller picks the error: measured 0 /
/// ERROR_SUCCESS for SymGetModuleBase64, ERROR_MOD_NOT_FOUND for symbol
/// lookups, ERROR_INVALID_ADDRESS for SymFunctionTableAccess64).
std::optional<u64> session_module_base(u64 key, u64 address) {
    auto& s = sym_sessions();
    std::lock_guard lock(s.mutex);
    if (!s.search_path.contains(key)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return std::nullopt;
    }
    const u64 base = s.modules.module_base ? s.modules.module_base(address) : 0;
    const bool known = base != 0 && (s.invaded[key] || s.loaded[key].contains(base));
    return known ? base : 0;
}

void report_no_symbols(const char* api) {
    static std::mutex once_mutex;
    static std::set<std::string> reported;
    std::lock_guard lock(once_mutex);
    if (reported.insert(api).second) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED dbghelp!%s: symbol lookup "
                             "(no PDB or export-table symbols)\n", api);
    }
}

/// SymLoadModule(64): register a module the process has loaded at
/// @p base. Windows returns the base, or 0 with ERROR_SUCCESS when the module
/// is already loaded (Learn SymLoadModule64).
u64 sym_load_module(u64 key, u64 base, bool named) {
    auto& s = sym_sessions();
    std::lock_guard lock(s.mutex);
    if (!s.search_path.contains(key)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return 0;
    }
    const u64 actual = s.modules.module_base ? s.modules.module_base(base) : 0;
    // Measured: a module the session already covers, or a base with no
    // image file/name to load symbols from, is 0 with ERROR_SUCCESS.
    if (s.invaded[key] || !named || (actual == base && s.loaded[key].contains(base))) {
        set_last_error(error_codes::ERROR_SUCCESS);
        return 0;
    }
    if (base == 0 || actual != base) {
        // Loading an image file that is not mapped in the process would need
        // a PE reader for the symbol handler; not built.
        report_no_symbols("SymLoadModule64");
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
        return 0;
    }
    s.loaded[key].insert(base);
    return base;
}
} // namespace

namespace {
std::mutex& file_opener_mutex() {
    static std::mutex m;
    return m;
}
std::function<DbghelpFile(std::string_view)>& file_opener() {
    static std::function<DbghelpFile(std::string_view)> f;
    return f;
}

/// BOOL SymSrvGetFileIndexInfo(W)(PCSTR/PCWSTR File, PSYMSRV_INDEX_INFO(W)
/// Info, DWORD Flags) -- dbghelp_file_index.hpp has the contract.
void sym_srv_get_file_index_info(Marshaler& m, bool wide) {
    const GuestAddr file_ptr = m.arg_ptr(0);
    const GuestAddr info_ptr = m.arg_ptr(1);
    const u32 expected = wide ? dbghelp::kIndexInfoWSize : dbghelp::kIndexInfoASize;
    if (info_ptr == 0 || m.read_u32(info_ptr).value_or(0) != expected) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    std::string path;
    if (file_ptr != 0) {
        path = wide ? m.read_wide_string(file_ptr, 32768).value_or("")
                    : m.read_ansi_string(file_ptr, 32768).value_or("");
    }
    DbghelpFile file;
    {
        std::function<DbghelpFile(std::string_view)> opener;
        {
            std::lock_guard lock(file_opener_mutex());
            opener = file_opener();
        }
        file = opener ? opener(path) : DbghelpFile{error_codes::ERROR_FILE_NOT_FOUND, 0, {}};
    }
    if (file.error != 0 || !file.read) {
        set_last_error(file.error != 0 ? file.error : error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(0);
        return;
    }
    dbghelp::FileIndexInfo info;
    const bool ok = dbghelp::read_file_index(file.read, file.size, info);
    const std::vector<u8> bytes =
        dbghelp::encode_index_info(info, dbghelp::file_name_part(path), wide);
    if (m.memory().write_bytes(info_ptr, reinterpret_cast<const Byte*>(bytes.data()),
                               bytes.size()).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    set_last_error(ok ? error_codes::ERROR_SUCCESS : error_codes::ERROR_BAD_EXE_FORMAT);
    m.set_return(ok ? 1u : 0u);
}
}  // namespace

void set_dbghelp_file_opener(std::function<DbghelpFile(std::string_view path)> opener) {
    std::lock_guard lock(file_opener_mutex());
    file_opener() = std::move(opener);
}

void set_dbghelp_environment_lookup(
    std::function<std::optional<std::string>(std::string_view)> lookup) {
    std::lock_guard lock(sym_sessions().mutex);
    sym_sessions().env = std::move(lookup);
}

namespace {
void dbghelp_SymInitialize(Marshaler& m) { sym_initialize(m, false); }

void dbghelp_SymInitializeW(Marshaler& m) { sym_initialize(m, true); }

void dbghelp_SymCleanup(Marshaler& m) {
    const u64 key = process_key(m.arg(0), m.cpu_is_64bit());
    std::lock_guard lock(sym_sessions().mutex);
    sym_sessions().invaded.erase(key);
    sym_sessions().loaded.erase(key);
    if (sym_sessions().search_path.erase(key) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    set_last_error(error_codes::ERROR_SUCCESS);  // measured
    m.set_return(1);
}

// SymSetOptions returns the options now in effect, and SymGetOptions
// reports them (Learn); SYMOPT_SECURE, once set, cannot be cleared.
void dbghelp_SymSetOptions(Marshaler& m) {
    constexpr u32 SYMOPT_SECURE = 0x00040000u;
    std::lock_guard lock(sym_sessions().mutex);
    u32& options = sym_sessions().options;
    options = m.arg32(0) | (options & SYMOPT_SECURE);
    m.set_return(options);
}

void dbghelp_SymGetOptions(Marshaler& m) {
    std::lock_guard lock(sym_sessions().mutex);
    m.set_return(sym_sessions().options);
}

void dbghelp_SymSetSearchPath(Marshaler& m) { sym_set_search_path(m, false); }

void dbghelp_SymSetSearchPathW(Marshaler& m) { sym_set_search_path(m, true); }

void dbghelp_SymGetSearchPath(Marshaler& m) { sym_get_search_path(m, false); }

void dbghelp_SymGetSearchPathW(Marshaler& m) { sym_get_search_path(m, true); }

// BOOL SymFromAddr(HANDLE, DWORD64 Address, PDWORD64, PSYMBOL_INFO):
// x86 stdcall 4 + 8 + 4 + 4 = 20. No symbol source is built; the module
// check still answers ERROR_MOD_NOT_FOUND / ERROR_INVALID_HANDLE exactly.
void dbghelp_SymFromAddr(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const u64 key = process_key(m.arg(0), is64);
    const u64 address = is64 ? m.arg(1) : (m.arg32(1) | (u64{m.arg32(2)} << 32));
    const auto base = session_module_base(key, address);
    if (base) {
        if (*base != 0) report_no_symbols("SymFromAddr");
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
    }
    m.set_return(0);
}

// Line lookup without a PDB reports ERROR_INVALID_ADDRESS (487) on
// Windows -- "the address is not in any line table" -- rather than a
// module error.
// BOOL SymGetLineFromAddr64(HANDLE, DWORD64, PDWORD, PIMAGEHLP_LINE64):
// x86 stdcall 4 + 8 + 4 + 4 = 20.
void dbghelp_SymGetLineFromAddr64(Marshaler& m) {
    const u64 key = process_key(m.arg(0), m.cpu_is_64bit());
    bool session = false;
    {
        std::lock_guard lock(sym_sessions().mutex);
        session = sym_sessions().search_path.contains(key);
    }
    // Measured: no session is ERROR_INVALID_HANDLE.
    set_last_error(session ? 487u /* ERROR_INVALID_ADDRESS */
                           : error_codes::ERROR_INVALID_HANDLE);
    m.set_return(0);
}

// PVOID SymFunctionTableAccess64(HANDLE, DWORD64 AddrBase): x86 12.
// x64: the IMAGE_RUNTIME_FUNCTION_ENTRY from the module's exception
// directory; x86 FPO data comes only from a PDB, so NULL there.
void dbghelp_SymFunctionTableAccess64(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const u64 key = process_key(m.arg(0), is64);
    const u64 address = is64 ? m.arg(1) : (m.arg32(1) | (u64{m.arg32(2)} << 32));
    const auto base = session_module_base(key, address);
    u64 entry = 0;
    if (base && *base != 0 && is64) {
        std::lock_guard lock(sym_sessions().mutex);
        auto& lookup = sym_sessions().modules.runtime_function;
        entry = lookup ? lookup(address) : 0;
    }
    // Measured: found -> ERROR_SUCCESS; no entry (always on x86,
    // which has FPO data only in PDBs) -> ERROR_INVALID_ADDRESS.
    if (base) set_last_error(entry != 0 ? error_codes::ERROR_SUCCESS : 487u);
    m.set_return(entry);
}

// DWORD64 SymGetModuleBase64(HANDLE, DWORD64): x86 12, EDX:EAX return.
void dbghelp_SymGetModuleBase64(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const u64 key = process_key(m.arg(0), is64);
    const u64 address = is64 ? m.arg(1) : (m.arg32(1) | (u64{m.arg32(2)} << 32));
    const auto base = session_module_base(key, address);
    // Measured: found or not, a live session leaves ERROR_SUCCESS.
    if (base) set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return_i64(base.value_or(0));
}

// BOOL SymGetModuleInfo64(HANDLE, DWORD64, PIMAGEHLP_MODULE64)
// No symbol database → FALSE (same as SymFromAddr).
void dbghelp_SymGetModuleInfo64(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2); (void)m.arg(3);
    m.set_return(0);
}

// BOOL SymEnumerateSymbols64(HANDLE, ULONG64 BaseOfDll,
//                            PSYM_ENUMSYMBOLS_CALLBACK64, PVOID)
// x86 stdcall: 4 + 8 + 4 + 4 = 20. Vitreo ships no symbol database, so
// there is nothing to enumerate and Windows' answer is FALSE with
// ERROR_MOD_NOT_FOUND -- but the export must EXIST. Callers resolve
// dbghelp entry points one by one and abandon crash-handler setup the
// moment one comes back NULL, which leaves the debug mutex
// uninitialised and fails startup before anything is drawn.
void dbghelp_SymEnumerateSymbols64(Marshaler& m) {
    for (u32 i = 0; i < 5; ++i) (void)m.arg(i);
    set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
    m.set_return(0);
}

void dbghelp_StackWalk64(Marshaler& m) { for (u32 i = 0; i < 9; ++i) (void)m.arg(i); m.set_return(0); }

// SymLoadModule64(HANDLE, HANDLE, PCSTR, PCSTR, DWORD64, DWORD)
// x86 stdcall: 4+4+4+4+8+4 = 28. No symbols → return 0 (failure).
void dbghelp_SymLoadModule64(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const u64 key = process_key(m.arg(0), is64);
    // x86: BaseOfDll (DWORD64) occupies stack slots 4-5.
    const u64 base = is64 ? m.arg(4) : (m.arg32(4) | (u64{m.arg32(5)} << 32));
    const bool named = m.arg_ptr(1) != 0 || m.arg_ptr(2) != 0 || m.arg_ptr(3) != 0;
    m.set_return_i64(sym_load_module(key, base, named));
}

// DWORD SymLoadModule(HANDLE, HANDLE, PCSTR, PCSTR, DWORD BaseOfDll,
// DWORD SizeOfDll): the 32-bit form, x86 stdcall 24.
void dbghelp_SymLoadModule(Marshaler& m) {
    const u64 key = process_key(m.arg(0), m.cpu_is_64bit());
    const bool named = m.arg_ptr(1) != 0 || m.arg_ptr(2) != 0 || m.arg_ptr(3) != 0;
    m.set_return(static_cast<u32>(sym_load_module(key, m.arg32(4), named)));
}

// BOOL SymGetSymFromAddr(HANDLE, DWORD, PDWORD, PIMAGEHLP_SYMBOL): the
// 32-bit form of SymGetSymFromAddr64, x86 stdcall 16.
void dbghelp_SymGetSymFromAddr(Marshaler& m) {
    const u64 key = process_key(m.arg(0), m.cpu_is_64bit());
    const auto base = session_module_base(key, m.arg32(1));
    if (base) {
        if (*base != 0) report_no_symbols("SymGetSymFromAddr");
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
    }
    m.set_return(0);
}

// SymGetSymFromAddr64(HANDLE, DWORD64, PDWORD64, PIMAGEHLP_SYMBOL64)
// x86 stdcall: 4+8+4+4 = 20.
// Vitreo ships no symbol database, so this legitimately fails -- but
// the error code matters: Windows reports ERROR_MOD_NOT_FOUND (126)
// when no module owns the address, and callers print that distinctly
// from a genuine lookup failure.
void dbghelp_SymGetSymFromAddr64(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const u64 key = process_key(m.arg(0), is64);
    const u64 address = is64 ? m.arg(1) : (m.arg32(1) | (u64{m.arg32(2)} << 32));
    const auto base = session_module_base(key, address);
    if (base) {
        if (*base != 0) report_no_symbols("SymGetSymFromAddr64");
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
    }
    m.set_return(0);
}

void dbghelp_SymSrvGetFileIndexInfo(Marshaler& m) { sym_srv_get_file_index_info(m, false); }

void dbghelp_SymSrvGetFileIndexInfoW(Marshaler& m) { sym_srv_get_file_index_info(m, true); }

// DWORD UnDecorateSymbolName(PCSTR DecoratedName, PSTR out,
//                            DWORD cch, DWORD flags) -- stdcall=16.
//
// Returns the character count written, EXCLUDING the terminator; 0
// means failure. This was a stub returning 0 for everything, which
// blanks out every frame of a guest-generated stack trace.
//
// dbgeng_dbghelp_probe (case 209): a NULL name or output, or a buffer of
// fewer than 3 characters, is 0 with ERROR_INVALID_PARAMETER; otherwise at
// most cch - 2 characters are written (cch 4 gives "in" of "int ..."), and a
// name that is not decorated is copied as it is.
void dbghelp_UnDecorateSymbolName(Marshaler& m) {
    const GuestAddr in = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    const u32 cch = static_cast<u32>(m.arg(2));
    const u32 flags = static_cast<u32>(m.arg(3));
    if (in == 0 || out == 0 || cch < 3) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    auto src = m.read_ansi_string(in, 4096);
    if (src.is_err()) { m.set_return(0); return; }
    std::string text = msvc_undecorate(src.value(), flags);
    if (text.empty()) text = src.value();
    const u32 n = std::min<u32>(static_cast<u32>(text.size()), cch - 2);
    (void)m.memory().write_bytes(
        out, reinterpret_cast<const Byte*>(text.data()), n);
    (void)m.write_u8(out + n, 0);
    m.set_return(n);
}

/// SymEnumerateModules(64/W64)(HANDLE hProcess, callback, PVOID UserContext)
/// (Learn): calls EnumModulesCallback(ModuleName, BaseOfDll, UserContext)
/// for every module the session holds -- all of the process's modules after
/// SymInitialize(fInvadeProcess), else the ones SymLoadModule added -- until
/// the callback returns FALSE. ModuleName is the module's base file name
/// without its extension (Learn SymLoadModule64: a NULL ModuleName "creates
/// a name using the base name of the symbol file"). @p base64 selects the
/// DWORD64 BaseOfDll (two stack slots on x86); SymEnumerateModules passes a
/// ULONG.
void sym_enumerate_modules(Marshaler& m, bool wide, bool base64) {
    const bool is64 = m.cpu_is_64bit();
    const u64 key = process_key(m.arg(0), is64);
    const GuestAddr callback = m.arg_ptr(1);
    const u64 context = is64 ? m.arg(2) : m.arg32(2);
    std::vector<std::pair<u64, std::string>> modules;
    std::function<u64(u64, const u64*, usize, bool)> call;
    {
        auto& s = sym_sessions();
        std::lock_guard lock(s.mutex);
        if (!s.search_path.contains(key)) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        if (s.modules.loaded_modules) {
            const bool invaded = s.invaded[key];
            const auto& loaded = s.loaded[key];
            for (auto& [base, path] : s.modules.loaded_modules())
                if (invaded || loaded.contains(base)) modules.emplace_back(base, std::move(path));
        }
        call = s.guest_call;
    }
    if (callback == 0) {
        // Not stated by Learn; pending an oracle measurement.
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (modules.empty()) {
        m.set_return(1);
        return;
    }
    if (!call) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED dbghelp!SymEnumerateModules: no guest callback path\n");
        });
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0);
        return;
    }
    constexpr usize kNameBytes = 0x400;
    const GuestAddr name = m.memory().map_first_fit(0x10700000, kNameBytes, MemoryProtection::ReadWrite);
    if (name == 0) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        m.set_return(0);
        return;
    }
    for (const auto& [base, path] : modules) {
        std::string file = path;
        if (const auto slash = file.find_last_of("\\/"); slash != std::string::npos) file = file.substr(slash + 1);
        if (const auto dot = file.rfind('.'); dot != std::string::npos && dot > 0) file.resize(dot);
        const std::u16string text = utf8_to_utf16_lossy(file);
        const usize limit = kNameBytes / 2 - 1;
        const usize n = std::min(text.size(), limit);
        if (wide) {
            for (usize i = 0; i < n; ++i) (void)m.write_u16(name + i * 2, static_cast<u16>(text[i]));
            (void)m.write_u16(name + n * 2, 0);
        } else {
            const std::string ansi = utf16_to_acp(std::u16string_view(text).substr(0, n));
            (void)m.memory().write_bytes(name, reinterpret_cast<const Byte*>(ansi.data()), ansi.size());
            (void)m.write_u8(name + ansi.size(), 0);
        }
        u64 ret = 0;
        if (is64) {
            const u64 args[3] = {name, base, context};
            ret = call(callback, args, 3, true);
        } else if (base64) {
            const u64 args[4] = {name, base & 0xFFFFFFFFu, base >> 32, context};
            ret = call(callback, args, 4, false);
        } else {
            const u64 args[3] = {name, base & 0xFFFFFFFFu, context};
            ret = call(callback, args, 3, false);
        }
        if ((ret & 0xFFFFFFFFu) == 0) break;
    }
    (void)m.memory().unmap_region(name, kNameBytes);
    m.set_return(1);
}

void dbghelp_SymEnumerateModules64(Marshaler& m) { sym_enumerate_modules(m, false, true); }
void dbghelp_SymEnumerateModulesW64(Marshaler& m) { sym_enumerate_modules(m, true, true); }
void dbghelp_SymEnumerateModules(Marshaler& m) { sym_enumerate_modules(m, false, false); }

constexpr ExportRow<void> kSymbolExports[] = {
    row<void, dbghelp_SymEnumerateModules64>("SymEnumerateModules64", 0, 12),
    row<void, dbghelp_SymEnumerateModulesW64>("SymEnumerateModulesW64", 0, 12),
    row<void, dbghelp_SymEnumerateModules>("SymEnumerateModules", 0, 12),
    row<void, dbghelp_SymInitialize>("SymInitialize", 0, 12),
    row<void, dbghelp_SymInitializeW>("SymInitializeW", 0, 12),
    row<void, dbghelp_SymCleanup>("SymCleanup", 0, 4),
    row<void, dbghelp_SymSetOptions>("SymSetOptions", 0, 4),
    row<void, dbghelp_SymGetOptions>("SymGetOptions", 0, 0),
    row<void, dbghelp_SymSetSearchPath>("SymSetSearchPath", 0, 8),
    row<void, dbghelp_SymSetSearchPathW>("SymSetSearchPathW", 0, 8),
    row<void, dbghelp_SymGetSearchPath>("SymGetSearchPath", 0, 12),
    row<void, dbghelp_SymGetSearchPathW>("SymGetSearchPathW", 0, 12),
    row<void, dbghelp_SymFromAddr>("SymFromAddr", 0, 20),
    row<void, dbghelp_SymGetLineFromAddr64>("SymGetLineFromAddr64", 0, 20),
    row<void, dbghelp_SymFunctionTableAccess64>("SymFunctionTableAccess64", 0, 12),
    row<void, dbghelp_SymGetModuleBase64>("SymGetModuleBase64", 0, 12),
    row<void, dbghelp_SymGetModuleInfo64>("SymGetModuleInfo64", 0, 16),
    row<void, dbghelp_SymEnumerateSymbols64>("SymEnumerateSymbols64", 0, 20),
    row<void, dbghelp_StackWalk64>("StackWalk64", 0, 36),
};
// PIMAGE_NT_HEADERS ImageNtHeader(PVOID Base)
// Learn: a pointer to the image's IMAGE_NT_HEADERS, or NULL with the last
// error set. Measured on Windows 11 (wine_staples_misc_probe,
// "-- ImageNtHeader"; x86 and x64 identical): Base + e_lfanew when the image
// starts with "MZ" (exact case) and "PE\0\0" sits at e_lfanew; e_lfanew is
// unsigned and must stay below 256 MiB; an unreadable Base or signature (NULL,
// PAGE_NOACCESS, a signature running off the mapping) is a failure, not a
// fault. Failure: NULL, ERROR_BAD_EXE_FORMAT. Success leaves the last error.
void dbghelp_ImageNtHeader(Marshaler& m) {
    constexpr u32 kMaxDosHeader = 256u * 1024u * 1024u;
    const GuestAddr base = m.arg_ptr(0);
    auto fail = [&m] {
        set_last_error(error_codes::ERROR_BAD_EXE_FORMAT);
        m.set_return(0);
    };
    if (base == 0) return fail();
    auto magic = m.memory().read_u16(base);
    if (magic.is_err() || magic.value() != 0x5A4Du) return fail();
    auto lfanew = m.memory().read_u32(base + 0x3C);
    if (lfanew.is_err() || lfanew.value() >= kMaxDosHeader) return fail();
    const GuestAddr nt = base + lfanew.value();
    auto signature = m.memory().read_u32(nt);
    if (signature.is_err() || signature.value() != 0x00004550u) return fail();
    m.set_return(nt);
}

// PVOID ImageDirectoryEntryToData(PVOID Base, BOOLEAN MappedAsImage,
//     USHORT DirectoryEntry, PULONG Size)
// Learn: the address of the directory's data and its size; with
// MappedAsImage FALSE, Base is the file's bytes and the RVA is translated
// through the section table. Measured on Windows 11
// (wine_staples_payload_probe "-- ImageDirectoryEntryToData", x86 and x64):
// mapped -> Base + RVA; as a file -> Base + the section's PointerToRawData
// + (RVA - VirtualAddress); an empty directory (RVA 0) or DirectoryEntry
// past NumberOfRvaAndSizes -> NULL, *Size 0, last error untouched; not a PE
// image -> NULL, *Size 0, ERROR_BAD_EXE_FORMAT; an unreadable Base (NULL) ->
// NULL, *Size untouched, ERROR_INVALID_HANDLE. Success leaves the last
// error. IMAGE_DIRECTORY_ENTRY_SECURITY holds a file offset, not an RVA
// (pecoff): as a file it is Base + offset; a mapped image does not contain
// it, so NULL (not measured: the probe image has no signature).
void dbghelp_ImageDirectoryEntryToData(Marshaler& m) {
    constexpr u32 kSecurity = 4;
    const GuestAddr base = m.arg_ptr(0);
    const bool mapped = (m.arg32(1) & 0xFFu) != 0;
    const u32 entry = m.arg32(2) & 0xFFFFu;
    const GuestAddr size_out = m.arg_ptr(3);
    auto give = [&m, size_out](GuestAddr p, u32 size) {
        if (size_out != 0) (void)m.write_u32(size_out, size);
        m.set_return(p);
    };
    auto magic = m.memory().read_u16(base);
    if (base == 0 || magic.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    auto lfanew = m.memory().read_u32(base + 0x3C);
    const GuestAddr nt = base + (lfanew.is_ok() ? lfanew.value() : 0);
    auto sig = m.memory().read_u32(nt);
    auto opt_magic = m.memory().read_u16(nt + 24);
    if (magic.value() != 0x5A4D || lfanew.is_err() || lfanew.value() >= 0x10000000u || sig.is_err() ||
        sig.value() != 0x00004550u || opt_magic.is_err() ||
        (opt_magic.value() != 0x10B && opt_magic.value() != 0x20B)) {
        set_last_error(error_codes::ERROR_BAD_EXE_FORMAT);
        give(0, 0);
        return;
    }
    const bool pe64 = opt_magic.value() == 0x20B;
    const GuestAddr opt = nt + 24;
    const u32 dir_count = m.memory().read_u32(opt + (pe64 ? 108 : 92)).value_or(0);
    if (entry >= dir_count) return give(0, 0);
    const GuestAddr dir = opt + (pe64 ? 112 : 96) + 8ull * entry;
    const u32 rva = m.memory().read_u32(dir).value_or(0);
    const u32 size = m.memory().read_u32(dir + 4).value_or(0);
    if (rva == 0) return give(0, 0);
    if (entry == kSecurity) return mapped ? give(0, 0) : give(base + rva, size);
    if (mapped) return give(base + rva, size);
    const u16 sections = m.memory().read_u16(nt + 6).value_or(0);
    const u16 opt_size = m.memory().read_u16(nt + 20).value_or(0);
    const u32 headers = m.memory().read_u32(opt + 60).value_or(0);
    if (rva < headers) return give(base + rva, size);
    GuestAddr sec = opt + opt_size;
    for (u16 i = 0; i < sections; ++i, sec += 40) {
        const u32 va = m.memory().read_u32(sec + 12).value_or(0);
        const u32 raw_size = m.memory().read_u32(sec + 16).value_or(0);
        const u32 raw_ptr = m.memory().read_u32(sec + 20).value_or(0);
        if (rva >= va && rva - va < raw_size) return give(base + raw_ptr + (rva - va), size);
    }
    give(0, 0);
}

// BOOL EnumerateLoadedModules64(HANDLE hProcess,
//     PENUMLOADED_MODULES_CALLBACK64 EnumLoadedModulesCallback, PVOID
//     UserContext) -- 12. Calling the guest callback per module is not wired
// into dbghelp here: the documented failure (FALSE, GetLastError), loudly.
void dbghelp_EnumerateLoadedModules64(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg_ptr(1);
    (void)m.arg_ptr(2);
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED dbghelp!EnumerateLoadedModules64: "
                             "module enumeration callbacks\n");
    });
    set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    m.set_return(0);
}

constexpr ExportRow<void> kSymbolModuleExports[] = {
    row<void, dbghelp_SymLoadModule64>("SymLoadModule64", 0, 28),
    row<void, dbghelp_SymLoadModule>("SymLoadModule", 0, 24),
    row<void, dbghelp_SymGetSymFromAddr>("SymGetSymFromAddr", 0, 16),
    row<void, dbghelp_SymGetSymFromAddr64>("SymGetSymFromAddr64", 0, 20),
    row<void, dbghelp_SymSrvGetFileIndexInfo>("SymSrvGetFileIndexInfo", 0, 12),
    row<void, dbghelp_SymSrvGetFileIndexInfoW>("SymSrvGetFileIndexInfoW", 0, 12),
    row<void, dbghelp_UnDecorateSymbolName>("UnDecorateSymbolName", 0, 16),
    row<void, dbghelp_ImageNtHeader>("ImageNtHeader", 0, 4),
    row<void, dbghelp_ImageDirectoryEntryToData>("ImageDirectoryEntryToData", 0, 16),
    row<void, dbghelp_EnumerateLoadedModules64>("EnumerateLoadedModules64", 0, 12),
};
}  // namespace

namespace detail {

u64 key_for(u64 handle, bool is64) { return process_key(handle, is64); }

bool session_exists(u64 key) {
    auto& s = sym_sessions();
    std::lock_guard lock(s.mutex);
    return s.search_path.contains(key);
}

std::optional<u64> module_base_in_session(u64 key, u64 address) { return session_module_base(key, address); }

void no_symbols(const char* api) { report_no_symbols(api); }

std::vector<std::pair<u64, std::string>> process_modules() {
    std::function<std::vector<std::pair<u64, std::string>>()> list;
    {
        std::lock_guard lock(sym_sessions().mutex);
        list = sym_sessions().modules.loaded_modules;
    }
    return list ? list() : std::vector<std::pair<u64, std::string>>{};
}

std::vector<std::pair<u64, std::string>> session_modules(u64 key) {
    std::vector<std::pair<u64, std::string>> out;
    bool invaded = false;
    std::set<u64> loaded;
    {
        auto& s = sym_sessions();
        std::lock_guard lock(s.mutex);
        if (!s.search_path.contains(key)) return out;
        invaded = s.invaded[key];
        loaded = s.loaded[key];
    }
    for (auto& [base, path] : process_modules())
        if (invaded || loaded.contains(base)) out.emplace_back(base, std::move(path));
    return out;
}

bool session_load(u64 key, u64 base) {
    auto& s = sym_sessions();
    std::lock_guard lock(s.mutex);
    if (!s.search_path.contains(key)) return false;
    return s.loaded[key].insert(base).second;
}

bool session_unload(u64 key, u64 base) {
    auto& s = sym_sessions();
    std::lock_guard lock(s.mutex);
    if (!s.search_path.contains(key)) return false;
    if (s.loaded[key].erase(base) != 0) return true;
    if (!s.invaded[key]) return false;
    // An invaded session holds every module; unloading one of them leaves
    // the others: record them explicitly.
    s.invaded[key] = false;
    bool found = false;
    if (s.modules.loaded_modules) {
        for (auto& [b, path] : s.modules.loaded_modules()) {
            if (b == base) found = true;
            else s.loaded[key].insert(b);
        }
    }
    return found;
}

void session_invade(u64 key) {
    auto& s = sym_sessions();
    std::lock_guard lock(s.mutex);
    if (s.search_path.contains(key)) s.invaded[key] = true;
}

u64 module_base_of(u64 address) {
    std::function<u64(u64)> f;
    {
        std::lock_guard lock(sym_sessions().mutex);
        f = sym_sessions().modules.module_base;
    }
    return f ? f(address) : 0;
}

u64 runtime_function_of(u64 pc) {
    std::function<u64(u64)> f;
    {
        std::lock_guard lock(sym_sessions().mutex);
        f = sym_sessions().modules.runtime_function;
    }
    return f ? f(pc) : 0;
}

std::function<u64(u64, const u64*, usize, bool)> guest_call() {
    std::lock_guard lock(sym_sessions().mutex);
    return sym_sessions().guest_call;
}

std::string undecorate(const std::string& name, u32 flags) { return msvc_undecorate(name, flags); }

} // namespace detail

DllExports create_dbghelp_thunks() {
    DllExports db;
    append_rows(db, kSymbolExports);
    // MiniDumpWriteDump and MiniDumpReadDumpStream, shared with dbgcore.dll.
    add_minidump_exports(db);
    append_rows(db, kSymbolModuleExports);
    add_dbghelp_ext_exports(db);
    add_dbghelp_dbgeng_exports(db);
    return db;
}

}  // namespace vitreo::winapi::dbghelp
