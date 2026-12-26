// SPDX-License-Identifier: LGPL-2.1-only
/// @file authz.cpp
/// @brief AUTHZ.dll export table (the access-check contracts live in authz_access.cpp)

#include "authz.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

namespace vitreo::winapi::inline authz {

// =============================================================================
// AuthzManager Implementation
// =============================================================================

void AuthzManager::free_claim_definitions(u32 /*handle*/) {
    // no-op
}

u32 AuthzManager::initialize_claim_dictionary(u32 /*dict_ptr*/) {
    return 1; // TRUE -- success
}

u32 AuthzManager::get_claim_definitions(u32 /*token*/, u32 /*claims_ptr*/,
                                        u32 /*count_ptr*/) {
    return 0;
}

void AuthzManager::free_claim_dictionary(u32 /*dict_ptr*/) {
    // no-op
}

// =============================================================================
// Win32 Thunk Implementations
// =============================================================================

static void impl_FreeClaimDefinitions(Marshaler& m, AuthzManager& mgr) {
    mgr.free_claim_definitions(static_cast<u32>(m.arg(0)));
    m.set_return(0);
}

static void impl_InitializeClaimDictionary(Marshaler& m, AuthzManager& mgr) {
    u32 rc = mgr.initialize_claim_dictionary(static_cast<u32>(m.arg(0)));
    m.set_return(rc);
}

static void impl_GetClaimDefinitions(Marshaler& m, AuthzManager& mgr) {
    u32 rc = mgr.get_claim_definitions(
        static_cast<u32>(m.arg(0)),
        static_cast<u32>(m.arg(1)),
        static_cast<u32>(m.arg(2)));
    m.set_return(rc);
}

static void impl_FreeClaimDictionary(Marshaler& m, AuthzManager& mgr) {
    mgr.free_claim_dictionary(static_cast<u32>(m.arg(0)));
    m.set_return(0);
}

static void impl_AuthzInitializeResourceManager(Marshaler& m, AuthzManager& mgr) { mgr.initialize_resource_manager(m); }
static void impl_AuthzFreeResourceManager(Marshaler& m, AuthzManager& mgr) { mgr.free_resource_manager(m); }
static void impl_AuthzInitializeContextFromToken(Marshaler& m, AuthzManager& mgr) { mgr.initialize_context_from_token(m); }
static void impl_AuthzInitializeContextFromSid(Marshaler& m, AuthzManager& mgr) { mgr.initialize_context_from_sid(m); }
static void impl_AuthzFreeContext(Marshaler& m, AuthzManager& mgr) { mgr.free_context(m); }
static void impl_AuthzAccessCheck(Marshaler& m, AuthzManager& mgr) { mgr.access_check(m); }
static void impl_AuthzCachedAccessCheck(Marshaler& m, AuthzManager& mgr) { mgr.cached_access_check(m); }
static void impl_AuthzFreeHandle(Marshaler& m, AuthzManager& mgr) { mgr.free_handle(m); }

namespace {
// stdcall byte counts: the SDK's x86 Authz.lib decorations.
constexpr ExportRow<AuthzManager> kAuthzExports[] = {
    row<AuthzManager, impl_FreeClaimDefinitions>("FreeClaimDefinitions", 1, 4),
    row<AuthzManager, impl_InitializeClaimDictionary>("InitializeClaimDictionary", 2, 4),
    row<AuthzManager, impl_GetClaimDefinitions>("GetClaimDefinitions", 3, 12),
    row<AuthzManager, impl_FreeClaimDictionary>("FreeClaimDictionary", 4, 4),
    row<AuthzManager, impl_AuthzInitializeResourceManager>("AuthzInitializeResourceManager", 0, 24),
    row<AuthzManager, impl_AuthzFreeResourceManager>("AuthzFreeResourceManager", 0, 4),
    row<AuthzManager, impl_AuthzInitializeContextFromToken>("AuthzInitializeContextFromToken", 0, 32),
    row<AuthzManager, impl_AuthzInitializeContextFromSid>("AuthzInitializeContextFromSid", 0, 32),
    row<AuthzManager, impl_AuthzFreeContext>("AuthzFreeContext", 0, 4),
    row<AuthzManager, impl_AuthzAccessCheck>("AuthzAccessCheck", 0, 36),
    row<AuthzManager, impl_AuthzCachedAccessCheck>("AuthzCachedAccessCheck", 0, 20),
    row<AuthzManager, impl_AuthzFreeHandle>("AuthzFreeHandle", 0, 4),
};
}  // namespace

// =============================================================================
// Export Table Factory
// =============================================================================

DllExports create_authz_thunks(AuthzManager& mgr) {
    DllExports exports;
    exports.entries.reserve(12);

    append_rows(exports, kAuthzExports, mgr);

    return exports;
}

} // namespace vitreo::winapi::authz
