// SPDX-License-Identifier: LGPL-2.1-only

/// @file nt_debug_services.cpp
/// @brief NtOpenSection, NtSetInformationProcess, NtCreateDebugObject and
/// NtRaiseHardError, and the debug classes of NtQueryInformationProcess.
///
/// Every status below is measured on Windows 11 10.0.26200, x64 and WoW64, by
/// tools/oracle_probe/nt_debug_services_probe.c (recordings
/// nt_debug_services_probe{64,32}.expected); the comments name the probe
/// line. Learn documents the parameters of ZwOpenSection and
/// NtQueryInformationProcess and lists no statuses.

#include "winapi/system/ntdll/object/object_namespace.hpp"
#include "winapi/system/ntdll/nt_debug_services.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/object/object_attributes.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/nt_event.hpp"
#include "winapi/system/ntdll/ntdll.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"

#include <atomic>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace {

#include "winapi/system/ntdll/nt_info_class_status_generated.inc"

constexpr u32 kSuccess = 0x00000000u;
constexpr u32 kDatatypeMisalignment = 0x80000002u;
constexpr u32 kNotImplemented = 0xC0000002u;
constexpr u32 kInvalidInfoClass = 0xC0000003u;
constexpr u32 kInfoLengthMismatch = 0xC0000004u;
constexpr u32 kAccessViolation = 0xC0000005u;
constexpr u32 kInvalidHandle = 0xC0000008u;
constexpr u32 kInvalidParameter = 0xC000000Du;
constexpr u32 kAccessDenied = 0xC0000022u;
constexpr u32 kObjectTypeMismatch = 0xC0000024u;
constexpr u32 kObjectNameInvalid = 0xC0000033u;
constexpr u32 kObjectNameNotFound = 0xC0000034u;
constexpr u32 kObjectPathNotFound = 0xC000003Au;
constexpr u32 kObjectPathSyntaxBad = 0xC000003Bu;
constexpr u32 kInvalidParameter2 = 0xC00000F0u;
constexpr u32 kInvalidParameter4 = 0xC00000F2u;
constexpr u32 kPortNotSet = 0xC0000353u;

constexpr u32 kGenericRead = 0x80000000u;
constexpr u32 kGenericWrite = 0x40000000u;
constexpr u32 kGenericExecute = 0x20000000u;
constexpr u32 kGenericAll = 0x10000000u;
constexpr u32 kMaximumAllowed = 0x02000000u;

constexpr u32 kObjInherit = 0x00000002u;
constexpr u32 kObjCaseInsensitive = 0x00000040u;
// OBJ_VALID_ATTRIBUTES (ntdef.h); "section invalid_attributes".
constexpr u32 kObjValidAttributes = 0x00001FF2u;

constexpr u32 kSectionAllAccess = 0x000F001Fu;
// What MAXIMUM_ALLOWED grants on a \KnownDlls section, and the most any
// request for one is given ("known ... access=2000000 / access=0f001f").
constexpr u32 kKnownDllMaximumAccess = 0x0002000Fu;

constexpr u32 kDebugAllAccess = 0x001F000Fu;

constexpr u32 kSecImage = 0x01000000u;
constexpr u32 kPageReadonly = 0x02u;

std::atomic<u32> g_debug_flags{1};  // ProcessDebugFlags: 1 = debug inherit
HardErrorModeHooks g_hard_error_hooks;
ProcessAffinityHooks g_affinity_hooks;

void report_unimplemented(std::atomic<bool>& reported, const char* what) {
    if (!reported.exchange(true)) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!%s\n", what);
    }
}

bool writable(Marshaler& m, GuestAddr addr, usize size) {
    return addr != 0 && m.memory().is_range_writable(addr, size, m.cpu_is_64bit());
}

bool equal_names(std::string_view a, std::string_view b, bool case_insensitive) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (case_insensitive) {
            if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
            if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        }
        if (x != y) return false;
    }
    return true;
}

/// True when @p handle names the calling process: the pseudo-handle, or a
/// process handle (Vitreo's process handles for other processes answer the
/// queries here the same way).
u32 process_handle_status(const HandleTable* handles, u64 raw) {
    const Handle handle = static_cast<Handle>(raw);
    if (handle == 0xFFFFFFFFu) return kSuccess;
    if (handles == nullptr) return kInvalidHandle;
    const HandleType type = handles->get_type(handle);
    if (type == HandleType::Invalid) return kInvalidHandle;
    return type == HandleType::Process ? kSuccess : kObjectTypeMismatch;
}

struct SectionRequest {
    bool inherit{false};
    bool case_insensitive{false};
    std::string path;  ///< the NT object path, UTF-8
};

