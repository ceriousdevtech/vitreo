// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntdll_registration_native_services.cpp
/// @brief Extended ntdll export table, part 8 of 11: NtDuplicateObject,
///        NtSetInformationThread and the sandbox native-service
///        veneers.
///
/// A contiguous slice of the table that make_ntdll_ext_exports builds
/// (see ntdll_registration.cpp). The slice boundaries follow the table's
/// registration order, which matters: ordinals come from the
/// running `ordinal++` counter and ModuleManager derives the service
/// veneers from entry order. Do not reorder entries or call the parts out
/// of order.

#include "winapi/system/ntdll/nt_thread_information.hpp"
#include "winapi/system/ntdll/nt_debug_services.hpp"
#include "winapi/system/ntdll/ntdll_registration_parts.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/nt_query_attributes_file.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/advapi32/security/object_security.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include <atomic>
#include <cstdio>

namespace vitreo::winapi::inline ntdll {

namespace {

// NtDuplicateObject is the native same-process primitive behind
// DuplicateHandle.  Native callers use HANDLE attributes (OBJ_INHERIT)
// instead of a BOOL, but the duplicated object must share the same owner
// and lifetime machinery as its Win32 counterpart.
void ntdll_NtDuplicateObject(Marshaler& m, NtdllExtManager& mgr) {
            VITREO_TRACE("[ntdll] NtDuplicateObject enter\n");
            constexpr u32 kDuplicateCloseSource = 0x00000001;
            constexpr u32 kDuplicateSameAccess = 0x00000002;
            constexpr u32 kDuplicateSameAttributes = 0x00000004;
            constexpr u32 kObjInherit = 0x00000002;
            constexpr Handle kCurrentProcess = static_cast<Handle>(-1);
            constexpr Handle kCurrentThread = static_cast<Handle>(-2);
            const Handle source_process = static_cast<Handle>(m.arg(0));
            const Handle source = static_cast<Handle>(m.arg(1));
            const Handle target_process = static_cast<Handle>(m.arg(2));
            const GuestAddr target_ptr = m.arg_ptr(3);
            const u32 desired_access = static_cast<u32>(m.arg(4));
            const u32 attributes = static_cast<u32>(m.arg(5));
            const u32 options = static_cast<u32>(m.arg(6));
            auto* handles = mgr.handle_table();

            VITREO_TRACE(
                "[ntdll] NtDuplicateObject raw srcproc=0x%x src=0x%x "
                "dstproc=0x%x target=0x%llx desired=0x%x attrs=0x%x "
                "options=0x%x\n",
                static_cast<unsigned>(source_process),
                static_cast<unsigned>(source),
                static_cast<unsigned>(target_process),
                static_cast<unsigned long long>(target_ptr), desired_access,
                attributes, options);

            if (handles == nullptr || target_ptr == 0 ||
                source_process != kCurrentProcess ||
                target_process != kCurrentProcess) {
                m.set_return(nt_status::STATUS_INVALID_PARAMETER);
                return;
            }

            const u32 flags = (options & kDuplicateSameAttributes) != 0
                ? (source == kCurrentThread ? 0 : handles->get_flags(source))
                : ((attributes & kObjInherit) != 0
                       ? HandleFlags::Inherit
                       : 0);
            SecurityStubs* const security =
                mgr.file_manager() != nullptr ? mgr.file_manager()->security_stubs() : nullptr;
            // The pseudo handle for the current thread holds every right.
            u32 access = source == kCurrentThread ? HandleAccess::All : handles->get_access(source);
            u32 access_error = error_codes::ERROR_SUCCESS;
            if ((options & kDuplicateSameAccess) == 0) {
                access_error = object_security::duplicate_access(security, *handles, source,
                                                                 desired_access, access);
            }
            Handle duplicate = NULL_HANDLE;
            const HandleType type = handles->get_type(source);
            VITREO_TRACE(
                "[ntdll] NtDuplicateObject srcproc=0x%x src=0x%x "
                "dstproc=0x%x access=0x%x attrs=0x%x options=0x%x "
                "type=%s\n",
                static_cast<unsigned>(source_process),
                static_cast<unsigned>(source),
                static_cast<unsigned>(target_process), access, attributes,
                options, handle_type_to_string(type));
            if (access_error != error_codes::ERROR_SUCCESS) {
                // Refused: no duplicate, *TargetHandle is NULL.
            } else if (type == HandleType::FileMapping &&
                mgr.file_mapping_manager() != nullptr) {
                duplicate = mgr.file_mapping_manager()->duplicate_handle(
                    source, flags, access);
            } else if ((type == HandleType::File || type == HandleType::Pipe) &&
                       mgr.file_manager() != nullptr) {
                duplicate = mgr.file_manager()->duplicate_handle(
                    source, flags, access);
            } else if ((type == HandleType::Event ||
                        type == HandleType::Mutex ||
                        type == HandleType::Semaphore) &&
                       mgr.sync_manager() != nullptr) {
                duplicate = mgr.sync_manager()->duplicate_handle(
                    source, flags, access);
            } else if ((type == HandleType::Thread ||
                        source == kCurrentThread) &&
                       mgr.thread_manager() != nullptr) {
                // Duplicating the current-thread pseudo-handle is how a
                // thread obtains a real handle to itself (Learn,
                // DuplicateHandle / GetCurrentThread).
                duplicate = mgr.thread_manager()->duplicate_thread_handle(
                    source, flags, access);
                if (duplicate == INVALID_HANDLE) duplicate = NULL_HANDLE;
            } else if (type == HandleType::Token && security != nullptr) {
                if (!security->duplicate_token_handle(source, access, flags, duplicate)) {
                    duplicate = NULL_HANDLE;
                }
            }

            if ((options & kDuplicateCloseSource) != 0) {
                (void)handles->close(source);
            }
            if (duplicate == NULL_HANDLE) {
                (void)m.write_ptr(target_ptr, 0);
                u32 status = nt_status::STATUS_NOT_SUPPORTED;
                if (type == HandleType::Invalid) status = nt_status::STATUS_INVALID_HANDLE;
                if (access_error == error_codes::ERROR_ACCESS_DENIED) status = nt_status::STATUS_ACCESS_DENIED;
                if (access_error == 1314u) status = 0xC0000061u;   // STATUS_PRIVILEGE_NOT_HELD
                if (access_error == error_codes::ERROR_INVALID_ACL) status = 0xC0000077u;   // STATUS_INVALID_ACL
                m.set_return(status);
                return;
            }
            const auto wrote = m.cpu_is_64bit()
                ? m.memory().write_u64(target_ptr, duplicate)
                : m.memory().write_u32(target_ptr, duplicate);
            if (wrote.is_err()) {
                (void)handles->close(duplicate);
                m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
                return;
            }
            m.set_return(nt_status::STATUS_SUCCESS);
}

void ntdll_NtSetInformationThread(Marshaler& m, NtdllExtManager& mgr) {
            // The class check comes first; with no buffer each class has
            // its own status (nt_debug_services_probe "setthread class=").
            // ThreadHideFromDebugger is the class that takes none.
            const u32 info_class = static_cast<u32>(m.arg(1));
            if (info_class == kThreadHideFromDebugger) {
                thread_hide_information(m, mgr, true);
                return;
            }
            if (info_class == 4) {  // ThreadAffinityMask
                ntdll::set_thread_affinity_information(m, mgr);
                return;
            }
            // Every other class: Windows' class, length, buffer and handle
            // checks (set_information_thread_probe, generated table).
            const GuestAddr buffer = m.arg_ptr(2);
            const u32 length = static_cast<u32>(m.arg(3));
            bool zero_buffer = true;
            for (u32 i = 0; buffer != 0 && i < length && i < 0x40; ++i) {
                if (m.memory().read_u8(buffer + i).value_or(0) != 0) { zero_buffer = false; break; }
            }
            const Handle handle = static_cast<Handle>(m.arg(0));
            ntdll::SetThreadHandleKind kind = ntdll::SetThreadHandleKind::Thread;
            if (handle != ThreadManager::get_current_thread()) {
                const auto type = mgr.handle_table() ? mgr.handle_table()->get_type(handle)
                                                     : HandleType::Invalid;
                if (handle == 0xFFFFFFFFu) kind = ntdll::SetThreadHandleKind::WrongType;
                else if (type == HandleType::Invalid) kind = ntdll::SetThreadHandleKind::Invalid;
                else if (type != HandleType::Thread) kind = ntdll::SetThreadHandleKind::WrongType;
            }
            if (const auto status = ntdll::set_thread_measured_status(
                    info_class, length, buffer == 0, zero_buffer, kind, m.cpu_is_64bit())) {
                m.set_return(*status);
                return;
            }
            if (info_class == 5) {  // ThreadImpersonationToken: HANDLE
                // SetThreadToken (Learn) is this class: a NULL token reverts
                // the thread, otherwise the handle must be an impersonation
                // token opened with TOKEN_IMPERSONATE.
                SecurityStubs* stubs = mgr.file_manager() ? mgr.file_manager()->security_stubs()
                                                          : nullptr;
                u64 token_value = 0;
                if (m.cpu_is_64bit()) {
                    const auto t = m.memory().read_u64(buffer);
                    if (t.is_err()) { m.set_return(nt_status::STATUS_ACCESS_VIOLATION); return; }
                    token_value = t.value();
                } else {
                    const auto t = m.memory().read_u32(buffer);
                    if (t.is_err()) { m.set_return(nt_status::STATUS_ACCESS_VIOLATION); return; }
                    token_value = t.value();
                }
                if (stubs == nullptr) {
                    m.set_return(nt_status::STATUS_NOT_IMPLEMENTED);
                    return;
                }
                const Handle thread = handle == ThreadManager::get_current_thread()
                                          ? static_cast<Handle>(0xFFFFFFFEu)
                                          : handle;
                u32 error = 0;
                if (stubs->set_thread_token(thread, static_cast<Handle>(token_value), error)) {
                    m.set_return(nt_status::STATUS_SUCCESS);
                    return;
                }
                switch (error) {
                case error_codes::ERROR_ACCESS_DENIED: m.set_return(0xC0000022u); return;
                case error_codes::ERROR_BAD_TOKEN_TYPE: m.set_return(0xC00000A8u); return;
                default: m.set_return(nt_status::STATUS_INVALID_HANDLE); return;
                }
            }
            static std::atomic<bool> warned{false};
            if (!warned.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!NtSetInformationThread: information class %u\n",
                    static_cast<u32>(m.arg(1)));
            }
            m.set_return(nt_status::STATUS_NOT_IMPLEMENTED);
}

void ntdll_NtQueryAttributesFile(Marshaler& m) { query_attributes_file(m, query_attributes_file_host()); }

void ntdll_NtQueryFullAttributesFile(Marshaler& m) {
            query_full_attributes_file(m, query_attributes_file_host());
}

// The ordinals in these tables are placeholders: each appended row takes
// the next value of the running `ordinal` counter, in row order, exactly as
// each `ordinal++` push did (number_appended_rows).
constexpr ExportRow<NtdllExtManager> kSetInformationThreadExports[] = {
    row<NtdllExtManager, ntdll_NtSetInformationThread>("NtSetInformationThread", 0, 16),
};

// Policy-selected services used by filesystem, registry, and
// signed-section dispatchers. NtCreateFile, NtOpenFile,
// NtSetInformationFile, and NtCreateKey already have implementations.
constexpr ExportRow<void> kQueryAttributesFileExports[] = {
    row<void, ntdll_NtQueryAttributesFile>("NtQueryAttributesFile", 0, 8),
    row<void, ntdll_NtQueryFullAttributesFile>("NtQueryFullAttributesFile", 0, 8),
};

constexpr ExportRow<NtdllExtManager> kDuplicateObjectExports[] = {
    row<NtdllExtManager, ntdll_NtDuplicateObject>("NtDuplicateObject", 0, 28),
};

// Gives the entries appended since @p first the running ordinals, in order.
void number_appended_rows(DllExports& exports, usize first, u16& ordinal) {
    for (usize i = first; i < exports.entries.size(); ++i) {
        exports.entries[i].ordinal = ordinal++;
    }
}

}  // namespace

