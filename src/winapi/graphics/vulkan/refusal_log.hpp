// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file refusal_log.hpp
/// @brief Refused Vulkan calls name themselves. An application only reports
///        a generic graphics error and exits, so each refusal is logged when
///        it happens, without a switch to turn on first.

#include <vitreo/common.hpp>
#include "winapi/graphics/vulkan/vulkan_switches.hpp"

#include <atomic>
#include <source_location>

namespace vitreo::winapi::inline vulkan {

/// Whether to print this refusal: always for the first ones of the process
/// (an application can repeat a refused call every frame), and every one
/// under VITREO_VULKAN_DIAG.
inline bool log_refusal() {
    static std::atomic<u32> logged{0};
    if (switches::vulkan::vulkan_diag.enabled()) return true;
    return logged.load(std::memory_order_relaxed) < 256 && logged.fetch_add(1, std::memory_order_relaxed) < 256;
}

/// A command buffer's "a recorded command was refused", remembering where:
/// the refusal otherwise surfaces only as vkEndCommandBuffer's VK_ERROR_UNKNOWN.
class RecordingFailure {
public:
    RecordingFailure(bool failed = false, std::source_location at = std::source_location::current())
        : m_line(failed ? at.line() : 0), m_file(at.file_name()) {}
    operator bool() const { return m_line != 0; }
    [[nodiscard]] const char* file() const { return m_file; }
    [[nodiscard]] u32 line() const { return m_line; }

private:
    u32 m_line;
    const char* m_file;
};

}  // namespace vitreo::winapi::inline vulkan
