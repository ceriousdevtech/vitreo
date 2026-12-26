// SPDX-License-Identifier: LGPL-2.1-only
/// @file dbghelp_dbgeng.cpp
/// @brief The dbghelp exports the Windows SDK's DbgEng.dll (10.0.28000,
/// fetched on demand: ntdll/loader/inbox_components) imports beyond the rest
/// of Vitreo's dbghelp, the five private ordinals included.
///
/// Contract: the SDK DbgHelp.h prototypes (x86 stack bytes are 4 per
/// DWORD/pointer, 8 per DWORD64); for the exports DbgHelp.h does not declare,
/// the x86 dbghelp.dll's own `ret N` and code shape, and for the ordinals
/// 1102/1103/1116/1119/1120 the decorated names in Microsoft's public
/// dbghelp.pdb (SymEnumSourceLinesExW, SymGetLineFromAddrExW64,
/// SymGetLineFromInlineContextExW, SymFindNextMatchingInlineFrame,
/// SymEnumSymbolsForXfgHashW), which give their parameter lists. Behaviour:
/// tools/oracle_probe/dbgeng_dbghelp_probe.c on Windows 11, x86 = x64 except
/// where noted (tests/oracle_data/dbgeng_dbghelp_probe{32,64}.expected): every
/// call with no symbol session and in a SymInitialize(FALSE) session holding
/// no modules. Vitreo's symbol handler has no symbol source, so that empty
/// session is the state it matches; a session that does hold modules answers
/// the same and reports the missing symbols once (detail::no_symbols).
///
/// Not implemented, and loud about it: stack walking (StackWalk2, like
/// StackWalk64), DIA sessions (SymGetDiaSession / SymSetDiaSession fail as
/// Windows does without one) and source servers (srcsrv.dll is not present).

#include "winapi/system/dbghelp/dbghelp.hpp"
#include "winapi/system/dbghelp/dbghelp_internal.hpp"
#include "winapi/system/dbghelp/msvc_demangle.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>

