// SPDX-License-Identifier: LGPL-2.1-only

/// @file kernel32_ext_registration_atom_comm.cpp
/// @brief Extended kernel32 export table, part 9 of 9: atom tables, comm ports, activation contexts.
///
/// A contiguous slice of the table that create_kernel32_ext_thunks builds
/// (see kernel32_ext_registration.cpp). The slice boundaries follow the
/// table's registration order, which matters: a name registered
/// twice resolves last-wins, and thunk addresses are assigned in
/// registration order. Do not reorder entries or call the parts out of
/// order.

#include "winapi/kernel32/kernel32_ext_registration_parts.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/thread/context64.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include <vitreo/diagnostics.hpp>
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "platform/macos/elevation_authorization.hpp"
#include "windowing/resources/resource_walker.hpp"

#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/filesystem.hpp"
#include "capsule/vfs/win_path.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/thread/restore_context64.hpp"

#include "winapi/system/ntdll/sync/slist.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "vitreo/case_fold.hpp"
#include "winapi/kernel32/system/global_atoms.hpp"

#include <cctype>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

namespace {

// ---- Atom tables --------------------------------------------------------
//
// Windows keeps a per-process local table and a system-wide global table,
// both mapping a string to a 16-bit ATOM. Vitreo's capsule is the process
// boundary, so both live here; the global table is still kept separate
// because Add/Find/Delete are distinct entry points and a name registered
// in one must not be visible through the other.
//
// Integer atoms (values below 0xC000, produced by MAKEINTATOM) are not
// stored: the string form "#nnnnn" round-trips through GetAtomName as
// Windows specifies.
struct AtomTable {
    std::mutex lock;
    std::unordered_map<std::string, u16> by_name;   ///< upper-cased key
    std::unordered_map<u16, std::string> by_atom;   ///< original casing
    std::unordered_map<u16, u32> refs;
    u16 next_atom{0xC000};
};

// The two tables are function-local statics constructed when
// append_atom_comm_exports runs (it calls both accessors first).
AtomTable& local_atoms() {
    static AtomTable s_local_atoms;
    return s_local_atoms;
}
AtomTable& global_atoms() {
    static AtomTable s_global_atoms;
    return s_global_atoms;
}

// An ATOM argument below MAXINTATOM is an integer atom, and a string
// pointer below 0x10000 is MAKEINTATOM(n) rather than a real pointer.
std::optional<std::string> integer_atom_name(u64 value) {
    if (value >= 0xC000) return std::nullopt;
    return "#" + std::to_string(value & 0xFFFF);
}

/// "#nnnnn" names the integer atom nnnnn (Learn GlobalAddAtom).
std::optional<u16> integer_atom_string(std::string_view name) {
    if (name.size() < 2 || name[0] != '#') return std::nullopt;
    u32 v = 0;
    for (usize i = 1; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') return std::nullopt;
        v = v * 10 + static_cast<u32>(name[i] - '0');
        if (v >= 0xC000) return std::nullopt;
    }
    if (v == 0) return std::nullopt;
    return static_cast<u16>(v);
}

void add_atom(Marshaler& m, AtomTable& table, bool wide) {
    const u64 raw = m.arg(0);
    if (auto integer = integer_atom_name(raw); integer && raw != 0) {
        // MAKEINTATOM(n): nothing is stored, the atom is the value.
        m.set_return(raw & 0xFFFF);
        return;
    }
    auto name = wide ? m.read_wide_string(m.arg_ptr(0))
                     : m.read_ansi_string(m.arg_ptr(0));
    if (name.is_err() || name.value().empty()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (auto integer = integer_atom_string(name.value())) {
        m.set_return(*integer);
        return;
    }
    const std::string key = ascii_to_upper(name.value());

    std::lock_guard guard(table.lock);
    auto found = table.by_name.find(key);
    if (found != table.by_name.end()) {
        ++table.refs[found->second];
        m.set_return(found->second);
        return;
    }
    if (table.next_atom == 0xFFFF) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        m.set_return(0);
        return;
    }
    const u16 atom = table.next_atom++;
    table.by_name[key] = atom;
    table.by_atom[atom] = name.value();
    table.refs[atom] = 1;
    m.set_return(atom);
}

void find_atom(Marshaler& m, AtomTable& table, bool wide) {
    const u64 raw = m.arg(0);
    if (auto integer = integer_atom_name(raw); integer && raw != 0) {
        m.set_return(raw & 0xFFFF);
        return;
    }
    auto name = wide ? m.read_wide_string(m.arg_ptr(0))
                     : m.read_ansi_string(m.arg_ptr(0));
    if (name.is_err() || name.value().empty()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (auto integer = integer_atom_string(name.value())) {
        m.set_return(*integer);
        return;
    }
    std::lock_guard guard(table.lock);
    auto found = table.by_name.find(ascii_to_upper(name.value()));
    if (found == table.by_name.end()) {
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(0);
        return;
    }
    m.set_return(found->second);
}

void delete_atom(Marshaler& m, AtomTable& table) {
    const auto atom = static_cast<u16>(m.arg(0) & 0xFFFF);
    if (atom < 0xC000) {  // integer atoms are never stored
        m.set_return(0);
        return;
    }
    std::lock_guard guard(table.lock);
    auto ref = table.refs.find(atom);
    if (ref == table.refs.end()) {
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(atom);
        return;
    }
    if (--ref->second == 0) {
        auto named = table.by_atom.find(atom);
        if (named != table.by_atom.end()) {
            std::string key(named->second);
            for (char& c : key) {
                c = static_cast<char>(
                    std::toupper(static_cast<unsigned char>(c)));
            }
            table.by_name.erase(key);
            table.by_atom.erase(named);
        }
        table.refs.erase(ref);
    }
    m.set_return(0);
}

void get_atom_name(Marshaler& m, AtomTable& table, bool wide) {
    const auto atom = static_cast<u16>(m.arg(0) & 0xFFFF);
    const GuestAddr buffer = m.arg_ptr(1);
    const auto buffer_chars = static_cast<u32>(m.arg(2));
    if (buffer == 0 || buffer_chars == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    std::string name;
    if (auto integer = integer_atom_name(atom); integer) {
        name = *integer;
    } else {
        std::lock_guard guard(table.lock);
        auto found = table.by_atom.find(atom);
        if (found == table.by_atom.end()) {
            set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
            m.set_return(0);
            return;
        }
        name = found->second;
    }

    // GetAtomName truncates rather than failing, and returns the number of
    // characters actually copied (excluding the terminator).
    const u32 copied = name.size() >= buffer_chars
                           ? buffer_chars - 1
                           : static_cast<u32>(name.size());
    if (wide) {
        for (u32 i = 0; i < copied; ++i) {
            (void)m.write_u16(buffer + i * 2,
                              static_cast<u8>(name[i]));
        }
        (void)m.write_u16(buffer + copied * 2, 0);
    } else {
        for (u32 i = 0; i < copied; ++i) {
            (void)m.write_u8(buffer + i, static_cast<u8>(name[i]));
        }
        (void)m.write_u8(buffer + copied, 0);
    }
    m.set_return(copied);
}

void kernel32_AddAtomA(Marshaler& m) { add_atom(m, local_atoms(), false); }
void kernel32_AddAtomW(Marshaler& m) { add_atom(m, local_atoms(), true); }
void kernel32_GlobalAddAtomA(Marshaler& m) { add_atom(m, global_atoms(), false); }
void kernel32_GlobalAddAtomW(Marshaler& m) { add_atom(m, global_atoms(), true); }
void kernel32_FindAtomA(Marshaler& m) { find_atom(m, local_atoms(), false); }
void kernel32_FindAtomW(Marshaler& m) { find_atom(m, local_atoms(), true); }
void kernel32_GlobalFindAtomA(Marshaler& m) { find_atom(m, global_atoms(), false); }
void kernel32_GlobalFindAtomW(Marshaler& m) { find_atom(m, global_atoms(), true); }
void kernel32_DeleteAtom(Marshaler& m) { delete_atom(m, local_atoms()); }
void kernel32_GlobalDeleteAtom(Marshaler& m) { delete_atom(m, global_atoms()); }
void kernel32_GetAtomNameA(Marshaler& m) { get_atom_name(m, local_atoms(), false); }
void kernel32_GetAtomNameW(Marshaler& m) { get_atom_name(m, local_atoms(), true); }
void kernel32_GlobalGetAtomNameA(Marshaler& m) { get_atom_name(m, global_atoms(), false); }
void kernel32_GlobalGetAtomNameW(Marshaler& m) { get_atom_name(m, global_atoms(), true); }

// BOOL InitAtomTable(DWORD nSize) -- the hash-bucket count is an internal
// detail of Vitreo's table, so there is nothing to size, but the call
// must succeed because guests treat failure as fatal.
void kernel32_InitAtomTable(Marshaler& m) {
    (void)m.arg(0);
    m.set_return(1);
}

// ---- BOOL IsDBCSLeadByteEx(UINT CodePage, BYTE TestChar) ----------------
//
// Vitreo's CRT and console run single-byte code pages (1252 and the
// OEM 437/850 family), where no byte is a lead byte. The DBCS code pages
// are reported rather than guessed at.
void kernel32_IsDBCSLeadByteEx(Marshaler& m) {
    const auto code_page = static_cast<u32>(m.arg(0));
    const auto test_char = static_cast<u8>(m.arg(1) & 0xFF);
    bool is_lead = false;
    switch (code_page) {
    case 932:  // Shift-JIS
        is_lead = (test_char >= 0x81 && test_char <= 0x9F) ||
                  (test_char >= 0xE0 && test_char <= 0xFC);
        break;
    case 936:  // GBK
    case 949:  // Korean
    case 950:  // Big5
        is_lead = test_char >= 0x81 && test_char <= 0xFE;
        break;
    default:
        is_lead = false;  // single-byte code page
        break;
    }
    m.set_return(is_lead ? 1u : 0u);
}

void kernel32_IsDBCSLeadByte(Marshaler& m) {
    (void)m.arg(0);
    m.set_return(0);  // ANSI code page is single-byte
}

// BOOL SetSystemPowerState(BOOL fSuspend, BOOL fForce)
// https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-setsystempowerstate
// Requires SE_SHUTDOWN_NAME. Vitreo does not grant that privilege, so the
// suspend/hibernate request fails without touching host power state.
void kernel32_SetSystemPowerState(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg(1);
    set_last_error(error_codes::ERROR_PRIVILEGE_NOT_HELD);
    m.set_return(0);
}

// BOOL GetNumaHighestNodeNumber(PULONG HighestNodeNumber)
// https://learn.microsoft.com/en-us/windows/win32/api/systemtopologyapi/nf-systemtopologyapi-getnumahighestnodenumber
// A single-node machine reports 0. The highest node number is not the
// node count.
void kernel32_GetNumaHighestNodeNumber(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(0);
    if (out == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    (void)m.write_u32(out, 0);
    m.set_return(1);
}

// RtlRestoreContext (Learn winnt.h): restore a CONTEXT, applying the
// STATUS_LONGJUMP / STATUS_UNWIND_CONSOLIDATE ExceptionRecord forms.
void kernel32_RtlRestoreContext(Marshaler& m, Kernel32ExtManager& mgr) {
    rtl_restore_context(m, mgr.module_manager());
}

constexpr ExportRow<Kernel32ExtManager> kAtomCommExports[] = {
    row<Kernel32ExtManager, kernel32_AddAtomA>("AddAtomA", 0, 4),
    row<Kernel32ExtManager, kernel32_AddAtomW>("AddAtomW", 0, 4),
    row<Kernel32ExtManager, kernel32_GlobalAddAtomA>("GlobalAddAtomA", 0, 4),
    row<Kernel32ExtManager, kernel32_GlobalAddAtomW>("GlobalAddAtomW", 0, 4),
    row<Kernel32ExtManager, kernel32_FindAtomA>("FindAtomA", 0, 4),
    row<Kernel32ExtManager, kernel32_FindAtomW>("FindAtomW", 0, 4),
    row<Kernel32ExtManager, kernel32_GlobalFindAtomA>("GlobalFindAtomA", 0, 4),
    row<Kernel32ExtManager, kernel32_GlobalFindAtomW>("GlobalFindAtomW", 0, 4),
    row<Kernel32ExtManager, kernel32_DeleteAtom>("DeleteAtom", 0, 4),
    row<Kernel32ExtManager, kernel32_GlobalDeleteAtom>("GlobalDeleteAtom", 0, 4),
    row<Kernel32ExtManager, kernel32_GetAtomNameA>("GetAtomNameA", 0, 12),
    row<Kernel32ExtManager, kernel32_GetAtomNameW>("GetAtomNameW", 0, 12),
    row<Kernel32ExtManager, kernel32_GlobalGetAtomNameA>("GlobalGetAtomNameA", 0, 12),
    row<Kernel32ExtManager, kernel32_GlobalGetAtomNameW>("GlobalGetAtomNameW", 0, 12),
    row<Kernel32ExtManager, kernel32_InitAtomTable>("InitAtomTable", 0, 4),
    row<Kernel32ExtManager, kernel32_IsDBCSLeadByteEx>("IsDBCSLeadByteEx", 0, 8),
    row<Kernel32ExtManager, kernel32_IsDBCSLeadByte>("IsDBCSLeadByte", 0, 4),
    // Communications family (comm_port.cpp; tools/oracle_probe/comm_probe).
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_ClearCommBreak>("ClearCommBreak", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetCommBreak>("SetCommBreak", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetCommMask>("GetCommMask", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetCommMask>("SetCommMask", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetCommProperties>("GetCommProperties", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetCommConfig>("GetCommConfig", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetCommConfig>("SetCommConfig", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetupComm>("SetupComm", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_TransmitCommChar>("TransmitCommChar", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WaitCommEvent>("WaitCommEvent", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetDefaultCommConfigA>("GetDefaultCommConfigA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetDefaultCommConfigW>("GetDefaultCommConfigW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetDefaultCommConfigA>("SetDefaultCommConfigA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetDefaultCommConfigW>("SetDefaultCommConfigW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetCommPorts>("GetCommPorts", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_OpenCommPort>("OpenCommPort", 0, 12),
    // CreateActCtxA/W (1 arg), ActivateActCtx (2), DeactivateActCtx (2),
    // ReleaseActCtx (1), GetCurrentActCtx (1). kernel32.dll since XP.
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateActCtxA>("CreateActCtxA", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateActCtxW>("CreateActCtxW", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_ActivateActCtx>("ActivateActCtx", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_DeactivateActCtx>("DeactivateActCtx", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_ReleaseActCtx>("ReleaseActCtx", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetCurrentActCtx>("GetCurrentActCtx", 0, 4),
    // AddRefActCtx (1), FindActCtxSectionStringA/W (5), QueryActCtxW (7).
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_AddRefActCtx>("AddRefActCtx", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindActCtxSectionStringA>("FindActCtxSectionStringA", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindActCtxSectionStringW>("FindActCtxSectionStringW", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_QueryActCtxW>("QueryActCtxW", 0, 28),
    // BOOL CancelSynchronousIo(HANDLE hThread)
    // https://learn.microsoft.com/en-us/windows/win32/fileio/cancelsynchronousio-func
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CancelSynchronousIo>("CancelSynchronousIo", 0, 4),
    row<Kernel32ExtManager, kernel32_SetSystemPowerState>("SetSystemPowerState", 0, 8),
    row<Kernel32ExtManager, kernel32_GetNumaHighestNodeNumber>("GetNumaHighestNodeNumber", 0, 4),
    row<Kernel32ExtManager, kernel32_RtlRestoreContext>("RtlRestoreContext", 0, 0),
    // The ANSI volume-name exports (kernel32.dll only; kernelbase has the W
    // forms). Appended so every earlier thunk keeps its slot.
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetVolumeNameForVolumeMountPointA>("GetVolumeNameForVolumeMountPointA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetVolumePathNamesForVolumeNameA>("GetVolumePathNamesForVolumeNameA", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindFirstVolumeA>("FindFirstVolumeA", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindNextVolumeA>("FindNextVolumeA", 0, 12),
};

}  // namespace


std::optional<u16> global_atom_add(std::string_view utf8_name) {
    if (utf8_name.empty()) return std::nullopt;
    if (auto v = integer_atom_string(utf8_name)) return v;
    AtomTable& table = global_atoms();
    const std::string key = ascii_to_upper(std::string(utf8_name));
    std::lock_guard guard(table.lock);
    if (auto found = table.by_name.find(key); found != table.by_name.end()) {
        ++table.refs[found->second];
        return found->second;
    }
    if (table.next_atom == 0xFFFF) return std::nullopt;
    const u16 atom = table.next_atom++;
    table.by_name[key] = atom;
    table.by_atom[atom] = std::string(utf8_name);
    table.refs[atom] = 1;
    return atom;
}

std::optional<u16> global_atom_find(std::string_view utf8_name) {
    if (utf8_name.empty()) return std::nullopt;
    if (auto v = integer_atom_string(utf8_name)) return v;
    AtomTable& table = global_atoms();
    std::lock_guard guard(table.lock);
    if (auto found = table.by_name.find(ascii_to_upper(std::string(utf8_name))); found != table.by_name.end())
        return found->second;
    return std::nullopt;
}

std::optional<std::string> global_atom_name(u16 atom) {
    if (atom < 0xC000) return std::nullopt;
    AtomTable& table = global_atoms();
    std::lock_guard guard(table.lock);
    if (auto found = table.by_atom.find(atom); found != table.by_atom.end()) return found->second;
    return std::nullopt;
}

void append_atom_comm_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    (void)local_atoms();
    (void)global_atoms();
    append_rows(exports, kAtomCommExports, mgr);
}

} // namespace vitreo::winapi::kernel32
