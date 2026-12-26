// SPDX-License-Identifier: LGPL-2.1-only

/// @file lsa_policy.cpp
/// @brief The local LSA policy object: LsaOpenPolicy, LsaQueryInformationPolicy,
///        LsaClose and LsaFreeMemory (Learn ntsecapi.h).
///
/// Measured by tools/oracle_probe/lsa_policy_probe (.expected, x86 = x64) on a
/// workgroup machine:
///  - LsaOpenPolicy(NULL system, any OBJECT_ATTRIBUTES, access) succeeds and
///    writes a handle; the access requested is what later queries check;
///  - LsaQueryInformationPolicy: PolicyPrimaryDomainInformation (3) is the
///    workgroup name and no SID, PolicyAccountDomainInformation (5) the
///    computer name and the machine SID (S-1-5-21-x-y-z, the prefix of the
///    local user's SID), PolicyLsaServerRoleInformation (6)
///    PolicyServerRolePrimary, PolicyDnsDomainInformation (12) the workgroup
///    name with empty DNS / forest names (NULL buffers) and no SID; strings
///    are NUL-terminated (MaximumLength = Length + 2). These need
///    POLICY_VIEW_LOCAL_INFORMATION; without it STATUS_ACCESS_DENIED.
///    Classes 1, 2 and 4 are STATUS_ACCESS_DENIED for such a handle; 9, 10,
///    11 and 13 STATUS_INVALID_PARAMETER. The buffer pointer is NULL on
///    failure (13: untouched);
///  - LsaClose(NULL) is STATUS_INVALID_HANDLE; LsaFreeMemory(NULL) succeeds.
/// Not implemented: classes 7 and 8 (they succeed on Windows; their contents
/// are unmeasured), and a remote SystemName.

#include "winapi/advapi32/security/lsa_policy.hpp"

#include "winapi/advapi32/security/security.hpp"
#include "winapi/core/marshaler.hpp"

#include <atomic>
#include <cstring>
#include <functional>
#include <optional>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vitreo::winapi::inline advapi32 {

namespace {

constexpr u32 kStatusSuccess = 0;
constexpr u32 kStatusAccessDenied = 0xC0000022u;
constexpr u32 kStatusInvalidHandle = 0xC0000008u;
constexpr u32 kStatusInvalidParameter = 0xC000000Du;
constexpr u32 kStatusNoMemory = 0xC0000017u;
constexpr u32 kStatusNotImplemented = 0xC0000002u;
constexpr u32 kPolicyViewLocalInformation = 0x00000001u;
constexpr u32 kPolicyViewAuditInformation = 0x00000002u;
constexpr u32 kPolicyGetPrivateInformation = 0x00000004u;
constexpr u32 kPolicyServerRolePrimary = 3;

struct LsaState {
    std::mutex mutex;
    std::unordered_map<GuestAddr, u32> handles;   ///< policy handle -> granted access
    std::unordered_set<GuestAddr> buffers;        ///< what LsaFreeMemory may free
};
LsaState& state() {
    static LsaState s;
    return s;
}

/// The machine (account domain) SID: the synthetic user SID minus its RID.
std::vector<u8> machine_sid() {
    std::vector<u8> sid = SecurityStubs::synthetic_sid();
    if (sid.size() >= 12 && sid[1] > 0) {
        sid[1] = static_cast<u8>(sid[1] - 1);
        sid.resize(8 + 4u * sid[1]);
    }
    return sid;
}

/// Lays out one self-contained result block: the fixed structure first, then
/// the strings and SIDs it points at.
class Block {
public:
    Block(bool is64, u32 fixed) : is64_(is64), bytes_(fixed, 0) {}
    /// LSA_UNICODE_STRING at @p off: { USHORT Length, MaximumLength; PWSTR }.
    void string(u32 off, const std::u16string& text, bool null_when_empty) {
        const u16 length = static_cast<u16>(text.size() * 2);
        if (text.empty() && null_when_empty) return;  // all zero
        const u32 at = append(reinterpret_cast<const u8*>(text.c_str()), length + 2u);
        put16(off, length);
        put16(off + 2, static_cast<u16>(length + 2));
        fixups_.push_back({off + (is64_ ? 8u : 4u), at});
    }
    void pointer_to(u32 off, const std::vector<u8>& data) {
        fixups_.push_back({off, append(data.data(), static_cast<u32>(data.size()))});
    }
    void put32(u32 off, u32 v) { std::memcpy(bytes_.data() + off, &v, 4); }
    /// Write the block at @p base with every pointer resolved.
    bool write(Marshaler& m, GuestAddr base) {
        for (const auto& f : fixups_) {
            const u64 p = base + f.target;
            std::memcpy(bytes_.data() + f.slot, &p, is64_ ? 8 : 4);
        }
        return m.memory().write_bytes(base, bytes_.data(), bytes_.size()).is_ok();
    }
    [[nodiscard]] u32 size() const { return static_cast<u32>(bytes_.size()); }

private:
    struct Fixup { u32 slot; u32 target; };
    u32 append(const u8* data, u32 n) {
        const u32 at = (static_cast<u32>(bytes_.size()) + 7u) & ~7u;
        bytes_.resize(at + n, 0);
        std::memcpy(bytes_.data() + at, data, n);
        return at;
    }
    void put16(u32 off, u16 v) { std::memcpy(bytes_.data() + off, &v, 2); }
    bool is64_;
    std::vector<u8> bytes_;
    std::vector<Fixup> fixups_;
};

std::u16string widen(const std::string& s) { return std::u16string(s.begin(), s.end()); }

void report_once(const char* what) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED advapi32!LsaQueryInformationPolicy: %s\n", what);
    }
}

}  // namespace

