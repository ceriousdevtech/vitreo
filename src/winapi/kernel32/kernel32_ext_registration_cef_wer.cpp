// SPDX-License-Identifier: LGPL-2.1-only

/// @file kernel32_ext_registration_cef_wer.cpp
/// @brief Extended kernel32 export table, part 8 of 9: process-query exports and the Wer* family.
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
#include "winapi/core/guest_text.hpp"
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

#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <optional>
#include <string>
#include <vector>
#include <unistd.h>
#include <vitreo/hresult.hpp>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline kernel32 {

namespace {
std::mutex g_wer_metadata_mu;
std::unordered_map<std::string, std::string> g_wer_custom_metadata;

// The process's WER registrations (werapi.h: WerSetFlags, WerRegisterFile,
// WerRegister[Excluded]MemoryBlock, WerRegisterAppLocalDump). Windows keeps
// them in the process for the error reporter to read after a fault; Vitreo
// has no error reporter (WerReport* fail E_NOTIMPL), so they are held here
// and only read back through WerGetFlags. Contract measured by
// m1e_kernel32_probe (wer* rows).
constexpr u32 kWerMaxRegisteredEntries = 512;    // WER_MAX_REGISTERED_ENTRIES
constexpr u32 kWerMaxMemoryBlockSize = 0x10000;  // WER_MAX_MEMORY_BLOCK_SIZE
constexpr u32 kWerMaxLocalDumpSubpath = 64;      // measured: 63 ok, 64 E_INVALIDARG
constexpr u32 kHrInvalidArg = 0x80070057u;
constexpr u32 kHrNotFound = 0x80070490u;         // HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
constexpr u32 kHrInsufficientBuffer = 0x8007007Au;
constexpr u32 kHrFilenameExcedRange = 0x800700CEu;
constexpr u32 kWerMaxRuntimeExceptionModules = 16;  // WER_MAX_REGISTERED_RUNTIME_EXCEPTION_MODULES

struct WerRegistrations {
    std::mutex mu;
    bool flags_set = false;
    u32 flags = 0;
    std::vector<std::u16string> files;            // case-folded keys
    std::vector<std::pair<GuestAddr, u32>> blocks;
    std::vector<std::pair<GuestAddr, u32>> excluded;
    bool local_dump_set = false;
    std::u16string local_dump;
    std::vector<std::pair<std::u16string, GuestAddr>> runtime_modules;  // (case-folded DLL, context)
};
WerRegistrations& wer_state() {
    static WerRegistrations* const state = new WerRegistrations;
    return *state;
}

/// Registered file names compare case-insensitively: registering
/// "m1e_A.TXT" after "m1e_a.txt" replaces it (werregfile/werunregfile rows).
std::u16string fold_case(std::u16string s) {
    for (auto& c : s) c = static_cast<char16_t>(rtl_upcase(c));
    return s;
}

void wer_register_block(Marshaler& m, bool excluded) {
    const GuestAddr address = m.arg_ptr(0);
    const u32 size = static_cast<u32>(m.arg(1));
    // NULL, zero size and (for blocks to include) more than 64 KiB are
    // E_INVALIDARG; one address registers once (a second call replaces it).
    if (address == 0 || size == 0 || (!excluded && size > kWerMaxMemoryBlockSize)) {
        m.set_return(kHrInvalidArg);
        return;
    }
    auto& st = wer_state();
    std::lock_guard lock(st.mu);
    auto& list = excluded ? st.excluded : st.blocks;
    for (auto& entry : list) {
        if (entry.first == address) {
            entry.second = size;
            m.set_return(0);
            return;
        }
    }
    if (list.size() >= kWerMaxRegisteredEntries) {
        m.set_return(kHrInsufficientBuffer);
        return;
    }
    list.emplace_back(address, size);
    m.set_return(0);
}

void wer_unregister_block(Marshaler& m, bool excluded) {
    const GuestAddr address = m.arg_ptr(0);
    if (address == 0) {
        m.set_return(kHrInvalidArg);
        return;
    }
    auto& st = wer_state();
    std::lock_guard lock(st.mu);
    auto& list = excluded ? st.excluded : st.blocks;
    for (auto it = list.begin(); it != list.end(); ++it) {
        if (it->first == address) {
            list.erase(it);
            m.set_return(0);
            return;
        }
    }
    m.set_return(kHrNotFound);
}

void k32ext_GetThreadPriorityBoost(Marshaler& m) {
    (void)m.arg(0);
    GuestAddr disable_boost_ptr = m.arg_ptr(1);
    if (disable_boost_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    (void)m.memory().write_u32(disable_boost_ptr, 0);
    m.set_return(1);
}

void k32ext_SetThreadPriorityBoost(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg(1);
    m.set_return(1);
}

// Learn processthreadsapi: BOOL SetProcessPriorityBoost(HANDLE, BOOL)
void k32ext_SetProcessPriorityBoost(Marshaler& m) {
    if (m.arg(0) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    (void)m.arg(1);
    m.set_return(1);
}

// kernel32 forwards the Rtl* function-table APIs to ntdll on Windows, and
// coreclr imports them FROM KERNEL32 -- registering them only in ntdll
// left the kernel32 import resolving to the missing-export stub. Same
// registry as the ntdll copies (ModuleManager), which is where the
// unwinder looks.
void k32ext_RtlAddFunctionTable(Marshaler& m, Kernel32ExtManager& mgr) {
    const GuestAddr table = m.arg_ptr(0);
    const u32 count = static_cast<u32>(m.arg(1));
    const GuestAddr base = static_cast<GuestAddr>(m.arg(2));
    auto* modules = mgr.module_manager();
    if (modules == nullptr) { m.set_return(0); return; }
    m.set_return(
        modules->add_dynamic_function_table(table, count, base) ? 1u : 0u);
}

void k32ext_RtlInstallFunctionTableCallback(Marshaler& m, Kernel32ExtManager& mgr) {
    const GuestAddr identifier = static_cast<GuestAddr>(m.arg(0));
    const GuestAddr base = static_cast<GuestAddr>(m.arg(1));
    const u32 length = static_cast<u32>(m.arg(2));
    const GuestAddr callback = m.arg_ptr(3);
    const GuestAddr context = m.arg_ptr(4);
    (void)m.arg_ptr(5);  // OutOfProcessCallbackDll: no such consumer
    auto* modules = mgr.module_manager();
    if (modules == nullptr) { m.set_return(0); return; }
    const bool ok = modules->add_dynamic_function_table_callback(
        identifier, base, length, callback, context);
    VITREO_TRACE("[seh] RtlInstallFunctionTableCallback(id=0x%llx "
                 "base=0x%llx len=0x%x) -> %d\n",
                 static_cast<unsigned long long>(identifier),
                 static_cast<unsigned long long>(base), length,
                 ok ? 1 : 0);
    m.set_return(ok ? 1u : 0u);
}

void k32ext_RtlDeleteFunctionTable(Marshaler& m, Kernel32ExtManager& mgr) {
    auto* modules = mgr.module_manager();
    if (modules == nullptr) { m.set_return(0); return; }
    m.set_return(modules->remove_dynamic_function_table(
        static_cast<GuestAddr>(m.arg(0))) ? 1u : 0u);
}

void k32ext_Wow64GetThreadContext(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg_ptr(1);
    set_last_error(error_codes::ERROR_INVALID_PARAMETER);
    m.set_return(0);
}

// BOOL QueryFullProcessImageNameW(HANDLE, DWORD dwFlags, LPWSTR, PDWORD lpdwSize)
void k32ext_QueryFullProcessImageNameW(Marshaler& m, Kernel32ExtManager& mgr) {
    Handle process_handle = static_cast<Handle>(m.arg(0));
    (void)m.arg(1);              // dwFlags  (0 = win32 path, 1 = native)
    GuestAddr buf_ptr = m.arg_ptr(2);
    GuestAddr size_ptr = m.arg_ptr(3);
    if (buf_ptr == 0 || size_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    auto cap_res = m.read_u32(size_ptr);
    u32 cap_chars = cap_res.is_ok() ? cap_res.value() : 0u;
    if (cap_chars == 0) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    auto path = mgr.process_image_path(process_handle);
    if (!path) {
        ipc::ipc_log(
            "QueryFullProcessImageNameW h=0x%x -> INVALID_HANDLE",
            static_cast<unsigned>(process_handle));
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const u32 len = static_cast<u32>(path->size());
    if (len >= cap_chars) {
        (void)m.memory().write_u32(size_ptr, len + 1);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    (void)m.write_wide_string(buf_ptr, *path);
    (void)m.memory().write_u32(size_ptr, len);
    ipc::ipc_log(
        "QueryFullProcessImageNameW h=0x%x -> '%s'",
        static_cast<unsigned>(process_handle), path->c_str());
    m.set_return(1);
}

// BOOL QueryFullProcessImageNameA -- same, ANSI buffer.
void k32ext_QueryFullProcessImageNameA(Marshaler& m, Kernel32ExtManager& mgr) {
    Handle process_handle = static_cast<Handle>(m.arg(0));
    (void)m.arg(1);
    GuestAddr buf_ptr = m.arg_ptr(2);
    GuestAddr size_ptr = m.arg_ptr(3);
    if (buf_ptr == 0 || size_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    auto cap_res = m.read_u32(size_ptr);
    u32 cap_chars = cap_res.is_ok() ? cap_res.value() : 0u;
    if (cap_chars == 0) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    auto path = mgr.process_image_path(process_handle);
    if (!path) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const u32 len = static_cast<u32>(path->size());
    if (len >= cap_chars) {
        (void)m.memory().write_u32(size_ptr, len + 1);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    (void)m.write_ansi_string(buf_ptr, *path);
    (void)m.memory().write_u32(size_ptr, len);
    VITREO_TRACE("[k32ext] QueryFullProcessImageNameA(handle=0x%x) -> '%s' (%u chars)\n",
                 process_handle, path->c_str(), len);
    m.set_return(1);
}

// BOOL QuirkIsEnabled(REFGUID quirk)
// Returns FALSE for unknown quirks (no quirk catalog on this host).
void k32ext_QuirkIsEnabled(Marshaler& m) {
    (void)m.arg_ptr(0);
    m.set_return(0);
}

// HRESULT WerRegisterCustomMetadata(PCWSTR key, PCWSTR value)
// https://learn.microsoft.com/en-us/windows/win32/api/werapi/nf-werapi-werregistercustommetadata
void k32ext_WerRegisterCustomMetadata(Marshaler& m) {
    using hresult::E_INVALIDARG;
    const GuestAddr key_ptr = m.arg_ptr(0);
    const GuestAddr value_ptr = m.arg_ptr(1);
    if (key_ptr == 0 || value_ptr == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    auto key = m.read_wide_string(key_ptr, 65);
    auto value = m.read_wide_string(value_ptr, 129);
    if (key.is_err() || value.is_err() ||
        key.value().empty() || key.value().size() > 64 ||
        value.value().size() > 128) {
        m.set_return(E_INVALIDARG);
        return;
    }
    for (unsigned char ch : value.value()) {
        if (ch < 0x20 || ch > 0x7E) {
            m.set_return(E_INVALIDARG);
            return;
        }
    }
    {
        std::lock_guard lock(g_wer_metadata_mu);
        g_wer_custom_metadata[key.value()] = value.value();
    }
    m.set_return(0); // S_OK
}

// HRESULT WerUnregisterCustomMetadata(PCWSTR key)
void k32ext_WerUnregisterCustomMetadata(Marshaler& m) {
    using hresult::E_INVALIDARG;
    constexpr u32 WER_E_NOT_FOUND = 0x80070002u;
    const GuestAddr key_ptr = m.arg_ptr(0);
    if (key_ptr == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    auto key = m.read_wide_string(key_ptr, 65);
    if (key.is_err()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    {
        std::lock_guard lock(g_wer_metadata_mu);
        if (g_wer_custom_metadata.erase(key.value()) == 0) {
            m.set_return(WER_E_NOT_FOUND);
            return;
        }
    }
    m.set_return(0);
}

/// The case-folded DLL name argument of the runtime-exception-module pair;
/// nullopt for NULL or unreadable. Needs an oracle row: Learn does not state
/// the NULL / length / case rules; NULL is taken as E_INVALIDARG and names
/// compare case-insensitively, as WerRegisterFile's do.
std::optional<std::u16string> wer_runtime_module_name(Marshaler& m) {
    const GuestAddr dll = m.arg_ptr(0);
    if (dll == 0) return std::nullopt;
    auto name = guest_text::read_u16z(m.memory(), dll, 32767, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
    if (!name) return std::nullopt;
    return fold_case(std::move(*name));
}

// HRESULT WerRegisterRuntimeExceptionModule(PCWSTR pwszOutOfProcessCallbackDll, PVOID pContext)
// https://learn.microsoft.com/en-us/windows/win32/api/werapi/nf-werapi-werregisterruntimeexceptionmodule
// Up to WER_MAX_REGISTERED_RUNTIME_EXCEPTION_MODULES registrations; one
// more is HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER). The registration
// is process state only: Vitreo has no WER service, so the module is never
// loaded and its OutOfProcessExceptionEvent* callbacks are never called,
// as on Windows with error reporting disabled. Needs an oracle row: Learn
// is silent on registering the same (DLL, context) twice; each call is kept
// as its own entry and one Unregister removes one.
void k32ext_WerRegisterRuntimeExceptionModule(Marshaler& m) {
    auto name = wer_runtime_module_name(m);
    if (!name) {
        m.set_return(kHrInvalidArg);
        return;
    }
    const GuestAddr context = m.arg_ptr(1);
    auto& st = wer_state();
    std::lock_guard lock(st.mu);
    if (st.runtime_modules.size() >= kWerMaxRuntimeExceptionModules) {
        m.set_return(kHrInsufficientBuffer);
        return;
    }
    st.runtime_modules.emplace_back(std::move(*name), context);
    m.set_return(0);
}

// HRESULT WerUnregisterRuntimeExceptionModule(PCWSTR pwszOutOfProcessCallbackDll, PVOID pContext)
// https://learn.microsoft.com/en-us/windows/win32/api/werapi/nf-werapi-werunregisterruntimeexceptionmodule
// A (DLL, context) pair that is not registered is WER_E_NOT_FOUND.
void k32ext_WerUnregisterRuntimeExceptionModule(Marshaler& m) {
    auto name = wer_runtime_module_name(m);
    if (!name) {
        m.set_return(kHrInvalidArg);
        return;
    }
    const GuestAddr context = m.arg_ptr(1);
    auto& st = wer_state();
    std::lock_guard lock(st.mu);
    auto& list = st.runtime_modules;
    for (auto it = list.begin(); it != list.end(); ++it) {
        if (it->first == *name && it->second == context) {
            list.erase(it);
            m.set_return(0);
            return;
        }
    }
    m.set_return(kHrNotFound);  // WER_E_NOT_FOUND
}

// HRESULT WerSetFlags(DWORD dwFlags): any value is accepted and read
// back by WerGetFlags (wersetflags rows).
void k32ext_WerSetFlags(Marshaler& m) {
    const u32 flags = static_cast<u32>(m.arg(0));
    auto& st = wer_state();
    std::lock_guard lock(st.mu);
    st.flags = flags;
    st.flags_set = true;
    m.set_return(0);
}

// HRESULT WerGetFlags(HANDLE hProcess, PDWORD pdwFlags)
// NULL process or output: E_INVALIDARG. The handle needs
// PROCESS_VM_READ (a QUERY_LIMITED handle is E_ACCESSDENIED, last error
// 5); an invalid one is HRESULT_FROM_NT(STATUS_INVALID_HANDLE) on x86 and
// HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE) on x64, last error 6 on both.
// Before any WerSetFlags: HRESULT_FROM_WIN32(ERROR_NOT_FOUND), output
// untouched.
void k32ext_WerGetFlags(Marshaler& m, Kernel32ExtManager& mgr) {
    const u64 process = m.arg(0);
    const GuestAddr out = m.arg_ptr(1);
    if (process == 0 || out == 0) {
        m.set_return(kHrInvalidArg);
        return;
    }
    bool other = false;
    const u32 error = mgr.query_process_access(process, true, other);
    if (error == error_codes::ERROR_INVALID_HANDLE) {
        set_last_error(error);
        m.set_return(m.cpu_is_64bit() ? 0x80070006u : 0xD0000008u);
        return;
    }
    if (error != 0) {
        set_last_error(error);
        m.set_return(hresult_from_win32(error));
        return;
    }
    if (other) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!WerGetFlags: "
                                 "another process's WER flags\n");
        });
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(0x80070005u);
        return;
    }
    auto& st = wer_state();
    std::lock_guard lock(st.mu);
    if (!st.flags_set) {
        m.set_return(kHrNotFound);
        return;
    }
    if (m.memory().write_u32(out, st.flags).is_err()) {
        m.set_return(kHrInvalidArg);
        return;
    }
    m.set_return(0);
}

// HRESULT WerRegisterFile(PCWSTR pwzFile, WER_REGISTER_FILE_TYPE regFileType,
//                         DWORD dwFlags)
// regFileType WerRegFileTypeUserDocument (1) or WerRegFileTypeOther (2);
// dwFlags WER_FILE_DELETE_WHEN_DONE | WER_FILE_ANONYMOUS_DATA; NULL is
// E_INVALIDARG; a name of MAX_PATH units or more is
// HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE); relative and empty
// names are accepted; the 513th distinct name is
// HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER).
void k32ext_WerRegisterFile(Marshaler& m) {
    const GuestAddr path = m.arg_ptr(0);
    const u32 type = static_cast<u32>(m.arg(1));
    const u32 flags = static_cast<u32>(m.arg(2));
    if (path == 0 || (type != 1 && type != 2) || (flags & ~3u) != 0) {
        m.set_return(kHrInvalidArg);
        return;
    }
    auto name = guest_text::read_u16z(m.memory(), path, 259, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
    if (!name) {
        m.set_return(kHrFilenameExcedRange);
        return;
    }
    const std::u16string key = fold_case(*name);
    auto& st = wer_state();
    std::lock_guard lock(st.mu);
    for (const auto& f : st.files) {
        if (f == key) {
            m.set_return(0);
            return;
        }
    }
    if (st.files.size() >= kWerMaxRegisteredEntries) {
        m.set_return(kHrInsufficientBuffer);
        return;
    }
    st.files.push_back(key);
    m.set_return(0);
}

// HRESULT WerUnregisterFile(PCWSTR pwzFilePath): NULL E_INVALIDARG, a
// name not registered HRESULT_FROM_WIN32(ERROR_NOT_FOUND).
void k32ext_WerUnregisterFile(Marshaler& m) {
    const GuestAddr path = m.arg_ptr(0);
    if (path == 0) {
        m.set_return(kHrInvalidArg);
        return;
    }
    auto name = guest_text::read_u16z(m.memory(), path, 0x7FFF, guest_text::OnFault::Fail, guest_text::OnCap::Fail);
    auto& st = wer_state();
    std::lock_guard lock(st.mu);
    if (name) {
        const std::u16string key = fold_case(*name);
        for (auto it = st.files.begin(); it != st.files.end(); ++it) {
            if (*it == key) {
                st.files.erase(it);
                m.set_return(0);
                return;
            }
        }
    }
    m.set_return(kHrNotFound);
}

// HRESULT WerRegisterMemoryBlock(PVOID pvAddress, DWORD dwSize) and
// WerRegisterExcludedMemoryBlock(const void*, DWORD): two separate
// lists keyed by address (wermemcross row); the excluded list has no
// size cap.
void k32ext_WerRegisterMemoryBlock(Marshaler& m) { wer_register_block(m, false); }

void k32ext_WerUnregisterMemoryBlock(Marshaler& m) { wer_unregister_block(m, false); }

void k32ext_WerRegisterExcludedMemoryBlock(Marshaler& m) { wer_register_block(m, true); }

void k32ext_WerUnregisterExcludedMemoryBlock(Marshaler& m) { wer_unregister_block(m, true); }

// HRESULT WerRegisterAppLocalDump(PCWSTR localAppDataRelativePath)
// A sub-path of fewer than 64 units without ".." anywhere in it; one
// registration per process, a second call replaces it. (NULL faults on
// Windows; here it is E_INVALIDARG.)
void k32ext_WerRegisterAppLocalDump(Marshaler& m) {
    const GuestAddr path = m.arg_ptr(0);
    auto name = guest_text::read_u16z(m.memory(), path, kWerMaxLocalDumpSubpath - 1, guest_text::OnFault::Fail,
                                      guest_text::OnCap::Fail);
    if (!name || name->find(u"..") != std::u16string::npos) {
        m.set_return(kHrInvalidArg);
        return;
    }
    auto& st = wer_state();
    std::lock_guard lock(st.mu);
    st.local_dump = *name;
    st.local_dump_set = true;
    m.set_return(0);
}

// HRESULT WerUnregisterAppLocalDump(void): S_OK, registered or not.
void k32ext_WerUnregisterAppLocalDump(Marshaler& m) {
    auto& st = wer_state();
    std::lock_guard lock(st.mu);
    st.local_dump.clear();
    st.local_dump_set = false;
    m.set_return(0);
}

// WerReport* (ext-ms-win-wer-reporting): report creation/submit is not
// hosted on macOS -- fail loudly with E_NOTIMPL rather than fake a handle.
void wer_report_notimpl(Marshaler& m, const char* api) {
    static std::once_flag once;
    std::call_once(once, [api] {
        std::fprintf(stderr,
                     "[vitreo] UNIMPLEMENTED kernel32!%s: WER report "
                     "submission is not available on this host\n",
                     api);
    });
    m.set_return(0x80004001u); // E_NOTIMPL
}

void k32ext_WerReportCreate(Marshaler& m) {
    (void)m.arg_ptr(0); (void)m.arg(1); (void)m.arg_ptr(2);
    (void)m.arg_ptr(3);
    wer_report_notimpl(m, "WerReportCreate");
}

void k32ext_WerReportSetParameter(Marshaler& m) {
    (void)m.arg_ptr(0); (void)m.arg(1); (void)m.arg_ptr(2);
    (void)m.arg_ptr(3);
    wer_report_notimpl(m, "WerReportSetParameter");
}

void k32ext_WerReportAddDump(Marshaler& m) {
    (void)m.arg_ptr(0); (void)m.arg_ptr(1); (void)m.arg(2);
    (void)m.arg_ptr(3); (void)m.arg_ptr(4); (void)m.arg(5);
    (void)m.arg_ptr(6); (void)m.arg_ptr(7); (void)m.arg(8);
    wer_report_notimpl(m, "WerReportAddDump");
}

void k32ext_WerReportSubmit(Marshaler& m) {
    (void)m.arg_ptr(0); (void)m.arg(1); (void)m.arg(2);
    (void)m.arg_ptr(3);
    wer_report_notimpl(m, "WerReportSubmit");
}

void k32ext_WerReportCloseHandle(Marshaler& m) {
    (void)m.arg_ptr(0);
    wer_report_notimpl(m, "WerReportCloseHandle");
}

// BOOL GetMachineTypeAttributes(USHORT Machine, MACHINE_ATTRIBUTES* MachineAttributes)
// Win11 24H2. Report USER_ENABLED for IMAGE_FILE_MACHINE_AMD64 and the
// current process machine (i386).
void k32ext_GetMachineTypeAttributes(Marshaler& m) {
    u32 machine = static_cast<u32>(m.arg(0)) & 0xFFFFu;
    GuestAddr out = m.arg_ptr(1);
    if (out == 0) {
        m.set_return(0x80070057u); // E_INVALIDARG
        return;
    }
    // MACHINE_ATTRIBUTES bits: UserEnabled=1, KernelEnabled=2, Wow64Container=4
    u32 attrs = 0;
    if (machine == 0x014C /* IMAGE_FILE_MACHINE_I386  */ ||
        machine == 0x8664 /* IMAGE_FILE_MACHINE_AMD64 */) {
        attrs = 1;
    }
    (void)m.memory().write_u32(out, attrs);
    m.set_return(0); // S_OK
}

// BOOL GetProcessUserModeExceptionPolicy(LPDWORD lpFlags)
// BOOL SetProcessUserModeExceptionPolicy(DWORD dwFlags)
// Win7+ legacy: report no policy bits, allow set.
void k32ext_GetProcessUserModeExceptionPolicy(Marshaler& m) {
    GuestAddr out = m.arg_ptr(0);
    if (out != 0) (void)m.memory().write_u32(out, 0);
    m.set_return(1);
}

void k32ext_SetProcessUserModeExceptionPolicy(Marshaler& m) {
    (void)m.arg(0);
    m.set_return(1);
}

// Registration order matters (thunk addresses follow it): rows are
// in the order the exports were pushed.
constexpr ExportRow<Kernel32ExtManager> kCefWerExports[] = {
    row<Kernel32ExtManager, k32ext_GetThreadPriorityBoost>("GetThreadPriorityBoost", 0, 8),
    row<Kernel32ExtManager, k32ext_SetThreadPriorityBoost>("SetThreadPriorityBoost", 0, 8),
    row<Kernel32ExtManager, k32ext_SetProcessPriorityBoost>("SetProcessPriorityBoost", 0, 8),
    row<Kernel32ExtManager, k32ext_RtlAddFunctionTable>("RtlAddFunctionTable", 0, 12),
    row<Kernel32ExtManager, k32ext_RtlInstallFunctionTableCallback>("RtlInstallFunctionTableCallback", 0, 24),
    row<Kernel32ExtManager, k32ext_RtlDeleteFunctionTable>("RtlDeleteFunctionTable", 0, 4),
    row<Kernel32ExtManager, k32ext_Wow64GetThreadContext>("Wow64GetThreadContext", 0, 8),
    // SetDllDirectoryW(LPCWSTR)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetDllDirectoryW>("SetDllDirectoryW", 0, 4),
    row<Kernel32ExtManager, k32ext_QueryFullProcessImageNameW>("QueryFullProcessImageNameW", 0, 16),
    row<Kernel32ExtManager, k32ext_QueryFullProcessImageNameA>("QueryFullProcessImageNameA", 0, 16),
    row<Kernel32ExtManager, k32ext_QuirkIsEnabled>("QuirkIsEnabled", 0, 4),
    row<Kernel32ExtManager, k32ext_WerRegisterCustomMetadata>("WerRegisterCustomMetadata", 0, 8),
    row<Kernel32ExtManager, k32ext_WerUnregisterCustomMetadata>("WerUnregisterCustomMetadata", 0, 4),
    row<Kernel32ExtManager, k32ext_WerRegisterRuntimeExceptionModule>("WerRegisterRuntimeExceptionModule", 0, 8),
    row<Kernel32ExtManager, k32ext_WerUnregisterRuntimeExceptionModule>("WerUnregisterRuntimeExceptionModule", 0, 8),
    row<Kernel32ExtManager, k32ext_WerSetFlags>("WerSetFlags", 0, 4),
    row<Kernel32ExtManager, k32ext_WerGetFlags>("WerGetFlags", 0, 8),
    row<Kernel32ExtManager, k32ext_WerRegisterFile>("WerRegisterFile", 0, 12),
    row<Kernel32ExtManager, k32ext_WerUnregisterFile>("WerUnregisterFile", 0, 4),
    row<Kernel32ExtManager, k32ext_WerRegisterMemoryBlock>("WerRegisterMemoryBlock", 0, 8),
    row<Kernel32ExtManager, k32ext_WerUnregisterMemoryBlock>("WerUnregisterMemoryBlock", 0, 4),
    row<Kernel32ExtManager, k32ext_WerRegisterExcludedMemoryBlock>("WerRegisterExcludedMemoryBlock", 0, 8),
    row<Kernel32ExtManager, k32ext_WerUnregisterExcludedMemoryBlock>("WerUnregisterExcludedMemoryBlock", 0, 4),
    row<Kernel32ExtManager, k32ext_WerRegisterAppLocalDump>("WerRegisterAppLocalDump", 0, 4),
    row<Kernel32ExtManager, k32ext_WerUnregisterAppLocalDump>("WerUnregisterAppLocalDump", 0, 0),
    row<Kernel32ExtManager, k32ext_WerReportCreate>("WerReportCreate", 0, 16),
    row<Kernel32ExtManager, k32ext_WerReportSetParameter>("WerReportSetParameter", 0, 16),
    row<Kernel32ExtManager, k32ext_WerReportAddDump>("WerReportAddDump", 0, 36),
    row<Kernel32ExtManager, k32ext_WerReportSubmit>("WerReportSubmit", 0, 16),
    row<Kernel32ExtManager, k32ext_WerReportCloseHandle>("WerReportCloseHandle", 0, 4),
    row<Kernel32ExtManager, k32ext_GetMachineTypeAttributes>("GetMachineTypeAttributes", 0, 8),
    // IsValidLocaleName: kernel32/locale/nls_api.cpp (locale database).
    // HRESULT SetThreadDescription(HANDLE hThread, PCWSTR lpThreadDescription)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetThreadDescription>("SetThreadDescription", 0, 8),
    // HRESULT GetThreadDescription(HANDLE hThread, PWSTR* ppszThreadDescription)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetThreadDescription>("GetThreadDescription", 0, 8),
    row<Kernel32ExtManager, k32ext_GetProcessUserModeExceptionPolicy>("GetProcessUserModeExceptionPolicy", 0, 4),
    row<Kernel32ExtManager, k32ext_SetProcessUserModeExceptionPolicy>("SetProcessUserModeExceptionPolicy", 0, 4),
};
} // namespace

void append_cef_wer_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    // ------------------------------------------------------------------------
    // Process-query and Wer* exports: previously stubbed with fail-thunks
    // ------------------------------------------------------------------------

    append_rows(exports, kCefWerExports, mgr);
}

} // namespace vitreo::winapi::kernel32