/// Read OBJECT_ATTRIBUTES for NtOpenSection. The order of the checks, and
/// whether *SectionHandle has been cleared when one fails, differ between the
/// native call and WoW64 ("section null_attributes / bad_attributes /
/// short_attributes / null_name / bad_root").
u32 read_section_attributes(Marshaler& m, const HandleTable* handles, GuestAddr out,
                            GuestAddr oa, SectionRequest& request) {
    if (!m.cpu_is_64bit() && oa != 0) {
        // The WoW64 thunk copies the structure before the service runs.
        const auto length = m.read_u32(oa);
        if (length.is_err()) return kAccessViolation;
        if (length.value() != object_attributes_size(false)) return kInvalidParameter;
    }
    (void)m.write_ptr(out, 0);
    if (oa == 0) return kInvalidParameter;
    const ObjectAttributesPolicy policy{.valid_attributes = kObjValidAttributes,
                                        .check_alignment = true};
    ObjectAttributes attributes;
    if (const u32 st = read_object_attributes(m, oa, policy, attributes); st != kSuccess) {
        return st;
    }
    request.inherit = (attributes.attributes & kObjInherit) != 0;
    request.case_insensitive = (attributes.attributes & kObjCaseInsensitive) != 0;
    if (attributes.object_name == 0) {
        return attributes.root != 0 ? 0xC0000033u /*OBJECT_NAME_INVALID*/ : kObjectPathSyntaxBad;
    }
    std::u16string text;
    if (const u32 st = read_object_name(m, attributes.object_name, policy.fault_status,
                                        /*buffer_first=*/false, text);
        st != kSuccess) {
        return st;
    }
    if (attributes.root != 0) {
        // Relative to an object directory handle (nt_namespace_probe
        // "section open in dir").
        return namespace_absolute_path(handles, attributes.root, text, request.path);
    }
    if (!text.empty()) {
        request.path = utf16_to_utf8(reinterpret_cast<const u16*>(text.data()),
                                     static_cast<int>(text.size()));
    }
    return kSuccess;
}

/// The rights a section handle gets for @p desired on an object that allows
/// at most @p maximum ("section access_*", "known ... access=").
u32 section_granted_access(u32 desired, u32 maximum, u32& granted) {
    constexpr u32 valid = kSectionAllAccess | kGenericRead | kGenericWrite |
                          kGenericExecute | kGenericAll | kMaximumAllowed;
    if (desired == 0 || (desired & ~valid) != 0) return kAccessDenied;
    granted = desired & kSectionAllAccess;
    if ((desired & kGenericRead) != 0) granted |= 0x00020005u;
    if ((desired & kGenericWrite) != 0) granted |= 0x00020002u;
    if ((desired & kGenericExecute) != 0) granted |= 0x00020008u;
    if ((desired & kGenericAll) != 0) granted |= kSectionAllAccess;
    if ((granted & ~maximum) != 0) return kAccessDenied;
    if ((desired & kMaximumAllowed) != 0) granted |= maximum;
    return kSuccess;
}

/// True when an event, mutant or semaphore is named @p win32_name.
bool names_another_object(NtdllExtManager& mgr, const std::string& win32_name) {
    auto* sync = mgr.sync_manager();
    auto* handles = mgr.handle_table();
    if (sync == nullptr || handles == nullptr) return false;
    const u32 saved = get_last_error();
    Handle found = sync->open_event(0x00100000u /*SYNCHRONIZE*/, win32_name);
    if (found == NULL_HANDLE) found = sync->open_mutex(win32_name);
    if (found == NULL_HANDLE) found = sync->open_semaphore(win32_name);
    if (found != NULL_HANDLE) (void)handles->close(found);
    set_last_error(saved);
    return found != NULL_HANDLE;
}

