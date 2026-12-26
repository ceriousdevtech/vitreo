// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ncrypt.hpp
/// @brief NCrypt.dll software key storage provider.

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

#include <string>

namespace vitreo::winapi::inline ncrypt {

/// Build the NCrypt.dll thunk table.
struct NcryptServices {
    std::string capsule_root;
    Crypt32Manager* protector{nullptr};
    SecurityStubs* security{nullptr};
};
DllExports create_ncrypt_thunks(NcryptServices services = {});

} // namespace vitreo::winapi::ncrypt
