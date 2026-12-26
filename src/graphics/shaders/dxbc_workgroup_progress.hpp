// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

namespace vitreo::graphics {

struct DxbcContainer;

namespace dxbc_spirv_detail {

/// Whether each logical workgroup can complete under an ordered schedule.
/// Fence convergence is a separate proof. Unsupported control flow is refused.
[[nodiscard]] bool prove_ordered_workgroup_progress(const DxbcContainer& shader);

}  // namespace dxbc_spirv_detail
}  // namespace vitreo::graphics