/// Open the pre-mapped image section @p leaf of \KnownDlls (@p wow false) or
/// \KnownDlls32 (@p wow true).
u32 open_known_dll(Marshaler& m, NtdllExtManager& mgr, std::string_view leaf, bool wow,
                   const SectionRequest& request, u32 desired, Handle& section) {
    const std::span<const std::string_view> names =
        wow ? std::span<const std::string_view>(kKnownDlls32)
            : std::span<const std::string_view>(kKnownDlls);
    std::string_view known;
    for (const std::string_view name : names) {
        if (equal_names(name, leaf, request.case_insensitive)) {
            known = name;
            break;
        }
    }
    if (known.empty()) return kObjectNameNotFound;
    u32 granted = 0;
    const u32 access_status = section_granted_access(desired, kKnownDllMaximumAccess, granted);
    if (access_status != kSuccess) return access_status;

    // \KnownDlls holds the native images and \KnownDlls32 the x86 ones. A
    // 32-bit Vitreo process has no 64-bit system image to map.
    if (!wow && !m.cpu_is_64bit()) {
        static std::atomic<bool> reported{false};
        report_unimplemented(reported,
                             "NtOpenSection: \\KnownDlls (64-bit images) in a 32-bit process");
        return kNotImplemented;
    }
    auto* mappings = mgr.file_mapping_manager();
    auto* handles = mgr.handle_table();
    if (mappings == nullptr || handles == nullptr || !mgr.has_file_support()) {
        return kNotImplemented;
    }
    const std::string path =
        std::string(wow ? "C:\\Windows\\SysWOW64\\" : "C:\\Windows\\System32\\") +
        std::string(known);
    const u32 saved = get_last_error();
    const auto file = mgr.nt_create_file(path, 0x80100000u /*GENERIC_READ|SYNCHRONIZE*/, 0,
                                         0x5u /*FILE_SHARE_READ|DELETE*/, 1 /*FILE_OPEN*/,
                                         0x60u /*SYNCHRONOUS_IO_NONALERT|NON_DIRECTORY*/);
    if (file.status != kSuccess) {
        set_last_error(saved);
        static std::atomic<bool> reported{false};
        report_unimplemented(reported,
                             "NtOpenSection: a \\KnownDlls image Vitreo has no file for");
        return kNotImplemented;
    }
    FileMappingManager::SectionCreateExtras extras;
    extras.granted_access = granted;
    section = mappings->create_file_mapping(file.handle, kPageReadonly | kSecImage, 0, {},
                                            request.inherit, &extras);
    (void)mgr.nt_close(file.handle);
    set_last_error(saved);
    return section == NULL_HANDLE ? kNotImplemented : kSuccess;
}

/// Resolve an NT object path to a section and open it.
u32 open_section_path(Marshaler& m, NtdllExtManager& mgr, const SectionRequest& request,
                      u32 desired, Handle& section) {
    const std::string_view path = request.path;
    // "section relative_name / empty_name": a path that does not start at the
    // root, with no RootDirectory.
    if (path.empty() || path.front() != '\\') return kObjectPathSyntaxBad;
    const bool ci = request.case_insensitive;
    const auto strip = [&](std::string_view directory, std::string_view& rest) {
        if (path.size() < directory.size() ||
            !equal_names(path.substr(0, directory.size()), directory, ci)) {
            return false;
        }
        rest = path.substr(directory.size());
        return rest.empty() || rest.front() == '\\';
    };
    std::string_view rest;
    // "section root_only", "known \KnownDlls": a directory is not a section.
    if (path == "\\") return kObjectTypeMismatch;
    for (const bool wow : {true, false}) {
        if (!strip(wow ? "\\KnownDlls32" : "\\KnownDlls", rest)) continue;
        if (rest.empty()) return kObjectTypeMismatch;
        rest.remove_prefix(1);
        if (rest.find('\\') != std::string_view::npos) return kObjectPathNotFound;
        return open_known_dll(m, mgr, rest, wow, request, desired, section);
    }

    // \BaseNamedObjects, the session directory and the directories below
    // them (object/object_namespace.hpp); "Global" and "Local" are links.
    std::string name;
    if (const u32 st = nt_object_path_to_win32(path, name); st != kSuccess) return st;
    auto* mappings = mgr.file_mapping_manager();
    if (mappings == nullptr) return kNotImplemented;
    if (!mappings->named_section_exists(name, ci)) {
        // "section an_event": the name is taken by another object type.
        return names_another_object(mgr, name) ? kObjectTypeMismatch : kObjectNameNotFound;
    }
    u32 granted = 0;
    const u32 access_status = section_granted_access(desired, kSectionAllAccess, granted);
    if (access_status != kSuccess) return access_status;
    const u32 saved = get_last_error();
    section = mappings->open_named_section(name, ci, granted, request.inherit);
    set_last_error(saved);
    return section == NULL_HANDLE ? kObjectNameNotFound : kSuccess;
}

}  // namespace

void set_hard_error_mode_hooks(HardErrorModeHooks hooks) {
    g_hard_error_hooks = std::move(hooks);
}

void set_process_affinity_hooks(ProcessAffinityHooks hooks) {
    g_affinity_hooks = std::move(hooks);
}

u32 process_priority_class() {
    return g_affinity_hooks.priority_class ? g_affinity_hooks.priority_class() : 0x20u;
}

u64 system_affinity_mask(Marshaler& m) {
    return g_affinity_hooks.system_mask ? g_affinity_hooks.system_mask(m) : 0;
}

u64 process_affinity_mask(Marshaler& m) {
    return g_affinity_hooks.process_mask ? g_affinity_hooks.process_mask(m) : 0;
}