namespace vitreo::winapi::inline dbghelp {

namespace {

constexpr u32 kErrInvalidHandle = 6;
constexpr u32 kErrNotEnoughMemory = 8;
constexpr u32 kErrInvalidParameter = 0x57;
constexpr u32 kErrModNotFound = 0x7E;
constexpr u32 kErrEnvvarNotFound = 0xCB;
constexpr u32 kErrMrMidNotFound = 0x13E;
constexpr u32 kErrSourceServer = 0x1AC;  // measured with no srcsrv.dll
constexpr u32 kErrNotFound = 0x490;
constexpr u32 kHresultInvalidArg = 0x80070057u;
constexpr u32 kUntouched = 0xFFFFFFFFu;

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

std::mutex& state_mutex() {
    static std::mutex m;
    return m;
}

void unimplemented_once(const char* api, const char* what) {
    static std::mutex mu;
    static std::map<std::string, bool> seen;
    std::lock_guard lock(mu);
    if (seen.emplace(std::string(api) + what, true).second)
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED dbghelp!%s: %s\n", api, what);
}

/// The shape most symbol queries share: no session ERROR_INVALID_HANDLE, an
/// empty session @p session_error; FALSE (or @p failure) either way.
void session_query(Marshaler& m, u64 handle, const char* api, u32 session_error,
                   u64 failure = 0) {
    const u64 key = detail::key_for(handle, m.cpu_is_64bit());
    if (!detail::session_exists(key)) {
        set_last_error(kErrInvalidHandle);
        m.set_return(failure);
        return;
    }
    if (!detail::session_modules(key).empty()) detail::no_symbols(api);
    if (session_error != kUntouched) set_last_error(session_error);
    m.set_return(failure);
}

template <const char* Api, u32 SessionError>
void query(Marshaler& m) {
    session_query(m, m.arg_ptr(0), Api, SessionError);
}

template <const char* Api, const char* Layout, u32 SessionError, bool NullOk>
void enumerate(Marshaler& m) {
    detail::enumerate_rule(m, Layout, SessionError, NullOk, Api);
}

// ---------------------------------------------------------------- names

constexpr char kSymDeleteSymbolW[] = "SymDeleteSymbolW";
constexpr char kSymFromAddrW[] = "SymFromAddrW";
constexpr char kSymFromIndexW[] = "SymFromIndexW";
constexpr char kSymFromInlineContextW[] = "SymFromInlineContextW";
constexpr char kSymFromNameW[] = "SymFromNameW";
constexpr char kSymFromTokenW[] = "SymFromTokenW";
constexpr char kSymGetSourceFileChecksumW[] = "SymGetSourceFileChecksumW";
constexpr char kSymGetSourceFileTokenByTokenNameW[] = "SymGetSourceFileTokenByTokenNameW";
constexpr char kSymGetSourceFileFromTokenByTokenNameW[] = "SymGetSourceFileFromTokenByTokenNameW";
constexpr char kSymGetSourceVarFromTokenW[] = "SymGetSourceVarFromTokenW";
constexpr char kSymGetLineFromNameW64[] = "SymGetLineFromNameW64";
constexpr char kSymGetTypeFromNameW[] = "SymGetTypeFromNameW";
constexpr char kSymGetUnwindInfo[] = "SymGetUnwindInfo";
constexpr char kSymNextW[] = "SymNextW";
constexpr char kSymPrevW[] = "SymPrevW";
constexpr char kSymSetScopeFromIndex[] = "SymSetScopeFromIndex";
constexpr char kSymSetScopeFromInlineContext[] = "SymSetScopeFromInlineContext";
constexpr char kSymGetLineFromAddrExW64[] = "SymGetLineFromAddrExW64";
constexpr char kSymGetLineFromInlineContextExW[] = "SymGetLineFromInlineContextExW";
constexpr char kSymEnumLinesW[] = "SymEnumLinesW";
constexpr char kSymEnumSymbolsExW[] = "SymEnumSymbolsExW";
constexpr char kSymEnumSymbolsForAddrW[] = "SymEnumSymbolsForAddrW";
constexpr char kSymEnumTypesByNameW[] = "SymEnumTypesByNameW";
constexpr char kSymEnumSourceLinesExW[] = "SymEnumSourceLinesExW";
constexpr char kSymEnumSymbolsForXfgHashW[] = "SymEnumSymbolsForXfgHashW";

// Argument layouts of the enumerations ('p' pointer or DWORD, 'q' DWORD64,
// 'c' the callback).
constexpr char kLayoutLinesW[] = "pqppcp";        // SymEnumLinesW
constexpr char kLayoutSymbolsExW[] = "pqpcpp";    // SymEnumSymbolsExW (+ Options)
constexpr char kLayoutForAddrW[] = "pqcp";        // SymEnumSymbolsForAddrW
constexpr char kLayoutTypesByNameW[] = "pqpcp";   // SymEnumTypesByNameW
constexpr char kLayoutSourceLinesEx[] = "pqpppppcp";  // #1102
constexpr char kLayoutXfgHash[] = "pqqcp";        // #1120

// ------------------------------------------------- results with no session rule

// ULONG SymGetFileLineOffsets64(HANDLE, PCSTR, PCSTR, PDWORD64, ULONG):
// (ULONG)-1 with ERROR_INVALID_HANDLE / ERROR_MOD_NOT_FOUND.
void dbghelp_SymGetFileLineOffsets64(Marshaler& m) {
    session_query(m, m.arg_ptr(0), "SymGetFileLineOffsets64", kErrModNotFound, 0xFFFFFFFFu);
}

// BOOL SymGetTypeInfoEx(HANDLE, DWORD64, PIMAGEHLP_GET_TYPE_INFO_PARAMS):
// FALSE with HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER), session or not
// (as SymGetTypeInfo): there is no type information.
void dbghelp_SymGetTypeInfoEx(Marshaler& m) {
    set_last_error(kHresultInvalidArg);
    m.set_return(0);
}

// BOOL SymGetTypeFromNameW: as SymGetTypeFromName, FALSE with the last error
// 0 in a session.
void dbghelp_SymGetTypeFromNameW(Marshaler& m) {
    session_query(m, m.arg_ptr(0), kSymGetTypeFromNameW, 0);
}

// DWORD SymAddrIncludeInlineTrace(HANDLE, DWORD64): 0 inline frames, the
// last error set to 0, session or not.
void dbghelp_SymAddrIncludeInlineTrace(Marshaler& m) {
    set_last_error(0);
    m.set_return(0);
}

// DWORD SymCompareInlineTrace(HANDLE, DWORD64, DWORD, DWORD64, DWORD64,
// DWORD64): SYM_INLINE_COMP_ERROR (0) with no session, else
// SYM_INLINE_COMP_DIFFERENT (5); the last error 0 either way.
void dbghelp_SymCompareInlineTrace(Marshaler& m) {
    const u64 key = detail::key_for(m.arg_ptr(0), m.cpu_is_64bit());
    set_last_error(0);
    m.set_return(detail::session_exists(key) ? 5u : 0u);
}

// BOOL SymQueryInlineTrace(HANDLE, DWORD64 StartAddress, DWORD StartContext,
// DWORD64 StartRetAddress, DWORD64 CurAddress, LPDWORD CurContext,
// LPDWORD CurFrameIndex): FALSE with the last error 0; in a session the
// outputs are INLINE_FRAME_CONTEXT_IGNORE (0xFFFFFFFF) and frame 0.
void dbghelp_SymQueryInlineTrace(Marshaler& m) {
    Args a(m);
    const u64 key = detail::key_for(a.ptr(), a.x64);
    (void)a.qword();
    (void)a.dword();
    (void)a.qword();
    (void)a.qword();
    const GuestAddr context = a.ptr();
    const GuestAddr index = a.ptr();
    if (detail::session_exists(key)) {
        if (context) (void)m.write_u32(context, 0xFFFFFFFFu);
        if (index) (void)m.write_u32(index, 0);
    }
    set_last_error(0);
    m.set_return(0);
}

// #1119 DWORD SymFindNextMatchingInlineFrame(HANDLE, DWORD64, DWORD, PINT):
// no session 0 with ERROR_INVALID_HANDLE and *out untouched; a session
// returns 0x0100 in the low half (the upper half is not set on Windows)
// with ERROR_MOD_NOT_FOUND and *out = 0.
void dbghelp_SymFindNextMatchingInlineFrame(Marshaler& m) {
    Args a(m);
    const u64 key = detail::key_for(a.ptr(), a.x64);
    (void)a.qword();
    (void)a.dword();
    const GuestAddr out = a.ptr();
    if (!detail::session_exists(key)) {
        set_last_error(kErrInvalidHandle);
        m.set_return(0);
        return;
    }
    if (out) (void)m.write_u32(out, 0);
    set_last_error(kErrModNotFound);
    m.set_return(0x100u);
}

// BOOL ReportSymbolLoadSummary(HANDLE, PCWSTR, PDBGHELP_DATA_REPORT_STRUCT):
// no session ERROR_INVALID_HANDLE; a session TRUE with the last error 0.
void dbghelp_ReportSymbolLoadSummary(Marshaler& m) {
    const u64 key = detail::key_for(m.arg_ptr(0), m.cpu_is_64bit());
    if (!detail::session_exists(key)) {
        set_last_error(kErrInvalidHandle);
        m.set_return(0);
        return;
    }
    set_last_error(0);
    m.set_return(1);
}

// VOID RemoveInvalidModuleList(HANDLE): nothing to drop (no module list is
// ever invalid here); the last error untouched.
void dbghelp_RemoveInvalidModuleList(Marshaler& m) { (void)m.arg_ptr(0); }

// BOOL StackWalk2(MachineType, HANDLE, HANDLE, LPSTACKFRAME_EX, PVOID, 5
// routines, DWORD Flags): an unknown machine type is FALSE with
// ERROR_ENVVAR_NOT_FOUND left by the symbol path lookup when there is no
// session, and 0 in one. Vitreo does not walk stacks (StackWalk64 does not
// either), so a known machine type is FALSE too, loudly.
void dbghelp_StackWalk2(Marshaler& m) {
    const u32 machine = m.arg32(0);
    const u64 key = detail::key_for(m.arg_ptr(1), m.cpu_is_64bit());
    if (machine == 0x014C || machine == 0x8664 || machine == 0x0200 || machine == 0xAA64) {
        unimplemented_once("StackWalk2", "stack walking (StackWalk64 is not implemented either)");
        m.set_return(0);
        return;
    }
    set_last_error(detail::session_exists(key) ? 0 : kErrEnvvarNotFound);
    m.set_return(0);
}

// ------------------------------------------------------------ DIA sessions

// BOOL SymGetDiaSession(HANDLE, DWORD64 BaseOfDll, IDiaSession**) /
// SymSetDiaSession(HANDLE, DWORD64, IDiaSession*): the x86 code returns
// (error == 0) after SetLastError(error); with no DIA session for the module
// the error is E_INVALIDARG, session or not, and the Get output is NULL.
void dbghelp_SymGetDiaSession(Marshaler& m) {
    Args a(m);
    (void)a.ptr();
    (void)a.qword();
    const GuestAddr out = a.ptr();
    if (out) (void)m.write_ptr(out, 0);
    set_last_error(kHresultInvalidArg);
    m.set_return(0);
}

void dbghelp_SymSetDiaSession(Marshaler& m) {
    set_last_error(kHresultInvalidArg);
    m.set_return(0);
}

// BOOL SymSetServiceManager(HANDLE, IUnknown*): x86 code: the session's
// previous manager is Released, the new one stored and AddRef'd, TRUE. No
// session: FALSE with the last error 0.
void dbghelp_SymSetServiceManager(Marshaler& m) {
    const bool x64 = m.cpu_is_64bit();
    const u64 key = detail::key_for(m.arg_ptr(0), x64);
    const GuestAddr manager = m.arg_ptr(1);
    if (!detail::session_exists(key)) {
        set_last_error(0);
        m.set_return(0);
        return;
    }
    static std::map<u64, GuestAddr> managers;
    GuestAddr previous = 0;
    {
        std::lock_guard lock(state_mutex());
        previous = managers[key];
        managers[key] = manager;
    }
    const auto call = detail::guest_call();
    const auto iunknown = [&](GuestAddr object, u32 slot) {
        if (!call || object == 0) return;
        const u64 ptr = x64 ? 8 : 4;
        const auto vtable = m.read_ptr(object);
        if (vtable.is_err() || vtable.value() == 0) return;
        const auto method = m.read_ptr(static_cast<GuestAddr>(vtable.value()) + slot * ptr);
        if (method.is_err() || method.value() == 0) return;
        const u64 args[1] = {object};
        (void)call(static_cast<GuestAddr>(method.value()), args, 1, x64);
    };
    iunknown(previous, 2);
    iunknown(manager, 1);
    m.set_return(1);
}

// PWSTR SymAllocDiaString(PCWSTR) / VOID SymFreeDiaString(PWSTR): a
// BSTR-shaped copy: a DWORD byte count including the terminator ("abc" 8,
// "" 2) before the characters; free takes the pointer past it (NULL is a
// no-op). The block comes from the process heap.
void dbghelp_SymAllocDiaString(Marshaler& m) {
    const GuestAddr text = m.arg_ptr(0);
    std::u16string value;
    for (usize i = 0; text != 0 && i < 0x100000; ++i) {
        const auto c = m.read_u16(text + 2 * i);
        if (c.is_err() || c.value() == 0) break;
        value.push_back(static_cast<char16_t>(c.value()));
    }
    const u32 bytes = static_cast<u32>((value.size() + 1) * 2);
    const auto heap = detail::kernel32_call(m, "GetProcessHeap", {});
    const auto block = heap ? detail::kernel32_call(m, "HeapAlloc", {*heap, 0, u64{bytes} + 4})
                            : std::nullopt;
    if (!block || *block == 0) {
        set_last_error(kErrNotEnoughMemory);
        m.set_return(0);
        return;
    }
    const GuestAddr base = static_cast<GuestAddr>(*block);
    (void)m.write_u32(base, bytes);
    for (usize i = 0; i < value.size(); ++i) (void)m.write_u16(base + 4 + 2 * i, value[i]);
    (void)m.write_u16(base + 4 + 2 * value.size(), 0);
    m.set_return(base + 4);
}

void dbghelp_SymFreeDiaString(Marshaler& m) {
    const GuestAddr text = m.arg_ptr(0);
    if (text == 0) return;
    if (const auto heap = detail::kernel32_call(m, "GetProcessHeap", {})) {
        (void)detail::kernel32_call(m, "HeapFree", {*heap, 0, text - 4});
    }
}

// -------------------------------------------------- process-wide settings

u32& sym_load_error() {
    static u32 error = 0;
    return error;
}

// VOID SetSymLoadError(DWORD) / DWORD GetSymLoadError(void): one
// process-wide value, 0 at start.
void dbghelp_SetSymLoadError(Marshaler& m) { sym_load_error() = m.arg32(0); }
void dbghelp_GetSymLoadError(Marshaler& m) { m.set_return(sym_load_error()); }

// VOID SetCheckUserInterruptShared(LPCALL_BACK_USER_INTERRUPT_ROUTINE): the
// routine dbghelp polls during long symbol loads; Vitreo loads none.
void dbghelp_SetCheckUserInterruptShared(Marshaler& m) {
    [[maybe_unused]] static GuestAddr routine = 0;
    std::lock_guard lock(state_mutex());
    routine = m.arg_ptr(0);
}

// BOOL SymGetExtendedOption(IMAGEHLP_EXTENDED_OPTIONS) /
// SymSetExtendedOption(option, BOOL): SYMOPT_EX_DISABLEACCESSTIMEUPDATE ..
// SYMOPT_EX_NEVERLOADSYMBOLS (0-3), all FALSE at start; Set returns the old
// value; an option >= SYMOPT_EX_MAX is FALSE and not stored. The last error
// is untouched.
std::array<bool, 4>& extended_options() {
    static std::array<bool, 4> options{};
    return options;
}

void dbghelp_SymGetExtendedOption(Marshaler& m) {
    const u32 option = m.arg32(0);
    std::lock_guard lock(state_mutex());
    m.set_return(option < extended_options().size() && extended_options()[option] ? 1u : 0u);
}

void dbghelp_SymSetExtendedOption(Marshaler& m) {
    const u32 option = m.arg32(0);
    const bool value = m.arg32(1) != 0;
    std::lock_guard lock(state_mutex());
    if (option >= extended_options().size()) {
        m.set_return(0);
        return;
    }
    const bool previous = extended_options()[option];
    extended_options()[option] = value;
    m.set_return(previous ? 1u : 0u);
}

// BOOL SymGetParentWindow(HWND*): TRUE with SymSetParentWindow's window
// (NULL at start). Windows dereferences a NULL argument; here it is FALSE
// with ERROR_INVALID_PARAMETER.
void dbghelp_SymGetParentWindow(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(0);
    if (out == 0 || m.write_ptr(out, detail::parent_window()).is_err()) {
        set_last_error(kErrInvalidParameter);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

// PWSTR SymGetHomeDirectoryW(DWORD type, PWSTR dir, size_t size):
// hdBase/hdSym/hdSrc (0-2) copy the home directory, empty while
// SymSetHomeDirectory has not set one, and return @p dir; another type or a
// NULL dir is NULL with ERROR_INVALID_PARAMETER.
void dbghelp_SymGetHomeDirectoryW(Marshaler& m) {
    const u32 type = m.arg32(0);
    const GuestAddr dir = m.arg_ptr(1);
    const u64 size = m.arg_ptr(2);
    if (type > 2 || dir == 0) {
        set_last_error(kErrInvalidParameter);
        m.set_return(0);
        return;
    }
    if (size != 0) (void)m.write_u16(dir, 0);
    m.set_return(dir);
}

// PVOID SymRegisterSourceFileUrlListCallback(PVOID callback, PVOID* previous):
// stores the callback and hands back the previous one through @p previous.
// The return is whatever the register held: the new callback on x86, the
// previous one on x64 (measured).
void dbghelp_SymRegisterSourceFileUrlListCallback(Marshaler& m) {
    static GuestAddr callback = 0;
    const GuestAddr next = m.arg_ptr(0);
    const GuestAddr previous_out = m.arg_ptr(1);
    GuestAddr previous = 0;
    {
        std::lock_guard lock(state_mutex());
        previous = callback;
        callback = next;
    }
    if (previous_out) (void)m.write_ptr(previous_out, previous);
    m.set_return(m.cpu_is_64bit() ? previous : next);
}

// BOOL SymRegisterGetSourcePathPartCallback(PVOID callback, PVOID* previous):
// forwarded to srcsrv.dll, which is not present: *previous = NULL, the first
// call leaves the loader's error (0x1AC), and the result is -1 on x86 and 0
// on x64 (measured).
void dbghelp_SymRegisterGetSourcePathPartCallback(Marshaler& m) {
    static bool tried = false;
    const GuestAddr previous_out = m.arg_ptr(1);
    if (previous_out) (void)m.write_ptr(previous_out, 0);
    bool first = false;
    {
        std::lock_guard lock(state_mutex());
        first = !tried;
        tried = true;
    }
    if (first) set_last_error(kErrSourceServer);
    m.set_return(m.cpu_is_64bit() ? 0u : 0xFFFFFFFFu);
}

// BOOL dbghelp(HANDLE, PVOID request): the private query export. NULL or a
// request type other than 1 is FALSE with ERROR_INVALID_PARAMETER; type 1 is
// FALSE with the last error untouched and the request unchanged (measured
// for sizes 0xC and 0xD).
void dbghelp_dbghelp(Marshaler& m) {
    const GuestAddr request = m.arg_ptr(1);
    if (request == 0 || m.read_u32(request).value_or(0) != 1) {
        set_last_error(kErrInvalidParameter);
        m.set_return(0);
        return;
    }
    m.set_return(0);
}

// BOOL SymMatchStringW(PCWSTR, PCWSTR, BOOL): SymMatchString on UTF-16.
void dbghelp_SymMatchStringW(Marshaler& m) {
    const GuestAddr text = m.arg_ptr(0);
    const GuestAddr expression = m.arg_ptr(1);
    if (text == 0 || expression == 0) {
        set_last_error(kErrInvalidHandle);
        m.set_return(0);
        return;
    }
    const auto read = [&](GuestAddr p) {
        std::u16string s;
        for (usize i = 0; i < 32768; ++i) {
            const auto c = m.read_u16(p + 2 * i);
            if (c.is_err() || c.value() == 0) break;
            s.push_back(static_cast<char16_t>(c.value()));
        }
        return s;
    };
    const std::u16string p = read(expression);
    m.set_return(!p.empty() && detail::match_string(read(text), p, m.arg32(2) != 0) ? 1u : 0u);
}

// DWORD UnDecorateSymbolNameW(PCWSTR, PWSTR, DWORD, DWORD): as
// UnDecorateSymbolName, except that a NULL name is ERROR_NOT_ENOUGH_MEMORY
// and a NULL output returns the full length with ERROR_INVALID_PARAMETER
// (measured).
void dbghelp_UnDecorateSymbolNameW(Marshaler& m) {
    const GuestAddr in = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    const u32 cch = m.arg32(2);
    const u32 flags = m.arg32(3);
    if (in == 0) {
        set_last_error(kErrNotEnoughMemory);
        m.set_return(0);
        return;
    }
    std::string name;
    for (usize i = 0; i < 4096; ++i) {
        const auto c = m.read_u16(in + 2 * i);
        if (c.is_err() || c.value() == 0) break;
        name.push_back(c.value() < 0x80 ? static_cast<char>(c.value()) : '?');
    }
    std::string text = msvc_undecorate(name, flags);
    if (text.empty()) text = name;
    if (out == 0) {
        set_last_error(kErrInvalidParameter);
        m.set_return(static_cast<u32>(text.size()));
        return;
    }
    if (cch < 3) {
        set_last_error(kErrInvalidParameter);
        m.set_return(0);
        return;
    }
    const u32 n = std::min<u32>(static_cast<u32>(text.size()), cch - 2);
    for (u32 i = 0; i < n; ++i) (void)m.write_u16(out + 2 * i, static_cast<u8>(text[i]));
    (void)m.write_u16(out + 2 * n, 0);
    m.set_return(n);
}

// x86 stack bytes: the DbgHelp.h prototypes; for the undeclared exports the
// x86 dbghelp.dll's ret (SymAllocDiaString 4, SymFreeDiaString 4,
// SymGet/SetDiaSession 16, SymSetServiceManager 8, the two Register*Callback
// 8, dbghelp 8), and the ordinals' decorated parameter lists.
constexpr ExportRow<void> kDbgEngExports[] = {
    row<void, dbghelp_RemoveInvalidModuleList>("RemoveInvalidModuleList", 0, 4),
    row<void, dbghelp_ReportSymbolLoadSummary>("ReportSymbolLoadSummary", 0, 12),
    row<void, dbghelp_SetCheckUserInterruptShared>("SetCheckUserInterruptShared", 0, 4),
    row<void, dbghelp_SetSymLoadError>("SetSymLoadError", 0, 4),
    row<void, dbghelp_GetSymLoadError>("GetSymLoadError", 0, 0),
    row<void, dbghelp_StackWalk2>("StackWalk2", 0, 44),
    row<void, dbghelp_SymAddrIncludeInlineTrace>("SymAddrIncludeInlineTrace", 0, 12),
    row<void, dbghelp_SymAllocDiaString>("SymAllocDiaString", 0, 4),
    row<void, dbghelp_SymFreeDiaString>("SymFreeDiaString", 0, 4),
    row<void, dbghelp_SymCompareInlineTrace>("SymCompareInlineTrace", 0, 40),
    row<void, query<kSymDeleteSymbolW, kErrModNotFound>>("SymDeleteSymbolW", 0, 28),
    row<void, enumerate<kSymEnumLinesW, kLayoutLinesW, kErrModNotFound, true>>("SymEnumLinesW", 0, 28),
    row<void, enumerate<kSymEnumSymbolsExW, kLayoutSymbolsExW, kErrMrMidNotFound, true>>(
        "SymEnumSymbolsExW", 0, 28),
    row<void, enumerate<kSymEnumSymbolsForAddrW, kLayoutForAddrW, kErrModNotFound, false>>(
        "SymEnumSymbolsForAddrW", 0, 20),
    row<void, enumerate<kSymEnumTypesByNameW, kLayoutTypesByNameW, kErrInvalidParameter, true>>(
        "SymEnumTypesByNameW", 0, 24),
    row<void, query<kSymFromAddrW, kErrModNotFound>>("SymFromAddrW", 0, 20),
    row<void, query<kSymFromIndexW, kErrModNotFound>>("SymFromIndexW", 0, 20),
    row<void, query<kSymFromInlineContextW, kErrModNotFound>>("SymFromInlineContextW", 0, 24),
    row<void, query<kSymFromNameW, kErrModNotFound>>("SymFromNameW", 0, 12),
    row<void, query<kSymFromTokenW, kErrModNotFound>>("SymFromTokenW", 0, 20),
    row<void, dbghelp_SymGetDiaSession>("SymGetDiaSession", 0, 16),
    row<void, dbghelp_SymSetDiaSession>("SymSetDiaSession", 0, 16),
    row<void, dbghelp_SymGetExtendedOption>("SymGetExtendedOption", 0, 4),
    row<void, dbghelp_SymSetExtendedOption>("SymSetExtendedOption", 0, 8),
    row<void, dbghelp_SymGetFileLineOffsets64>("SymGetFileLineOffsets64", 0, 20),
    row<void, dbghelp_SymGetHomeDirectoryW>("SymGetHomeDirectoryW", 0, 12),
    row<void, query<kSymGetLineFromNameW64, kErrNotFound>>("SymGetLineFromNameW64", 0, 24),
    row<void, dbghelp_SymGetParentWindow>("SymGetParentWindow", 0, 4),
    row<void, query<kSymGetSourceFileChecksumW, kErrModNotFound>>("SymGetSourceFileChecksumW", 0, 32),
    row<void, query<kSymGetSourceFileFromTokenByTokenNameW, kErrSourceServer>>(
        "SymGetSourceFileFromTokenByTokenNameW", 0, 24),
    row<void, query<kSymGetSourceFileTokenByTokenNameW, kErrModNotFound>>(
        "SymGetSourceFileTokenByTokenNameW", 0, 32),
    row<void, query<kSymGetSourceVarFromTokenW, kErrSourceServer>>("SymGetSourceVarFromTokenW", 0, 24),
    row<void, dbghelp_SymGetTypeFromNameW>("SymGetTypeFromNameW", 0, 20),
    row<void, dbghelp_SymGetTypeInfoEx>("SymGetTypeInfoEx", 0, 16),
    row<void, query<kSymGetUnwindInfo, kErrModNotFound>>("SymGetUnwindInfo", 0, 20),
    row<void, dbghelp_SymMatchStringW>("SymMatchStringW", 0, 12),
    row<void, query<kSymNextW, kErrModNotFound>>("SymNextW", 0, 8),
    row<void, query<kSymPrevW, kErrModNotFound>>("SymPrevW", 0, 8),
    row<void, dbghelp_SymQueryInlineTrace>("SymQueryInlineTrace", 0, 40),
    row<void, dbghelp_SymRegisterGetSourcePathPartCallback>("SymRegisterGetSourcePathPartCallback", 0, 8),
    row<void, dbghelp_SymRegisterSourceFileUrlListCallback>("SymRegisterSourceFileUrlListCallback", 0, 8),
    row<void, query<kSymSetScopeFromIndex, kErrInvalidParameter>>("SymSetScopeFromIndex", 0, 16),
    row<void, query<kSymSetScopeFromInlineContext, kErrModNotFound>>("SymSetScopeFromInlineContext", 0, 16),
    row<void, dbghelp_SymSetServiceManager>("SymSetServiceManager", 0, 8),
    row<void, dbghelp_UnDecorateSymbolNameW>("UnDecorateSymbolNameW", 0, 16),
    row<void, dbghelp_dbghelp>("dbghelp", 0, 8),
    // The private ordinals (names from dbghelp.pdb).
    row<void, enumerate<kSymEnumSourceLinesExW, kLayoutSourceLinesEx, kErrModNotFound, true>>("", 1102, 40),
    row<void, query<kSymGetLineFromAddrExW64, kErrModNotFound>>("", 1103, 24),
    row<void, query<kSymGetLineFromInlineContextExW, kErrModNotFound>>("", 1116, 36),
    row<void, dbghelp_SymFindNextMatchingInlineFrame>("", 1119, 20),
    row<void, enumerate<kSymEnumSymbolsForXfgHashW, kLayoutXfgHash, kErrModNotFound, false>>("", 1120, 28),
};

} // namespace

void detail::enumerate_rule(Marshaler& m, const char* layout, u32 session_error, bool null_ok,
                            const char* api) {
    Args a(m);
    u64 handle = 0;
    GuestAddr callback = 0;
    for (usize i = 0; layout[i] != 0; ++i) {
        const u64 value = layout[i] == 'q' ? a.qword() : a.ptr();
        if (i == 0) handle = value;
        if (layout[i] == 'c') callback = value;
    }
    if (callback == 0) {
        if (!null_ok) {
            set_last_error(kErrInvalidParameter);
            m.set_return(0);
            return;
        }
        m.set_return(1);
        return;
    }
    session_query(m, handle, api, session_error);
}

void add_dbghelp_dbgeng_exports(DllExports& exports) { append_rows(exports, kDbgEngExports); }

} // namespace vitreo::winapi::dbghelp
