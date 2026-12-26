// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file feature_staging.hpp
/// @brief shcore.dll's feature-staging exports (featurestagingapi.h,
///        api-ms-win-core-featurestaging-l1-1-*): GetFeatureEnabledState,
///        RecordFeatureUsage, SubscribeFeatureStateChangeNotification and
///        UnsubscribeFeatureStateChangeNotification.

#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline shcore {

[[nodiscard]] DllExports create_shcore_feature_staging_exports();

}  // namespace vitreo::winapi::shcore