u32 set_thread_no_buffer_status(u32 info_class, bool is_64bit) {
    const std::span<const u32> table =
        is_64bit ? std::span<const u32>(kSetThreadNoBuffer64)
                 : std::span<const u32>(kSetThreadNoBuffer32);
    return info_class < table.size() ? table[info_class] : kInvalidInfoClass;
}

namespace {
struct SetThreadRow {
    u32 cells[3][6];  // [SetThreadHandleKind][len 0, 4, 8, 0x10, 0x40, NULL buffer at 0x10]
};
#include "winapi/system/ntdll/nt_set_thread_information_generated.inc"
constexpr u32 kSetThreadLengths[5] = {0, 4, 8, 0x10, 0x40};
constexpr u32 kStatusSuccess = 0x00000000;
constexpr u32 kStatusInvalidParameter = 0xC000000D;
constexpr u32 kStatusLengthMismatch = 0xC0000004;
}  // namespace

std::optional<u32> set_thread_measured_status(u32 info_class, u32 length,
                                              bool null_buffer, bool zero_buffer,
                                              SetThreadHandleKind kind, bool is_64bit) {
    if (info_class >= kSetThreadClassCount) return kInvalidInfoClass;
    const SetThreadRow& row = (is_64bit ? kSetThreadTable64 : kSetThreadTable32)[info_class];
    const u32* cells = row.cells[static_cast<u8>(kind)];
    // Column for this length. An unmeasured length takes the status of the
    // measured lengths around it: below the smallest accepted length (or for
    // an exact-size class, any other length) it is a length mismatch; past
    // 0x40 it behaves like 0x40.
    int col = -1;
    for (int i = 0; i < 5; ++i) if (kSetThreadLengths[i] == length) col = i;
    if (null_buffer) {
        if (length == 0x10) col = 5;
        else if (length == 0) return set_thread_no_buffer_status(info_class, is_64bit);
        else return std::nullopt;  // NULL buffer at another length: not measured
    }
    if (col < 0) {
        u32 smallest_accepted = 0xFFFFFFFFu;
        for (int i = 0; i < 5; ++i) {
            if (cells[i] != kStatusLengthMismatch && kSetThreadLengths[i] < smallest_accepted)
                smallest_accepted = kSetThreadLengths[i];
        }
        if (length < smallest_accepted || cells[4] == kStatusLengthMismatch) {
            // An invalid class answers that before any length check.
            return cells[0] == kInvalidInfoClass ? kInvalidInfoClass : kStatusLengthMismatch;
        }
        col = 4;
    }
    const u32 status = cells[col];
    // Measured with a zeroed buffer: a success, or a parameter rejection
    // that a non-zero buffer could pass, depends on the contents.
    if (status == kStatusSuccess) return std::nullopt;
    if (status == kStatusInvalidParameter && !null_buffer && !zero_buffer) return std::nullopt;
    return status;
}

u32 debug_object_handle_count(const HandleTable& handles) {
    u32 count = 0;
    for (const Handle handle : handles.snapshot_handles()) {
        if (handles.get_type(handle) == HandleType::DebugObject) ++count;
    }
    return count;
}

// NTSTATUS NtOpenSection(PHANDLE SectionHandle, ACCESS_MASK DesiredAccess,
//                        POBJECT_ATTRIBUTES ObjectAttributes)
void impl_NtOpenSection(Marshaler& m, NtdllExtManager& mgr) {
    const GuestAddr out = m.arg_ptr(0);
    const u32 desired = static_cast<u32>(m.arg(1));
    const GuestAddr oa = m.arg_ptr(2);
    // "section null_handle_pointer / bad_handle_pointer".
    if (!writable(m, out, m.cpu_is_64bit() ? 8u : 4u)) {
        m.set_return(kAccessViolation);
        return;
    }
    SectionRequest request;
    u32 status = read_section_attributes(m, mgr.handle_table(), out, oa, request);
    Handle section = NULL_HANDLE;
    if (status == kSuccess) status = open_section_path(m, mgr, request, desired, section);
    if (status == kSuccess) (void)m.write_ptr(out, static_cast<u64>(section));
    m.set_return(status);
}

