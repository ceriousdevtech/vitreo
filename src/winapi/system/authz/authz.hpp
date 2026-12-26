// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file authz.hpp
/// @brief AUTHZ.dll: resource managers, client contexts and AuthzAccessCheck
/// over Vitreo's token model (advapi32 SecurityStubs).

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

#include <array>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline authz {

// =============================================================================
// AuthzManager
// =============================================================================

class AuthzManager {
public:
    AuthzManager() = default;
    ~AuthzManager() = default;

    AuthzManager(const AuthzManager&) = delete;
    AuthzManager& operator=(const AuthzManager&) = delete;

    /// The token model client contexts are built from.
    void set_security(SecurityStubs* security) noexcept { m_security = security; }

    /// FreeClaimDefinitions -- no-op
    void free_claim_definitions(u32 handle);

    /// InitializeClaimDictionary -- return success (TRUE)
    [[nodiscard]] u32 initialize_claim_dictionary(u32 dict_ptr);

    /// GetClaimDefinitions -- return 0
    [[nodiscard]] u32 get_claim_definitions(u32 token, u32 claims_ptr, u32 count_ptr);

    /// FreeClaimDictionary -- no-op
    void free_claim_dictionary(u32 dict_ptr);

    // ---- Authz exports (authz_access.cpp) ----
    void initialize_resource_manager(Marshaler& m);
    void free_resource_manager(Marshaler& m);
    void initialize_context_from_token(Marshaler& m);
    void initialize_context_from_sid(Marshaler& m);
    void free_context(Marshaler& m);
    void access_check(Marshaler& m);
    void cached_access_check(Marshaler& m);
    void free_handle(Marshaler& m);

    /// The SIDs and privileges an AUTHZ_CLIENT_CONTEXT_HANDLE carries.
    struct Principal {
        std::vector<u8> user;
        bool user_deny_only{false};
        struct Group {
            std::vector<u8> sid;
            u32 attributes{0};
        };
        std::vector<Group> groups;
        std::vector<std::vector<u8>> restricting;
        std::vector<u64> enabled_privileges;   ///< LUIDs (token contexts only)
    };

    /// One OBJECT_TYPE_LIST entry.
    struct ObjectType {
        u16 level{0};
        std::array<u8, 16> guid{};
    };

    /// A captured descriptor: owner and DACL as AuthzAccessCheck reads them.
    struct Descriptor {
        std::vector<u8> owner;
        bool dacl_present{false};
        bool dacl_null{false};
        std::vector<u8> dacl;
    };

    /// The access check itself, over captured inputs. `granted` / `errors`
    /// get one entry per object type (or one for the object). Returns 0, or
    /// the Win32 error that fails the whole call.
    [[nodiscard]] static u32 evaluate(const Principal& principal, u32 desired,
                                      const std::vector<u8>& principal_self,
                                      const std::vector<ObjectType>& types,
                                      const std::vector<Descriptor>& descriptors,
                                      std::vector<u32>& granted, std::vector<u32>& errors);

private:
    struct ResourceManager {
        u32 flags{0};
        u64 dynamic_access_check{0};
        u64 compute_dynamic_groups{0};
        u64 free_dynamic_groups{0};
    };
    struct ClientContext {
        u64 resource_manager{0};
        Principal principal;
    };
    struct CachedResults {
        ClientContext context;
        std::vector<Descriptor> descriptors;
    };

    /// Shared tail of AuthzAccessCheck and AuthzCachedAccessCheck: read the
    /// request, evaluate, write the reply. `results_out` (0 = none) receives
    /// a cached-results handle.
    void check_and_reply(Marshaler& m, const ClientContext& context,
                         std::vector<Descriptor> descriptors, GuestAddr request,
                         GuestAddr reply, GuestAddr results_out, bool cached);
    [[nodiscard]] u64 new_handle() { return m_next_handle += 0x10; }

    SecurityStubs* m_security{nullptr};
    std::mutex m_mutex;
    std::unordered_map<u64, ResourceManager> m_resource_managers;
    std::unordered_map<u64, ClientContext> m_contexts;
    std::unordered_map<u64, CachedResults> m_results;
    u64 m_next_handle{0x7A000000};
};

/// Create AUTHZ.dll export thunks
DllExports create_authz_thunks(AuthzManager& mgr);

} // namespace vitreo::winapi::authz
