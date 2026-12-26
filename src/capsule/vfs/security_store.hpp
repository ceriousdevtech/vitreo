// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file security_store.hpp
/// @brief Persistent per-object security descriptors of the capsule drives.
///
/// NTFS keeps a security descriptor with every file and directory. The
/// capsule keeps the self-relative descriptor of an object that has one of
/// its own in the host object's extended attribute
/// `com.vitreo.security_descriptor`, so it lives in the capsule's drive
/// tree, survives restarts, moves with a rename (NTFS: a move keeps the
/// descriptor, file_security_probe "moved") and dies with the object. An
/// object without the attribute has the descriptor Windows would have
/// assigned when it was created under its current parent; computing that is
/// the security model's job (winapi named_sd), not the store's.
///
/// The store only moves bytes: it neither parses nor validates them.

#include <vitreo/common.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace vitreo::capsule {

class Vfs;

namespace security_store {

enum class Status {
    Ok,
    NotFound,      ///< the object does not exist / does not resolve
    AccessDenied,  ///< the host refused the attribute
    NotSupported,  ///< the host volume keeps no extended attributes
    ReadFault,     ///< the attribute changed while it was read
    TooLarge,      ///< larger than any descriptor (> 1 MiB)
};

/// The stored descriptor of @p path. @p found is false (and Status::Ok) when
/// the object has none of its own.
[[nodiscard]] Status load(Vfs& vfs, std::string_view path,
                          std::vector<u8>& descriptor, bool& found);

/// Store @p descriptor as the object's own.
[[nodiscard]] Status store(Vfs& vfs, std::string_view path,
                           const std::vector<u8>& descriptor);

/// Drop the object's own descriptor (it then inherits again).
[[nodiscard]] Status erase(Vfs& vfs, std::string_view path);

}  // namespace security_store
}  // namespace vitreo::capsule
