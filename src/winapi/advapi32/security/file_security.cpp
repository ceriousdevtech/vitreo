// SPDX-License-Identifier: LGPL-2.1-only

/// @file file_security.cpp
/// @brief Guest-facing glue of the file security contract (file_security.hpp).

#include "winapi/advapi32/security/file_security.hpp"

#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/win32_full_path.hpp"
#include "winapi/advapi32/security/sddl.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::file_security {

namespace {

constexpr u32 kInvalidAcl = 1336;              // ERROR_INVALID_ACL
constexpr u32 kInvalidSecurityDescr = 1338;    // ERROR_INVALID_SECURITY_DESCR
constexpr u32 kReadControl = 0x00020000u;
constexpr u32 kWriteDac = 0x00040000u;
constexpr u32 kWriteOwner = 0x00080000u;
constexpr u32 kAccessSystemSecurity = 0x01000000u;

/// RtlValidAcl: revision 2..4, AclSize >= 8 and AceCount ACEs inside it.
bool kernel_acl(const std::vector<u8>& bytes, u8& revision,
                std::vector<std::vector<u8>>& aces) {
    if (bytes.size() < 8) return false;
    if (bytes[0] < 2 || bytes[0] > 4) return false;
    return named_sd::parse_acl(bytes, revision, aces);
}

}  // namespace

u32 capture_descriptor(Marshaler& m, GuestAddr sd, named_sd::Parts& out) {
    out = named_sd::Parts{};
    if (sd == 0) return kInvalidSecurityDescr;
    sddl::SdView view;
    const u32 e = sddl::capture_guest_sd(m, sd, view);
    if (e == error_codes::ERROR_NOACCESS) return e;
    if (e != error_codes::ERROR_SUCCESS) {
        // A present ACL shorter than its header is an invalid ACL (the
        // all-zero ACL: sfs_zero -> 1336); anything else is the descriptor.
        return e == kInvalidSecurityDescr ? kInvalidAcl : kInvalidSecurityDescr;
    }
    out.owner = view.owner;
    out.group = view.group;
    out.control = static_cast<u16>(view.control & (named_sd::kSeDaclAutoInherited |
                                                   named_sd::kSeSaclAutoInherited |
                                                   named_sd::kSeDaclProtected |
                                                   named_sd::kSeSaclProtected));
    out.dacl_present = view.dacl_present;
    out.dacl_null = view.dacl_null;
    if (view.dacl_present && !view.dacl_null &&
        !kernel_acl(view.dacl, out.dacl_revision, out.dacl)) {
        return kInvalidAcl;
    }
    out.sacl_present = view.sacl_present;
    out.sacl_null = view.sacl_null;
    if (view.sacl_present && !view.sacl_null &&
        !kernel_acl(view.sacl, out.sacl_revision, out.sacl)) {
        return kInvalidAcl;
    }
    return error_codes::ERROR_SUCCESS;
}

u32 capture_security_attributes(Marshaler& m, GuestAddr sa, named_sd::Parts& out,
                                bool& present) {
    present = false;
    if (sa == 0) return error_codes::ERROR_SUCCESS;
    // SECURITY_ATTRIBUTES { DWORD nLength; LPVOID lpSecurityDescriptor;
    // BOOL bInheritHandle; } -- the pointer is at +4 (x86) / +8 (x64).
    const auto sd = m.read_ptr(sa + (m.cpu_is_64bit() ? 8u : 4u));
    if (sd.is_err()) return error_codes::ERROR_NOACCESS;
    if (sd.value() == 0) return error_codes::ERROR_SUCCESS;
    present = true;
    return capture_descriptor(m, static_cast<GuestAddr>(sd.value()), out);
}

u32 read_aclapi_acl(Marshaler& m, GuestAddr acl, u8& revision,
                    std::vector<std::vector<u8>>& aces) {
    aces.clear();
    const auto rev = m.read_u8(acl);
    const auto count = m.read_u16(acl + 4);
    if (rev.is_err() || count.is_err()) return error_codes::ERROR_NOACCESS;
    // AclRevision 0..4 are accepted, 5..7 are not (rev0..rev7).
    if (rev.value() > 4) return kInvalidAcl;
    revision = rev.value() < 2 ? 2 : rev.value();
    GuestAddr at = acl + 8;
    for (u16 i = 0; i < count.value(); ++i) {
        const auto size = m.read_u16(at + 2);
        if (size.is_err()) return error_codes::ERROR_NOACCESS;
        // count2_one: the slot after the last real ACE is all zero and ends
        // the list; cut_ace: AclSize shorter than the ACE does not.
        if (size.value() < 8) break;
        std::vector<u8> ace(size.value());
        if (m.memory().read_bytes(at, ace.data(), ace.size()).is_err()) {
            return error_codes::ERROR_NOACCESS;
        }
        aces.push_back(std::move(ace));
        at += size.value();
    }
    return error_codes::ERROR_SUCCESS;
}

