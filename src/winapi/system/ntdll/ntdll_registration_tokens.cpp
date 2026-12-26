// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntdll_registration_tokens.cpp
/// @brief The NT token services (advapi32/security/nt_token_services.cpp)
///        in ntdll's export table.
///
/// NtOpenProcessToken(Ex) and NtOpenThreadToken(Ex) keep the ordinal slots
/// their sandbox-surface stubs held (append_native_services_exports calls
/// add_token_open_service in place); the other services are name-only rows
/// appended after every ordinal (append_token_service_exports). The Zw twins
/// come from add_ntdll_service_twins.

#include "winapi/advapi32/security/nt_token_services.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/ntdll_registration_parts.hpp"

namespace vitreo::winapi::inline ntdll {

namespace {

using TokenService = void (*)(Marshaler&, advapi32::SecurityStubs&);

ExportHandler token_handler(NtdllExtManager& mgr, TokenService service) {
    return [&mgr, service](Marshaler& m) {
        FileManager* files = mgr.file_manager();
        advapi32::SecurityStubs* stubs =
            files != nullptr ? files->security_stubs() : nullptr;
        if (stubs == nullptr) {
            // The token model is installed with the file manager at process
            // setup; a service reached before that has no token to name.
            m.set_return(nt_status::STATUS_INVALID_HANDLE);
            return;
        }
        service(m, *stubs);
    };
}

void open_process_token(Marshaler& m, advapi32::SecurityStubs& s) {
    advapi32::nt_open_process_token(m, s, false);
}
void open_process_token_ex(Marshaler& m, advapi32::SecurityStubs& s) {
    advapi32::nt_open_process_token(m, s, true);
}
void open_thread_token(Marshaler& m, advapi32::SecurityStubs& s) {
    advapi32::nt_open_thread_token(m, s, false);
}
void open_thread_token_ex(Marshaler& m, advapi32::SecurityStubs& s) {
    advapi32::nt_open_thread_token(m, s, true);
}

}  // namespace

void add_token_open_service(NtdllExtManager& mgr, DllExports& exports,
                            u16& ordinal, const char* name, u16 stdcall_bytes) {
    const std::string_view n = name;
    TokenService service = n == "NtOpenProcessToken"     ? open_process_token
                         : n == "NtOpenProcessTokenEx"   ? open_process_token_ex
                         : n == "NtOpenThreadToken"      ? open_thread_token
                                                         : open_thread_token_ex;
    exports.entries.push_back(
        ExportEntry{name, ordinal++, token_handler(mgr, service), stdcall_bytes});
}

void append_token_service_exports(NtdllExtManager& mgr, DllExports& exports) {
    struct Row {
        const char* name;
        TokenService service;
        u16 stdcall_bytes;
    };
    static constexpr Row kRows[] = {
        {"NtQueryInformationToken", advapi32::nt_query_information_token, 20},
        {"NtAdjustPrivilegesToken", advapi32::nt_adjust_privileges_token, 24},
        {"NtAdjustGroupsToken", advapi32::nt_adjust_groups_token, 24},
        {"NtSetInformationToken", advapi32::nt_set_information_token, 16},
        {"NtDuplicateToken", advapi32::nt_duplicate_token, 24},
    };
    for (const Row& row : kRows) {
        exports.entries.push_back(ExportEntry{
            row.name, 0, token_handler(mgr, row.service), row.stdcall_bytes});
    }
}

} // namespace vitreo::winapi::ntdll
