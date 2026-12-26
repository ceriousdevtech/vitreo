// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file user_code_segment.hpp
/// @brief Windows user code-segment transitions (Intel SDM Vol. 3, IA-32e).

#include <vitreo/types.hpp>
#include "../state/cpu_state.hpp"

namespace vitreo::cpu {

inline constexpr u16 kLongModeCodeSelector = 0x33;

// Selector values are measured by tools/oracle_probe/far_mode_probe.c.
inline constexpr u16 kCompatibilityCodeSelector = 0x23;

inline void load_user_code_segment(CpuState& cpu, u16 selector) noexcept {
    if (selector == kLongModeCodeSelector) {
        cpu.mode = CpuMode::Long;
        cpu.seg.cs_desc = SegmentDescriptor::code64();
        cpu.seg.cs_desc.dpl = 3;
    } else if (selector == kCompatibilityCodeSelector) {
        cpu.mode = CpuMode::Protected;
        cpu.seg.cs_desc = SegmentDescriptor::flat_code32();
        cpu.seg.cs_desc.dpl = 3;
    }
    cpu.seg.set(SegIndex::CS, selector);
}

}  // namespace vitreo::cpu