void add_lsa_policy_exports(DllExports& exports, SecurityStubs& stubs,
                            std::function<std::string()> computer_name) {
    // NTSTATUS LsaOpenPolicy(PLSA_UNICODE_STRING SystemName,
    //   PLSA_OBJECT_ATTRIBUTES ObjectAttributes, ACCESS_MASK DesiredAccess,
    //   PLSA_HANDLE PolicyHandle)
    exports.entries.push_back({"LsaOpenPolicy", 0, [&stubs](Marshaler& m) {
        const GuestAddr system = m.arg_ptr(0);
        const u32 access = m.arg32(2);
        const GuestAddr out = m.arg_ptr(3);
        if (system != 0 && m.read_u16(system).value_or(0) != 0) {
            static std::atomic<bool> warned{false};
            if (!warned.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED advapi32!LsaOpenPolicy: remote SystemName\n");
            }
            if (out != 0) (void)m.write_ptr(out, 0);
            m.set_return(kStatusNotImplemented);
            return;
        }
        // The handle is a client context the caller never dereferences; a
        // small guest allocation gives it a unique pointer value.
        const GuestAddr handle = stubs.alloc_local_memory(8);
        if (handle == 0) {
            m.set_return(kStatusNoMemory);
            return;
        }
        {
            std::lock_guard lock(state().mutex);
            state().handles[handle] = access;
        }
        if (out == 0 || m.write_ptr(out, handle).is_err()) {
            m.set_return(0xC0000005u);
            return;
        }
        m.set_return(kStatusSuccess);
    }, 16});

    // NTSTATUS LsaClose(LSA_HANDLE ObjectHandle)
    exports.entries.push_back({"LsaClose", 0, [&stubs](Marshaler& m) {
        const GuestAddr handle = m.arg_ptr(0);
        bool known = false;
        {
            std::lock_guard lock(state().mutex);
            known = state().handles.erase(handle) != 0;
        }
        if (!known) {
            m.set_return(kStatusInvalidHandle);
            return;
        }
        stubs.free_local_memory(handle);
        m.set_return(kStatusSuccess);
    }, 4});

    // NTSTATUS LsaFreeMemory(PVOID Buffer)
    exports.entries.push_back({"LsaFreeMemory", 0, [&stubs](Marshaler& m) {
        const GuestAddr buffer = m.arg_ptr(0);
        if (buffer == 0) {
            m.set_return(kStatusSuccess);
            return;
        }
        bool known = false;
        {
            std::lock_guard lock(state().mutex);
            known = state().buffers.erase(buffer) != 0;
        }
        if (!known) {
            static std::atomic<bool> warned{false};
            if (!warned.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED advapi32!LsaFreeMemory: "
                                     "a buffer no LSA function returned\n");
            }
            m.set_return(kStatusInvalidParameter);
            return;
        }
        stubs.free_local_memory(buffer);
        m.set_return(kStatusSuccess);
    }, 4});

    // NTSTATUS LsaQueryInformationPolicy(LSA_HANDLE PolicyHandle,
    //   POLICY_INFORMATION_CLASS InformationClass, PVOID* Buffer)
    exports.entries.push_back({"LsaQueryInformationPolicy", 0,
        [&stubs, computer_name](Marshaler& m) {
        const GuestAddr handle = m.arg_ptr(0);
        const u32 info_class = m.arg32(1);
        const GuestAddr out = m.arg_ptr(2);
        const bool is64 = m.cpu_is_64bit();
        const u32 ptr = is64 ? 8u : 4u;
        const u32 ustr = is64 ? 16u : 8u;  // LSA_UNICODE_STRING
        u32 access = 0;
        bool known = false;
        {
            std::lock_guard lock(state().mutex);
            const auto it = state().handles.find(handle);
            if (it != state().handles.end()) { known = true; access = it->second; }
        }
        const auto fail = [&](u32 status) {
            if (out != 0) (void)m.write_ptr(out, 0);
            m.set_return(status);
        };
        if (!known) { fail(kStatusInvalidHandle); return; }
        u32 needed = kPolicyViewLocalInformation;
        switch (info_class) {
        case 1: case 2: needed = kPolicyViewAuditInformation; break;
        case 4: needed = kPolicyGetPrivateInformation; break;
        case 3: case 5: case 6: case 7: case 8: case 12: break;
        case 13: m.set_return(kStatusInvalidParameter); return;  // buffer untouched
        default: fail(kStatusInvalidParameter); return;
        }
        if ((access & needed) != needed) { fail(kStatusAccessDenied); return; }

        static const std::u16string kWorkgroup = u"WORKGROUP";  // NetGetJoinInformation's
        std::optional<Block> block;
        switch (info_class) {
        case 3:  // POLICY_PRIMARY_DOMAIN_INFO { Name; Sid }
            block.emplace(is64, ustr + ptr);
            block->string(0, kWorkgroup, false);
            break;
        case 5:  // POLICY_ACCOUNT_DOMAIN_INFO { DomainName; DomainSid }
            block.emplace(is64, ustr + ptr);
            block->string(0, widen(computer_name()), false);
            block->pointer_to(ustr, machine_sid());
            break;
        case 6:  // POLICY_LSA_SERVER_ROLE_INFO { LsaServerRole }
            block.emplace(is64, 4u);
            block->put32(0, kPolicyServerRolePrimary);
            break;
        case 12:  // POLICY_DNS_DOMAIN_INFO { Name, DnsDomainName, DnsForestName; GUID; Sid }
            block.emplace(is64, 3u * ustr + 16u + ptr);
            block->string(0, kWorkgroup, false);
            break;
        default:
            report_once(info_class == 7 ? "PolicyReplicaSourceInformation"
                        : info_class == 8 ? "PolicyDefaultQuotaInformation"
                                          : "information class needing private access");
            fail(kStatusNotImplemented);
            return;
        }
        const GuestAddr buffer = stubs.alloc_local_memory(block->size());
        if (buffer == 0) { fail(kStatusNoMemory); return; }
        if (!block->write(m, buffer)) {
            stubs.free_local_memory(buffer);
            fail(0xC0000005u);
            return;
        }
        {
            std::lock_guard lock(state().mutex);
            state().buffers.insert(buffer);
        }
        if (out == 0 || m.write_ptr(out, buffer).is_err()) {
            m.set_return(0xC0000005u);
            return;
        }
        m.set_return(kStatusSuccess);
    }, 12});
}

}  // namespace vitreo::winapi::advapi32