// NTSTATUS NtSetInformationProcess(HANDLE ProcessHandle,
//     PROCESSINFOCLASS ProcessInformationClass, PVOID ProcessInformation,
//     ULONG ProcessInformationLength)
void impl_NtSetInformationProcess(Marshaler& m, NtdllExtManager& mgr) {
    const u64 process = m.arg(0);
    const u32 info_class = static_cast<u32>(m.arg(1));
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 length = static_cast<u32>(m.arg(3));
    const bool is64 = m.cpu_is_64bit();
    VITREO_TRACE("[ntdll] NtSetInformationProcess(process=0x%llx, class=%u, "
                 "buffer=0x%llx, length=%u) first=0x%llx\n",
                 static_cast<unsigned long long>(process), info_class,
                 static_cast<unsigned long long>(buffer), length,
                 static_cast<unsigned long long>(
                     buffer != 0 && length >= 4 ? m.read_u32(buffer).value_or(0) : 0));
    const std::span<const u32> no_buffer =
        is64 ? std::span<const u32>(kSetProcessNoBuffer64)
             : std::span<const u32>(kSetProcessNoBuffer32);
    // "setproc class=N null=": the class and length checks come before the
    // handle ("setproc null_handle class=31").
    if (info_class >= no_buffer.size()) {
        m.set_return(kInvalidInfoClass);
        return;
    }
    constexpr u32 kProcessDefaultHardErrorMode = 12;
    constexpr u32 kProcessAffinityMask = 21;
    constexpr u32 kProcessForegroundInformation = 25;
    constexpr u32 kProcessBreakOnTermination = 29;
    constexpr u32 kProcessDebugFlags = 31;
    constexpr u32 kProcessHandleTracing = 32;
    constexpr u32 kProcessInstrumentationCallback = 40;
    if (buffer == 0 && length == 0) {
        const u32 status = no_buffer[info_class];
        if (status != kSuccess) {
            m.set_return(status);
            return;
        }
        // The classes Windows accepts with no buffer each do something.
        // ProcessHandleTracing with no buffer turns tracing off, which is
        // where Vitreo already is; the rest are not implemented.
        if (info_class == kProcessHandleTracing) {
            m.set_return(process_handle_status(mgr.handle_table(), process));
            return;
        }
        static std::atomic<bool> reported{false};
        report_unimplemented(reported,
                             "NtSetInformationProcess: a class set with no buffer");
        m.set_return(kNotImplemented);
        return;
    }
    const auto read_ulong = [&](u32& value) -> u32 {
        if (length != 4) return kInfoLengthMismatch;
        if (buffer == 0) return kAccessViolation;
        // "setproc debug_flags bad_buffer": the probe is for an aligned ULONG.
        if ((buffer & 3u) != 0) return kDatatypeMisalignment;
        const auto read = m.read_u32(buffer);
        if (read.is_err()) return kAccessViolation;
        value = read.value();
        return process_handle_status(mgr.handle_table(), process);
    };
    switch (info_class) {
    case kProcessAffinityMask: {
        // "setproc affinity": a KAFFINITY, or a GROUP_AFFINITY {KAFFINITY
        // Mask; WORD Group; WORD Reserved[3]} naming group 0. A native
        // caller's buffer must be KAFFINITY-aligned; the WoW64 thunk copies
        // it from any address. The mask is validated before the handle.
        const u32 ptr = is64 ? 8u : 4u;
        const bool group_form = length == ptr + 8u;
        if (length != ptr && !group_form) {
            m.set_return(kInfoLengthMismatch);
            return;
        }
        if (buffer == 0) {
            m.set_return(kAccessViolation);
            return;
        }
        if (is64 && (buffer & 7u) != 0) {
            m.set_return(kDatatypeMisalignment);
            return;
        }
        const auto mask = m.read_ptr(buffer);
        u64 group_words = 0;
        if (group_form) {
            const auto words = m.read_u64(buffer + ptr);
            if (words.is_err()) {
                m.set_return(kAccessViolation);
                return;
            }
            group_words = words.value();
        }
        if (mask.is_err()) {
            m.set_return(kAccessViolation);
            return;
        }
        if (!g_affinity_hooks.system_mask || !g_affinity_hooks.set_process_mask) {
            m.set_return(kNotImplemented);
            return;
        }
        const u64 system_mask = g_affinity_hooks.system_mask(m);
        if (group_words != 0 || mask.value() == 0 ||
            (mask.value() & ~system_mask) != 0) {
            m.set_return(kInvalidParameter);
            return;
        }
        const u32 status = process_handle_status(mgr.handle_table(), process);
        if (status == kSuccess &&
            !g_affinity_hooks.set_process_mask(m, mask.value())) {
            m.set_return(kInvalidParameter);
            return;
        }
        m.set_return(status);
        return;
    }
    case kProcessForegroundInformation: {
        // PROCESS_FOREGROUND_BACKGROUND { BOOLEAN Foreground; }: the
        // scheduler's foreground quantum boost. Measured
        // (tools/oracle_probe/firefox_noise_probe.c, x86 = x64): only a
        // length of 1 is accepted (else STATUS_INFO_LENGTH_MISMATCH), a NULL
        // buffer is STATUS_ACCESS_VIOLATION, any value succeeds, and
        // PROCESS_SET_LIMITED_INFORMATION is enough. No query reads it back,
        // and Vitreo's host threads have no foreground quantum to boost.
        if (length != 1) {
            m.set_return(kInfoLengthMismatch);
            return;
        }
        if (buffer == 0 || m.read_u8(buffer).is_err()) {
            m.set_return(kAccessViolation);
            return;
        }
        m.set_return(process_handle_status(mgr.handle_table(), process));
        return;
    }
    case kProcessDebugFlags: {
        // "setproc debug_flags value=": only 0 and 1 are values.
        u32 value = 0;
        u32 status = read_ulong(value);
        if (status == kSuccess && (value & ~1u) != 0) status = kInvalidParameter;
        if (status == kSuccess) g_debug_flags.store(value);
        m.set_return(status);
        return;
    }
    case kProcessDefaultHardErrorMode: {
        // "setproc hard_error_mode": any value is kept; SetErrorMode's view
        // of it has bit 0 (SEM_FAILCRITICALERRORS) inverted.
        u32 value = 0;
        const u32 status = read_ulong(value);
        if (status == kSuccess) {
            if (!g_hard_error_hooks.set_process_mode) {
                m.set_return(kNotImplemented);
                return;
            }
            g_hard_error_hooks.set_process_mode(value ^ 1u);
        }
        m.set_return(status);
        return;
    }
    case kProcessBreakOnTermination: {
        // "setproc break_on_termination zero": clearing it needs nothing.
        // Setting it needs SeDebugPrivilege and makes the process critical.
        u32 value = 0;
        u32 status = read_ulong(value);
        if (status == kSuccess && value != 0) {
            static std::atomic<bool> reported{false};
            report_unimplemented(
                reported, "NtSetInformationProcess: ProcessBreakOnTermination set");
            status = kNotImplemented;
        }
        m.set_return(status);
        return;
    }
    case kProcessInstrumentationCallback: {
        // "setproc instrumentation": a bare callback pointer, or the
        // versioned {Version, Reserved, Callback} form.
        const u32 ptr = is64 ? 8u : 4u;
        if (length != ptr && length != 8u + ptr) {
            m.set_return(kInfoLengthMismatch);
            return;
        }
        const auto callback = m.read_ptr(buffer + (length == ptr ? 0u : 8u));
        if (buffer == 0 || callback.is_err()) {
            m.set_return(kAccessViolation);
            return;
        }
        u32 status = process_handle_status(mgr.handle_table(), process);
        if (status == kSuccess && callback.value() != 0) {
            // A callback would have to run on every return from a service.
            static std::atomic<bool> reported{false};
            report_unimplemented(
                reported, "NtSetInformationProcess: an instrumentation callback");
            status = kNotImplemented;
        }
        m.set_return(status);
        return;
    }
    default: {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED ntdll!NtSetInformationProcess: "
                         "information class %u\n", info_class);
        }
        m.set_return(kNotImplemented);
        return;
    }
    }
}

