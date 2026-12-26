/// @file hive.cpp
/// @brief Registry hive helpers (REG-001)

#include "capsule/registry/hive.hpp"

#include <vitreo/case_fold.hpp>

namespace vitreo::capsule {

// =============================================================================
// RegCaseInsensitive
// =============================================================================

bool RegCaseInsensitive::operator()(const std::wstring& a, const std::wstring& b) const {
    return ordinal_icompare(a, b) < 0;
}

// =============================================================================
// split_reg_path
// =============================================================================

std::vector<std::wstring> split_reg_path(std::wstring_view path) {
    std::vector<std::wstring> parts;
    std::wstring_view::size_type start = 0;

    // Skip leading backslash
    while (start < path.size() && path[start] == L'\\') {
        ++start;
    }

    while (start < path.size()) {
        auto pos = path.find(L'\\', start);
        if (pos == std::wstring_view::npos) {
            parts.emplace_back(path.substr(start));
            break;
        }
        if (pos > start) {
            parts.emplace_back(path.substr(start, pos - start));
        }
        start = pos + 1;
    }

    return parts;
}

} // namespace vitreo::capsule
