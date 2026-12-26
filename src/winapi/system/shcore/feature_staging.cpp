// SPDX-License-Identifier: LGPL-2.1-only

/// @file feature_staging.cpp
/// @brief See feature_staging.hpp.
///
/// Source: featurestagingapi.h (Windows SDK 10.0.26100; every function is
/// __stdcall per the x86 shcore.lib decorations @8 / @16 / @12 / @4) and
/// Learn, which documents the API as infrastructure-only and leaves every
/// result open. Measured (tools/oracle_probe/ui_staples_probe.c "feat",
/// x86 = x64): a feature with no staging configuration is
/// FEATURE_ENABLED_STATE_DEFAULT for every FEATURE_CHANGE_TIME (any value);
/// RecordFeatureUsage has no caller-visible effect; Subscribe stores a
/// distinct non-NULL subscription per call; Unsubscribe accepts it and
/// NULL; nothing touches the last error.
///
/// Vitreo carries no feature-staging configuration (no velocity store), so
/// every feature is in its default state and never changes: a subscription
/// is real but its callback has nothing to report.

#include "winapi/system/shcore/feature_staging.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

#include <atomic>
#include <mutex>
#include <set>

namespace vitreo::winapi::inline shcore {

namespace {

constexpr u32 kFeatureEnabledStateDefault = 0;  // FEATURE_ENABLED_STATE_DEFAULT

struct Subscriptions {
    std::mutex lock;
    std::set<u64> live;
    std::atomic<u64> next{0x10};
};

Subscriptions& subscriptions() {
    static Subscriptions s;
    return s;
}

// FEATURE_ENABLED_STATE GetFeatureEnabledState(UINT32 featureId,
// FEATURE_CHANGE_TIME changeTime)
void get_feature_enabled_state(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg(1);
    m.set_return(kFeatureEnabledStateDefault);
}

// void RecordFeatureUsage(UINT32 featureId, UINT32 kind, UINT32 addend,
// PCSTR originName): usage telemetry, nothing the caller can observe.
void record_feature_usage(Marshaler& m) {
    for (u32 i = 0; i < 4; ++i) (void)m.arg(i);
}

// void SubscribeFeatureStateChangeNotification(
//     FEATURE_STATE_CHANGE_SUBSCRIPTION* subscription,
//     PFEATURE_STATE_CHANGE_CALLBACK callback, void* context)
void subscribe_feature_state_change_notification(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(0);
    (void)m.arg_ptr(1);
    (void)m.arg_ptr(2);
    auto& s = subscriptions();
    // An opaque, pointer-aligned token distinct per subscription.
    const u64 token = s.next.fetch_add(0x10);
    {
        std::lock_guard guard(s.lock);
        s.live.insert(token);
    }
    if (m.write_ptr(out, token).is_err()) {
        std::lock_guard guard(s.lock);
        s.live.erase(token);
        (void)m.raise_access_violation(true, out);
    }
}

// void UnsubscribeFeatureStateChangeNotification(
//     FEATURE_STATE_CHANGE_SUBSCRIPTION subscription)
void unsubscribe_feature_state_change_notification(Marshaler& m) {
    const u64 token = m.arg_ptr(0);
    auto& s = subscriptions();
    std::lock_guard guard(s.lock);
    s.live.erase(token);
}

constexpr ExportRow<void> kFeatureStagingExports[] = {
    row<void, get_feature_enabled_state>("GetFeatureEnabledState", 0, 8),
    row<void, record_feature_usage>("RecordFeatureUsage", 0, 16),
    row<void, subscribe_feature_state_change_notification>("SubscribeFeatureStateChangeNotification", 0, 12),
    row<void, unsubscribe_feature_state_change_notification>("UnsubscribeFeatureStateChangeNotification", 0, 4),
};

}  // namespace

DllExports create_shcore_feature_staging_exports() {
    DllExports exports;
    append_rows(exports, kFeatureStagingExports);
    return exports;
}

}  // namespace vitreo::winapi::shcore