bool query_process_debug_class(Marshaler& m, u32 info_class) {
    constexpr u32 kProcessDebugPort = 7;
    constexpr u32 kProcessDebugObjectHandle = 30;
    constexpr u32 kProcessDebugFlags = 31;
    if (info_class != kProcessDebugPort && info_class != kProcessDebugObjectHandle &&
        info_class != kProcessDebugFlags) {
        return false;
    }
    const u64 process = m.arg(0);
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 length = static_cast<u32>(m.arg(3));
    const GuestAddr returned = m.arg_ptr(4);
    const bool is64 = m.cpu_is_64bit();
    const u32 ptr = is64 ? 8u : 4u;
    // Only the pseudo-handle is checked here: the handle table belongs to
    // the caller, which has already refused a handle that names nothing.
    const bool null_handle = static_cast<Handle>(process) == NULL_HANDLE;

    // The native service (and WoW64 for the one class it passes straight
    // through, ProcessDebugFlags) probes both outputs before it does
    // anything: the buffer must be ULONG-aligned ("queryproc ... buffer+1")
    // and writable, ReturnLength writable at any alignment
    // ("len_pointer+1", "bad_len_pointer"). The buffer is written first, so
    // a ReturnLength that overlaps it wins ("len_pointer==buffer").
    const bool native_probe = is64 || info_class == kProcessDebugFlags;
    const u32 required = info_class == kProcessDebugFlags ? 4u : ptr;
    // An unwritable ReturnLength fails before the length check, on both
    // bitnesses (antidebug_sequence_probe "debugobject len0_retlen_bad").
    if (returned != 0 && !writable(m, returned, 4)) {
        m.set_return(kAccessViolation);
        return true;
    }
    if (length != required) {
        // WoW64 stores this in ReturnLength for the two pointer classes.
        if (!native_probe && returned != 0) (void)m.write_u32(returned, 0xFFFFFFFCu);
        m.set_return(kInfoLengthMismatch);
        return true;
    }
    if (native_probe) {
        if ((buffer & 3u) != 0) {
            m.set_return(kDatatypeMisalignment);
            return true;
        }
        if (!writable(m, buffer, required) ||
            (returned != 0 && !writable(m, returned, 4))) {
            m.set_return(kAccessViolation);
            return true;
        }
    } else if (!writable(m, buffer, required)) {
        m.set_return(kAccessViolation);
        return true;
    }
    if (null_handle) {
        // WoW64 reports the class, not the handle, for ProcessDebugFlags
        // ("queryproc debug_flags null_handle").
        m.set_return(!is64 && info_class == kProcessDebugFlags ? kInvalidInfoClass
                                                               : kInvalidHandle);
        return true;
    }
    u32 status = kSuccess;
    if (info_class == kProcessDebugFlags) {
        (void)m.write_u32(buffer, g_debug_flags.load());
    } else if (info_class == kProcessDebugPort) {
        (void)m.write_ptr(buffer, 0);
    } else {
        // No debug object is attached: STATUS_PORT_NOT_SET. The native call
        // clears the output; WoW64 leaves it.
        if (is64) (void)m.write_ptr(buffer, 0);
        status = kPortNotSet;
    }
    if (returned != 0 && m.write_u32(returned, required).is_err()) {
        // Only WoW64 gets here: its thunk has already filled the buffer.
        status = kAccessViolation;
    }
    m.set_return(status);
    return true;
}