u32 precheck_create(SecurityStubs* stubs, const named_sd::Parts& supplied) {
    if (stubs == nullptr) return error_codes::ERROR_SUCCESS;
    return named_sd::check_new_file_sd(supplied, stubs->principal());
}

u32 begin_create(Marshaler& m, GuestAddr sa, SecurityStubs* stubs, named_sd::Parts& supplied,
                 bool& present) {
    if (const u32 e = capture_security_attributes(m, sa, supplied, present);
        e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    return present ? precheck_create(stubs, supplied) : error_codes::ERROR_SUCCESS;
}

u32 assign_created(SecurityStubs* stubs, capsule::Vfs& vfs, const std::string& path,
                   bool is_directory, const named_sd::Parts& supplied) {
    if (stubs == nullptr) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED kernel32!CreateFile: lpSecurityDescriptor "
                         "without a process token (no security state wired)\n");
        }
        return error_codes::ERROR_CALL_NOT_IMPLEMENTED;
    }
    const named_sd::Principal who = stubs->principal();
    const u32 e = named_sd::assign_new_file_sd(vfs, path, is_directory, &supplied, who);
    if (e == error_codes::ERROR_SUCCESS && supplied.dacl_present) {
        named_sd::Parts stored;
        if (named_sd::effective_file_sd(vfs, path, who, stored) == error_codes::ERROR_SUCCESS) {
            note_unenforced(path, stored, who);
        }
    }
    return e;
}

void before_move(SecurityStubs* stubs, capsule::Vfs& vfs, const std::string& src,
                 const std::string& dst) {
    if (stubs == nullptr) return;
    auto parent = [&vfs](const std::string& p) {
        auto full = capsule::win32_full_path(p, vfs.cwd());
        std::string s = full ? full->path : p;
        for (char& c : s) {
            if (c == '/') c = '\\';
            else if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        }
        while (s.size() > 3 && s.back() == '\\') s.pop_back();
        const usize slash = s.find_last_of('\\');
        return slash == std::string::npos ? std::string{} : s.substr(0, slash);
    };
    if (parent(src) == parent(dst)) return;
    named_sd::materialize_file_sd(vfs, src, stubs->principal());
}

u32 query_access_needed(u32 info) noexcept {
    u32 need = 0;
    if (info & (named_sd::kOwner | named_sd::kGroup | named_sd::kDacl | named_sd::kLabel |
                named_sd::kAttribute | named_sd::kScope | named_sd::kTrustLabel)) {
        need |= kReadControl;
    }
    if (info & named_sd::kSacl) need |= kAccessSystemSecurity;
    return need;
}

u32 set_access_needed(u32 info) noexcept {
    u32 need = 0;
    if (info & named_sd::kDacl) need |= kWriteDac;
    if (info & (named_sd::kOwner | named_sd::kGroup | named_sd::kLabel)) need |= kWriteOwner;
    if (info & (named_sd::kSacl | named_sd::kAttribute | named_sd::kScope)) {
        need |= kAccessSystemSecurity;
    }
    return need;
}

void note_unenforced(const std::string& path, const named_sd::Parts& parts,
                     const named_sd::Principal& who) {
    if (!parts.dacl_present || parts.dacl_null) return;
    constexpr u32 kFileGenericRead = 0x00120089u;
    constexpr u32 kFileGenericWrite = 0x00120116u;
    const u32 granted = named_sd::effective_rights(parts.dacl, who.user, who.alias_groups);
    const u32 wanted = kFileGenericRead | kFileGenericWrite;
    if ((granted & wanted) == wanted) return;
    static std::atomic<bool> said{false};
    if (said.exchange(true)) return;
    std::fprintf(stderr,
                 "[vitreo] UNENFORCED file access check: \"%s\" now grants this token only "
                 "0x%x of FILE_GENERIC_READ|WRITE; Vitreo does not access-check opens against "
                 "file DACLs, so a denial Windows would "
                 "report is not reported. Said once per process.\n",
                 path.c_str(), granted & wanted);
}

}  // namespace vitreo::winapi::file_security
