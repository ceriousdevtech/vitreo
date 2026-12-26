// SPDX-License-Identifier: LGPL-2.1-only

/// @file security_store.cpp
/// @brief Persistent per-object security descriptors (see security_store.hpp).

#include "capsule/vfs/security_store.hpp"

#include "capsule/vfs/vfs.hpp"

#include <cerrno>

#if defined(__APPLE__)
#include <sys/xattr.h>
#endif

namespace vitreo::capsule::security_store {

namespace {

constexpr const char* kXattr = "com.vitreo.security_descriptor";

#if defined(__APPLE__)
Status from_errno(int e) {
    if (e == ENOENT || e == ENOTDIR) return Status::NotFound;
    if (e == EACCES || e == EPERM) return Status::AccessDenied;
    return Status::NotSupported;
}
#endif

}  // namespace

Status load(Vfs& vfs, std::string_view path, std::vector<u8>& descriptor, bool& found) {
    found = false;
    descriptor.clear();
    auto host = vfs.resolve_host_path(path);
    if (host.is_err()) return Status::NotFound;
#if defined(__APPLE__)
    const ssize_t size = ::getxattr(host.value().c_str(), kXattr, nullptr, 0, 0, 0);
    if (size < 0) {
        if (errno == ENOATTR) return Status::Ok;
        return from_errno(errno);
    }
    // A SECURITY_DESCRIPTOR is at least its 20-byte header; a shorter value
    // is a torn write and reads as "no descriptor of its own".
    if (size < 20) return Status::Ok;
    if (size > (1 << 20)) return Status::TooLarge;
    descriptor.resize(static_cast<usize>(size));
    const ssize_t got = ::getxattr(host.value().c_str(), kXattr, descriptor.data(),
                                   descriptor.size(), 0, 0);
    if (got != size) {
        descriptor.clear();
        return Status::ReadFault;
    }
    found = true;
    return Status::Ok;
#else
    return Status::NotSupported;
#endif
}

Status store(Vfs& vfs, std::string_view path, const std::vector<u8>& descriptor) {
    auto host = vfs.resolve_host_path(path);
    if (host.is_err()) return Status::NotFound;
#if defined(__APPLE__)
    if (::setxattr(host.value().c_str(), kXattr, descriptor.data(), descriptor.size(), 0, 0) == 0) {
        return Status::Ok;
    }
    return from_errno(errno);
#else
    (void)descriptor;
    return Status::NotSupported;
#endif
}

Status erase(Vfs& vfs, std::string_view path) {
    auto host = vfs.resolve_host_path(path);
    if (host.is_err()) return Status::NotFound;
#if defined(__APPLE__)
    if (::removexattr(host.value().c_str(), kXattr, 0) == 0 || errno == ENOATTR) {
        return Status::Ok;
    }
    return from_errno(errno);
#else
    return Status::NotSupported;
#endif
}

}  // namespace vitreo::capsule::security_store