bool query_process_hard_error_mode(Marshaler& m, u32 info_class) {
    constexpr u32 kProcessDefaultHardErrorMode = 12;
    if (info_class != kProcessDefaultHardErrorMode) return false;
    const GuestAddr buffer = m.arg_ptr(2);
    const u32 length = static_cast<u32>(m.arg(3));
    const GuestAddr returned = m.arg_ptr(4);
    if (length != 4) {
        m.set_return(kInfoLengthMismatch);
        return true;
    }
    if (!writable(m, buffer, 4)) {
        m.set_return(kAccessViolation);
        return true;
    }
    if (!g_hard_error_hooks.process_mode) {
        m.set_return(kNotImplemented);
        return true;
    }
    (void)m.write_u32(buffer, g_hard_error_hooks.process_mode() ^ 1u);
    if (returned != 0) (void)m.write_u32(returned, 4);
    m.set_return(kSuccess);
    return true;
}

// NTSTATUS NtCreateDebugObject(PHANDLE DebugObjectHandle,
//     ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes,
//     ULONG Flags)
void impl_NtCreateDebugObject(Marshaler& m, NtdllExtManager& mgr) {
    const GuestAddr out = m.arg_ptr(0);
    const u32 desired = static_cast<u32>(m.arg(1));
    const GuestAddr oa = m.arg_ptr(2);
    const u32 flags = static_cast<u32>(m.arg(3));
    // "debugobject null_handle_pointer".
    if (!writable(m, out, m.cpu_is_64bit() ? 8u : 4u)) {
        m.set_return(kAccessViolation);
        return;
    }
    // "debugobject oa_*": object attributes that name nothing make an
    // unnamed object, as none do. The WoW64 thunk copies the structure
    // before the service clears the handle; the native call checks it after.
    const bool is64 = m.cpu_is_64bit();
    const u32 ptr = is64 ? 8u : 4u;
    const u32 expected_length = is64 ? 48u : 24u;
    if (!is64 && oa != 0) {
        const auto length = m.read_u32(oa);
        if (length.is_err()) {
            m.set_return(kAccessViolation);
            return;
        }
        if (length.value() != expected_length) {
            m.set_return(kInvalidParameter);
            return;
        }
    }
    (void)m.write_ptr(out, 0);
    // "debugobject flags=": only DEBUG_KILL_ON_CLOSE (1) is a flag.
    if ((flags & ~1u) != 0) {
        m.set_return(kInvalidParameter);
        return;
    }
    auto* handles = mgr.handle_table();
    if (handles == nullptr) {
        m.set_return(kNotImplemented);
        return;
    }
    bool inherit = false;
    if (oa != 0) {
        if (is64 && (oa & 7u) != 0) {
            m.set_return(kDatatypeMisalignment);
            return;
        }
        const auto length = m.read_u32(oa);
        const auto root = m.read_ptr(oa + ptr);
        const auto name_ptr = m.read_ptr(oa + 2 * ptr);
        const auto attributes = m.read_u32(oa + 3 * ptr);
        if (length.is_err() || root.is_err() || name_ptr.is_err() ||
            attributes.is_err()) {
            m.set_return(kAccessViolation);
            return;
        }
        if (length.value() != expected_length ||
            (attributes.value() & ~kObjValidAttributes) != 0) {
            m.set_return(kInvalidParameter);
            return;
        }
        const u16 name_bytes = name_ptr.value() == 0
            ? u16{0}
            : m.read_u16(name_ptr.value()).value_or(0);
        if (root.value() != 0 || name_bytes != 0) {
            // A debug object in the object namespace.
            static std::atomic<bool> reported{false};
            report_unimplemented(reported, "NtCreateDebugObject: a named debug object");
            m.set_return(kNotImplemented);
            return;
        }
        inherit = (attributes.value() & kObjInherit) != 0;
    }
    // "debugobject access=": bits outside the type's rights are dropped
    // rather than refused.
    u32 granted = desired & kDebugAllAccess;
    if ((desired & kGenericRead) != 0) granted |= 0x00020001u;
    if ((desired & kGenericWrite) != 0) granted |= 0x00020002u;
    if ((desired & kGenericExecute) != 0) granted |= 0x00120000u;
    if ((desired & (kGenericAll | kMaximumAllowed)) != 0) granted |= kDebugAllAccess;
    // No process can be attached to one (NtDebugActiveProcess is an
    // unsupported service), so the object carries no state.
    static int debug_object;
    const Handle handle =
        handles->allocate(HandleType::DebugObject, &debug_object,
                          inherit ? HandleFlags::Inherit : 0, granted);
    if (handle == NULL_HANDLE) {
        m.set_return(nt_status::STATUS_NO_MEMORY);
        return;
    }
    (void)m.write_ptr(out, static_cast<u64>(handle));
    m.set_return(kSuccess);
}