void append_native_services_exports(NtdllExtManager& mgr,
                                    DllExports& exports, u16& ordinal) {
    // Mandatory basic-interception native services. A sandbox resolves
    // these before the target runs.
    add_unsupported_service(exports, ordinal, "NtOpenThread", 16, 0);
    add_unsupported_service(exports, ordinal, "NtOpenProcess", 16, 0);
    add_token_open_service(mgr, exports, ordinal, "NtOpenProcessToken", 12);
    usize first = exports.entries.size();
    append_rows(exports, kSetInformationThreadExports, mgr);
    number_appended_rows(exports, first, ordinal);
    add_token_open_service(mgr, exports, ordinal, "NtOpenThreadToken", 16);
    add_token_open_service(mgr, exports, ordinal, "NtOpenProcessTokenEx", 16);
    add_token_open_service(mgr, exports, ordinal, "NtOpenThreadTokenEx", 20);
    add_unsupported_service(exports, ordinal, "NtSuspendProcess", 4);
    add_unsupported_service(exports, ordinal, "NtResumeProcess", 4);

    // NtQueryAttributesFile, NtQueryFullAttributesFile.
    first = exports.entries.size();
    append_rows(exports, kQueryAttributesFileExports);
    number_appended_rows(exports, first, ordinal);
    add_unsupported_service(exports, ordinal, "NtOpenKey", 12, 0);
    add_unsupported_service(exports, ordinal, "NtOpenKeyEx", 16, 0);

    // Object-manager directory and link services (nt_object_namespace.cpp)
    // in the slots their stubs held.
    add_namespace_open_service(mgr, exports, ordinal, "NtOpenDirectoryObject", 12);
    add_namespace_open_service(mgr, exports, ordinal, "NtQueryDirectoryObject", 28);
    add_namespace_open_service(mgr, exports, ordinal, "NtOpenSymbolicLinkObject", 12);
    add_namespace_open_service(mgr, exports, ordinal, "NtQuerySymbolicLinkObject", 12);
    first = exports.entries.size();
    append_rows(exports, kDuplicateObjectExports, mgr);
    number_appended_rows(exports, first, ordinal);
    add_unsupported_service(exports, ordinal, "NtTerminateThread", 8);
}

} // namespace vitreo::winapi::ntdll
