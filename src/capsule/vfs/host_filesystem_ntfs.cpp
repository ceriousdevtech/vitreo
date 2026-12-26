/// @file host_filesystem_ntfs.cpp
/// @brief HostFileSystem's NTFS-view hooks: file IDs from the capsule
///        NtfsStore and USN journaling of changes made through the VFS.

#include "host_filesystem.hpp"
#include "ntfs_store.hpp"

#include <vitreo/filetime.hpp>

#include <sys/stat.h>
#include <sys/xattr.h>

namespace vitreo::capsule {

namespace {

std::optional<u32> read_dos_attrs_raw(const std::string& host_path) {
    u32 v = 0;
    const ssize_t n = ::getxattr(host_path.c_str(), "com.vitreo.dosattrib", &v, sizeof v, 0, XATTR_NOFOLLOW);
    if (n != static_cast<ssize_t>(sizeof v)) return std::nullopt;
    return v;
}

/// The store keeps the change time as the FILETIME FileInfo reports.
i64 ctime_ns(const struct stat& st) {
    return static_cast<i64>(filetime_from_timespec(st.st_ctimespec));
}

}  // namespace

bool HostFileSystem::enable_ntfs_view(const std::string& meta_dir) {
    if (auto existing = ntfs::store_for_root(root_)) {
        ntfs_ = existing;
        return true;
    }
    ntfs_ = ntfs::NtfsStore::open(meta_dir, root_);
    ntfs::register_store(ntfs_);
    return ntfs_ != nullptr;
}

Result<FileInfo, VfsError> HostFileSystem::lstat_host(const std::string& host_path) const {
    struct stat st{};
    if (::lstat(host_path.c_str(), &st) != 0) {
        return Result<FileInfo, VfsError>::err(errno_to_vfs_error(errno));
    }
    FileInfo info = stat_to_file_info(st, read_dos_attrs_raw(host_path));
    if (S_ISLNK(st.st_mode)) {
        info.attributes = info.attributes | FileAttributes::ReparsePoint;
    }
    return Result<FileInfo, VfsError>::ok(info);
}

std::optional<ntfs::ChangeTarget> HostFileSystem::ntfs_target(const std::string& host_path) const {
    if (!ntfs_ || host_path == root_ || host_path.size() <= root_.size()) return std::nullopt;
    struct stat st{};
    if (::lstat(host_path.c_str(), &st) != 0) return std::nullopt;
    const usize slash = host_path.find_last_of('/');
    if (slash == std::string::npos) return std::nullopt;
    const std::string parent = slash < root_.size() ? root_ : host_path.substr(0, slash);
    struct stat pst{};
    if (::lstat(parent.c_str(), &pst) != 0) return std::nullopt;
    ntfs::ChangeTarget t;
    const auto frn = ntfs_->frn_for(static_cast<u64>(st.st_dev), static_cast<u64>(st.st_ino), S_ISDIR(st.st_mode));
    const auto pfrn = ntfs_->frn_for(static_cast<u64>(pst.st_dev), static_cast<u64>(pst.st_ino), true);
    if (!frn || !pfrn) return std::nullopt;
    t.frn = *frn;
    t.parent_frn = *pfrn;
    t.name = ntfs::utf16_name(std::string_view(host_path).substr(slash + 1));
    FileInfo info = stat_to_file_info(st, read_dos_attrs_raw(host_path));
    u32 attrs = static_cast<u32>(info.attributes);
    if (S_ISLNK(st.st_mode)) attrs |= static_cast<u32>(FileAttributes::ReparsePoint);
    t.attributes = attrs;
    return t;
}

void HostFileSystem::ntfs_remember(const std::string& host_path) {
    if (!ntfs_) return;
    auto t = ntfs_target(host_path);
    struct stat st{};
    if (!t || ::lstat(host_path.c_str(), &st) != 0) return;
    ntfs_->remember_state(t->frn, t->parent_frn, t->name, ctime_ns(st),
                          static_cast<u64>(st.st_size), S_ISDIR(st.st_mode));
}

void HostFileSystem::ntfs_note_path(const std::string& host_path, u32 reason, bool close_now) {
    if (!ntfs_) return;
    if (auto t = ntfs_target(host_path)) {
        ntfs_->note(*t, reason, close_now);
        ntfs_remember(host_path);
    }
}

void HostFileSystem::ntfs_note_handle(OpenFileState& state, u32 reason) {
    if (!ntfs_ || !state.ntfs_frn) return;
    state.ntfs_reasons |= reason;
    const std::string host_path = to_host_path(state.path);
    if (auto t = ntfs_target(host_path); t && t->frn == state.ntfs_frn) {
        ntfs_->note(*t, reason, false);
    }
}

}  // namespace vitreo::capsule