// NTSTATUS NtRaiseHardError(NTSTATUS ErrorStatus, ULONG NumberOfParameters,
//     ULONG UnicodeStringParameterMask, PULONG_PTR Parameters,
//     ULONG ValidResponseOptions, PULONG Response)
void impl_NtRaiseHardError(Marshaler& m, NtdllExtManager&) {
    const u32 parameter_count = static_cast<u32>(m.arg(1));
    const GuestAddr parameters = m.arg_ptr(3);
    const u32 option = static_cast<u32>(m.arg(4));
    const GuestAddr response = m.arg_ptr(5);
    constexpr u32 kMaximumHardErrorParameters = 5;
    constexpr u32 kOptionCancelTryContinue = 8;
    constexpr u32 kSemFailCriticalErrors = 0x0001u;
    // "harderror null_response / bad_response".
    if (!writable(m, response, 4)) {
        m.set_return(kAccessViolation);
        return;
    }
    // "harderror six_parameters / null_parameters".
    if (parameter_count > kMaximumHardErrorParameters ||
        (parameter_count != 0 && parameters == 0)) {
        m.set_return(kInvalidParameter2);
        return;
    }
    // "harderror bad_option".
    if (option > kOptionCancelTryContinue) {
        m.set_return(kInvalidParameter4);
        return;
    }
    // "harderror disabled": with hard errors off the caller gets
    // ResponseReturnToCaller and nothing is shown.
    if (g_hard_error_hooks.thread_mode &&
        (g_hard_error_hooks.thread_mode() & kSemFailCriticalErrors) != 0) {
        (void)m.write_u32(response, 0);
        m.set_return(kSuccess);
        return;
    }
    // Showing the error means formatting the status' message with its
    // parameters and waiting for the user's choice.
    // What would have been shown, for the log: the status and its string
    // parameters (UnicodeStringParameterMask names which are UNICODE_STRINGs).
    {
        const u32 mask = static_cast<u32>(m.arg(2));
        const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
        std::string text;
        for (u32 i = 0; i < parameter_count; ++i) {
            const u64 value = m.read_ptr(parameters + i * ptr).value_or(0);
            text += i == 0 ? " " : ", ";
            if ((mask & (1u << i)) == 0 || value == 0) {
                char number[24];
                std::snprintf(number, sizeof(number), "0x%llx",
                              static_cast<unsigned long long>(value));
                text += number;
                continue;
            }
            const u32 bytes = m.read_u16(value).value_or(0);
            const u64 chars = m.read_ptr(value + ptr).value_or(0);
            text += '"';
            for (u32 at = 0; at + 1 < bytes && at < 1024; at += 2) {
                const u16 unit = m.read_u16(chars + at).value_or(0);
                text += unit >= 0x20 && unit < 0x7F ? static_cast<char>(unit) : '?';
            }
            text += '"';
        }
        std::fprintf(stderr, "[ntdll] NtRaiseHardError(status=0x%08x) not shown:%s\n",
                     static_cast<u32>(m.arg(0)), text.c_str());
    }
    static std::atomic<bool> reported{false};
    report_unimplemented(reported, "NtRaiseHardError: displaying a hard error");
    m.set_return(kNotImplemented);
}

}  // namespace vitreo::winapi::ntdll
