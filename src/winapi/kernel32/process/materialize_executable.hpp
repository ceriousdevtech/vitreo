#pragma once

/// @file materialize_executable.hpp
/// @brief Host copy of a capsule executable, shared by CreateProcess and the
///        service control manager.

#include <vitreo/common.hpp>
#include "capsule/vfs/filesystem.hpp"

#include <string>

namespace vitreo::capsule {
class Vfs;
}

namespace vitreo::winapi::inline kernel32 {

/// Copy a capsule file (generated system images included) to a host
/// temporary executable and return its host path.
Result<std::string, capsule::VfsError> materialize_guest_executable(
    capsule::Vfs& vfs, const std::string& guest_path);

} // namespace vitreo::winapi::kernel32
