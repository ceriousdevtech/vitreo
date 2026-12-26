/// @file vfs.cpp
/// @brief Virtual Filesystem implementation

#include "vfs.hpp"
#include "vitreo/case_fold.hpp"
#include "capsule/vfs/path_encoding.hpp"
#include "capsule/vfs/win32_full_path.hpp"
#include "capsule/vfs/win32_namespace_path.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <uuid/uuid.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <limits>
#include <mutex>
#include <unordered_set>

namespace vitreo::capsule {

namespace {

/// Vitreo's own RFC 4122 name-space UUID for volume names.
constexpr std::array<u8, 16> kVolumeNamespace = {
    0x23, 0x80, 0x25, 0x5b, 0xc3, 0x0e, 0x4d, 0x3c,
    0xac, 0xea, 0x2c, 0x65, 0xbb, 0x11, 0x35, 0xb8};

constexpr std::string_view kGuidPrefix = "\\\\?\\Volume";
constexpr usize kGuidChars = 38;  // "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}"

/// The host volume holding @p host_path: its UUID when the filesystem has
/// one (getattrlist ATTR_VOL_UUID on the mount point), else its mount point.
std::string host_volume_identity(const std::string& host_path) {
    struct statfs fs {};
    if (::statfs(host_path.c_str(), &fs) != 0) return {};
    struct attrlist request {};
    request.bitmapcount = ATTR_BIT_MAP_COUNT;
    request.volattr = ATTR_VOL_INFO | ATTR_VOL_UUID;
    struct [[gnu::packed]] {
        u32 length;
        uuid_t uuid;
    } reply{};
    if (::getattrlist(fs.f_mntonname, &request, &reply, sizeof(reply), 0) == 0) {
        static constexpr uuid_t kNull = {};
        if (std::memcmp(reply.uuid, kNull, sizeof(uuid_t)) != 0) {
            return "uuid:" + std::string(reinterpret_cast<const char*>(reply.uuid), sizeof(uuid_t));
        }
    }
    return std::string("mnt:") + fs.f_mntonname;
}

/// The name the drive's UUID is derived from: the letter, then for a
/// host-backed drive the host volume and its canonical root directory.
std::string volume_name_seed(IFileSystem& fs, char letter) {
    std::string seed(1, letter);
    auto host = fs.resolve_host_path("");
    if (host.is_err()) return seed;
    std::string root = host.value();
    if (char real[PATH_MAX]; ::realpath(root.c_str(), real) != nullptr) root = real;
    seed.push_back('\0');
    seed += host_volume_identity(root);
    seed.push_back('\0');
    seed += root;
    return seed;
}

/// RFC 4122 section 4.3: SHA-1 of the name space then the name, version 5,
/// variant 10x.
std::string name_based_guid(std::string_view name) {
    CC_SHA1_CTX ctx;
    CC_SHA1_Init(&ctx);
    CC_SHA1_Update(&ctx, kVolumeNamespace.data(), static_cast<CC_LONG>(kVolumeNamespace.size()));
    CC_SHA1_Update(&ctx, name.data(), static_cast<CC_LONG>(name.size()));
    unsigned char digest[CC_SHA1_DIGEST_LENGTH];
    CC_SHA1_Final(digest, &ctx);
    std::array<u8, 16> bytes{};
    std::memcpy(bytes.data(), digest, bytes.size());
    bytes[6] = static_cast<u8>((bytes[6] & 0x0F) | 0x50);
    bytes[8] = static_cast<u8>((bytes[8] & 0x3F) | 0x80);
    char text[37];
    uuid_unparse_lower(bytes.data(), text);
    return std::string("{") + text + "}";
}

bool well_formed_guid(std::string_view guid) {
    if (guid.size() != kGuidChars || guid.front() != '{' || guid.back() != '}') return false;
    for (usize i = 1; i + 1 < guid.size(); ++i) {
        const usize at = i - 1;
        const bool dash = at == 8 || at == 13 || at == 18 || at == 23;
        if (dash ? guid[i] != '-' : !std::isxdigit(static_cast<unsigned char>(guid[i]))) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::optional<VolumeGuidPrefix> split_volume_guid_path(std::string_view path) {
    if (!path.starts_with(kGuidPrefix.substr(0, 4)) && !path.starts_with(R"(\??\)")) return std::nullopt;
    if (path.size() < kGuidPrefix.size() + kGuidChars ||
        !ascii_iequals(path.substr(4, kGuidPrefix.size() - 4), "Volume")) {
        return std::nullopt;
    }
    const auto guid = path.substr(kGuidPrefix.size(), kGuidChars);
    if (!well_formed_guid(guid)) return std::nullopt;
    return VolumeGuidPrefix{guid, path.substr(kGuidPrefix.size() + kGuidChars)};
}

std::optional<std::string> Vfs::volume_guid_path(char letter) const {
    std::lock_guard lock(mutex_);
    letter = ascii_upper(letter);
    const auto it = drives_.find(letter);
    if (it == drives_.end()) return std::nullopt;
    return std::string(kGuidPrefix) + name_based_guid(volume_name_seed(*it->second, letter)) + "\\";
}

std::optional<char> Vfs::volume_guid_drive_locked(std::string_view guid) const {
    for (const auto& [letter, fs] : drives_) {
        if (ascii_iequals(name_based_guid(volume_name_seed(*fs, letter)), guid)) return letter;
    }
    return std::nullopt;
}

std::optional<char> Vfs::volume_guid_drive(std::string_view guid) const {
    std::lock_guard lock(mutex_);
    return volume_guid_drive_locked(guid);
}

Result<std::optional<std::string>, VfsError> Vfs::volume_path_locked(std::string_view path) const {
    using ResultType = Result<std::optional<std::string>, VfsError>;
    const auto parsed = split_volume_guid_path(path);
    if (!parsed) return ResultType::ok(std::nullopt);
    if (parsed->rest.empty()) return ResultType::err(VfsError::FileNotFound);
    if (parsed->rest.front() != '\\') return ResultType::err(VfsError::InvalidPath);
    const auto drive = volume_guid_drive_locked(parsed->guid);
    if (!drive) return ResultType::err(VfsError::PathNotFound);
    return ResultType::ok(std::string(kGuidPrefix.substr(0, 4)) + *drive + ":" + std::string(parsed->rest));
}

// =============================================================================
// Path Utilities Implementation
// =============================================================================

ParsedPath parse_windows_path(std::string_view path) noexcept {
    ParsedPath result;
    
    if (path.empty()) {
        return result;
    }
    
    // Strip \\?\ extended-length path prefix (and \\?\UNC\ for UNC paths)
    if (path.size() >= 4 && path[0] == '\\' && path[1] == '\\' &&
        path[2] == '?' && path[3] == '\\') {
        path = path.substr(4);
        if (path.empty()) {
            return result;
        }
    }
    // A Win32 device path to a drive, "\\.\C:\foo", names C:\foo too
    // (wow64_fsredir_probe nt-global reaches the file); other \\.\ names
    // (pipes, devices) stay with their own handlers.
    if (path.size() >= 6 && path[0] == '\\' && path[1] == '\\' && path[2] == '.' &&
        path[3] == '\\' && is_valid_drive_letter(path[4]) && path[5] == ':') {
        path = path.substr(4);
    }

    if (path.starts_with("\\??\\") && Win32NamespacePath::drive(path.substr(4))) path.remove_prefix(4);

    usize pos = 0;
    
    // Check for drive letter (e.g., "C:" or "C:\")
    if (path.size() >= 2 && path[1] == ':' && is_valid_drive_letter(path[0])) {
        result.drive_letter = normalize_drive_letter(path[0]);
        pos = 2;
        
        // Check if separator follows drive letter -> absolute path
        if (pos < path.size() && (path[pos] == '\\' || path[pos] == '/')) {
            result.is_absolute = true;
            pos++;
        } else {
            // C:foo -- drive-relative path (not absolute)
            result.is_absolute = false;
        }
    } else if (!path.empty() && (path[0] == '\\' || path[0] == '/')) {
        // Absolute path without drive letter
        result.is_absolute = true;
        pos = 1;
    }
    
    // Extract and normalize the remaining path
    if (pos < path.size()) {
        result.relative_path = normalize_path_separators(path.substr(pos));
    }
    
    // Remove trailing slashes
    while (!result.relative_path.empty() && result.relative_path.back() == '/') {
        result.relative_path.pop_back();
    }
    
    return result;
}

std::string normalize_path_separators(std::string_view path) noexcept {
    std::string result;
    result.reserve(path.size());
    
    bool last_was_slash = false;
    
    for (char c : path) {
        if (c == '\\' || c == '/') {
            if (!last_was_slash) {
                result.push_back('/');
                last_was_slash = true;
            }
        } else {
            result.push_back(c);
            last_was_slash = false;
        }
    }
    
    return result;
}

// =============================================================================
// Vfs Implementation
// =============================================================================

std::string Vfs::generated_path_key(std::string_view path) const {
    // Keyed by the file the path reaches: in a 32-bit process System32 and
    // SysWOW64 are one directory only while redirection is on.
    return generated_key_of_viewed(viewed_path(path));
}

std::string Vfs::generated_key_of_viewed(std::string_view viewed) const {
    auto parsed = parse_windows_path(viewed);
    const char drive = parsed.drive_letter ? parsed.drive_letter : default_drive_;
    std::string key;
    key.reserve(parsed.relative_path.size() + 2);
    key.push_back(normalize_drive_letter(drive));
    key.push_back(':');
    for (char c : parsed.relative_path) {
        key.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(c))));
    }
    return key;
}

std::string Vfs::generated_spelling(std::string_view path) const {
    const auto parsed = parse_windows_path(viewed_path(path));
    const char drive = parsed.drive_letter ? parsed.drive_letter : default_drive_;
    std::string spelled{normalize_drive_letter(drive), ':', '\\'};
    std::string_view rel = parsed.relative_path;
    while (!rel.empty() && rel.front() == '/') rel.remove_prefix(1);
    for (char c : rel) spelled.push_back(c == '/' ? '\\' : c);
    while (spelled.size() > 3 && spelled.back() == '\\') spelled.pop_back();
    return spelled;
}

Result<void, VfsError> Vfs::publish_generated_file(
    std::string_view path,
    std::shared_ptr<const std::vector<u8>> bytes
) {
    if (!bytes || path.empty()) {
        return Result<void, VfsError>::err(VfsError::InvalidArgument);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto parsed = parse_windows_path(path);
    if (!parsed.drive_letter || parsed.relative_path.empty()) {
        return Result<void, VfsError>::err(VfsError::InvalidPath);
    }
    publish_generated_locked(path, std::move(bytes));
    return Result<void, VfsError>::ok();
}

void Vfs::publish_generated_locked(
    std::string_view path, std::shared_ptr<const std::vector<u8>> bytes) {
    const std::string key = generated_path_key(path);
    generated_files_[key] = std::move(bytes);
    generated_names_[key] = generated_spelling(path);
}

void Vfs::set_generated_file_source(GeneratedFileSource source,
                                    GeneratedListing listing) {
    GeneratedFileLookup lookup;
    if (source) {
        lookup = [source = std::move(source)](std::string_view path, std::string&) {
            return source(path);
        };
    }
    set_generated_file_lookup(std::move(lookup), std::move(listing));
}

void Vfs::set_generated_file_lookup(GeneratedFileLookup source,
                                    GeneratedListing listing) {
    std::lock_guard<std::mutex> lock(mutex_);
    generated_source_ = std::move(source);
    generated_listing_ = std::move(listing);
}

bool Vfs::is_generated_file(std::string_view path) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto resolve_result = resolve_path(path);
    if (resolve_result.is_err()) return false;
    auto [fs, relative_path] = std::move(resolve_result.value());
    const auto host = fs->stat(relative_path);
    if (host.is_ok() || (host.error() != VfsError::FileNotFound &&
                         host.error() != VfsError::PathNotFound)) {
        return false;
    }
    return generated_file_locked(path) != nullptr;
}

std::shared_ptr<const std::vector<u8>> Vfs::generated_file_locked(
    std::string_view path) {
    const auto volume_path = volume_path_locked(path);
    if (!volume_path) return {};
    if (volume_path.value()) path = *volume_path.value();
    if (const auto it = generated_files_.find(generated_path_key(path));
        it != generated_files_.end()) {
        return it->second;
    }
    if (!generated_source_) return nullptr;
    const auto parsed = parse_windows_path(path);
    if (!parsed.drive_letter || parsed.relative_path.empty()) return nullptr;
    std::string spelled = generated_spelling(path);
    std::string listed_leaf;
    auto bytes = generated_source_(spelled, listed_leaf);
    if (!bytes) return nullptr;
    // The file's name is the spelling its directory lists, whatever case the
    // caller used (FindFirstFile and GetFinalPathNameByHandle report it).
    if (const auto sep = spelled.rfind('\\');
        generated_listing_ && sep != std::string::npos) {
        const auto leaf = std::string_view(spelled).substr(sep + 1);
        const auto matches = [leaf](std::string_view name) {
            return name.size() == leaf.size() &&
                   std::equal(name.begin(), name.end(), leaf.begin(),
                              [](unsigned char a, unsigned char b) {
                                  return std::tolower(a) == std::tolower(b);
                              });
        };
        if (!matches(listed_leaf)) {
            listed_leaf.clear();
            for (const auto& entry :
                 generated_listing_(std::string_view(spelled).substr(0, sep))) {
                if (matches(entry.first)) {
                    listed_leaf = entry.first;
                    break;
                }
            }
        }
        if (!listed_leaf.empty()) spelled.replace(sep + 1, std::string::npos, listed_leaf);
    }
    // @p spelled already names the file the view reaches (Sysnative's is
    // System32's): key it as it is, not viewed a second time.
    const std::string key = generated_key_of_viewed(spelled);
    generated_files_[key] = bytes;
    generated_names_[key] = spelled;
    return bytes;
}

FileInfo Vfs::generated_file_info(u64 size) noexcept {
    // Measured (builtin_dll_file_probe): a system DLL is FILE_ATTRIBUTE_ARCHIVE
    // alone -- not read-only, not system -- with real, nonzero times. These
    // files are Vitreo's 10.0.19041 modules, a build Microsoft shipped on
    // 2019-12-07; one fixed time for all keeps every enumeration stable.
    constexpr FileTime k2019_12_07 = 132211504000000000ull;  // 00:00 UTC
    FileInfo info{};
    info.size = size;
    info.attributes = FileAttributes::Archive;
    info.creation_time = k2019_12_07;
    info.last_access_time = k2019_12_07;
    info.last_write_time = k2019_12_07;
    info.change_time = k2019_12_07;
    return info;
}

Result<void, VfsError> Vfs::mount_drive(char letter, std::unique_ptr<IFileSystem> fs) {
    if (!is_valid_drive_letter(letter)) {
        return Result<void, VfsError>::err(VfsError::InvalidDriveLetter);
    }
    
    if (!fs) {
        return Result<void, VfsError>::err(VfsError::InvalidArgument);
    }
    
    char normalized = normalize_drive_letter(letter);
    std::lock_guard<std::mutex> lock(mutex_);
    
    if (drives_.find(normalized) != drives_.end()) {
        return Result<void, VfsError>::err(VfsError::DriveAlreadyMounted);
    }
    
    drives_[normalized] = std::move(fs);
    return Result<void, VfsError>::ok();
}

Result<void, VfsError> Vfs::unmount_drive(char letter) {
    if (!is_valid_drive_letter(letter)) {
        return Result<void, VfsError>::err(VfsError::InvalidDriveLetter);
    }
    
    char normalized = normalize_drive_letter(letter);
    std::lock_guard<std::mutex> lock(mutex_);
    
    auto it = drives_.find(normalized);
    if (it == drives_.end()) {
        return Result<void, VfsError>::err(VfsError::DriveNotMounted);
    }
    
    // Remove any handles pointing to this drive
    auto handle_it = handle_to_drive_.begin();
    while (handle_it != handle_to_drive_.end()) {
        if (handle_it->second == normalized) {
            handle_it = handle_to_drive_.erase(handle_it);
        } else {
            ++handle_it;
        }
    }
    
    drives_.erase(it);
    return Result<void, VfsError>::ok();
}

bool Vfs::is_drive_mounted(char letter) const noexcept {
    if (!is_valid_drive_letter(letter)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return drives_.find(normalize_drive_letter(letter)) != drives_.end();
}

std::vector<char> Vfs::mounted_drives() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<char> result;
    result.reserve(drives_.size());
    
    for (const auto& [letter, _] : drives_) {
        result.push_back(letter);
    }
    
    std::sort(result.begin(), result.end());
    return result;
}

void Vfs::set_default_drive(char letter) noexcept {
    if (is_valid_drive_letter(letter)) {
        std::lock_guard<std::mutex> lock(mutex_);
        default_drive_ = normalize_drive_letter(letter);
    }
}

void Vfs::set_cwd(const std::string& cwd) {
    std::lock_guard<std::mutex> lock(mutex_);
    cwd_ = cwd;
}

std::string Vfs::cwd() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cwd_;
}

namespace {

thread_local bool t_wow64_redirection_disabled = false;

[[nodiscard]] bool ieq_prefix(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() &&
           std::equal(prefix.begin(), prefix.end(), text.begin(), [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) ==
                      std::tolower(static_cast<unsigned char>(b));
           });
}

/// @p rest names @p dir or something below it.
[[nodiscard]] bool names_dir(std::string_view rest, std::string_view dir) {
    return ieq_prefix(rest, dir) && (rest.size() == dir.size() || rest[dir.size()] == '\\');
}

}  // namespace

void Vfs::set_thread_redirection_disabled(bool disabled) noexcept {
    t_wow64_redirection_disabled = disabled;
}

bool Vfs::thread_redirection_disabled() noexcept { return t_wow64_redirection_disabled; }

/// A path not anchored at a drive or root is reached through the current
/// directory, whose own redirection decides it (no exemptions apply).
bool Vfs::is_cwd_relative(std::string_view utf8_path) noexcept {
    if (utf8_path.empty()) return false;
    const bool drive_rooted = utf8_path.size() >= 2 && utf8_path[1] == ':' &&
                              (utf8_path.size() == 2 || utf8_path[2] == '\\' || utf8_path[2] == '/');
    return !drive_rooted && utf8_path[0] != '\\' && utf8_path[0] != '/';
}

std::string Vfs::viewed_path(std::string_view path) const {
    if (!wow64_view_) return std::string(path);
    const std::string utf8_path = guest_path_to_host_utf8(path);
    const auto ns = win32_namespace_path(utf8_path);
    if (ns.literal()) return wow64_redirect("\\\\?\\" + std::string(ns.body), false);
    const auto full = win32_full_path(utf8_path, cwd_);
    if (!full.has_value()) return std::string(path);
    return wow64_redirect(full->path, is_cwd_relative(utf8_path));
}

std::string Vfs::wow64_redirect(std::string full, bool relative) const {
    if (!wow64_view_) return full;
    // \\?\ and \\.\ forms are redirected too (probe long-prefix, nt-global).
    usize at = 0;
    if (full.size() >= 4 && full[0] == '\\' && full[1] == '\\' && (full[2] == '?' || full[2] == '.') &&
        full[3] == '\\') {
        at = 4;
    }
    std::string_view rest = std::string_view(full).substr(at);
    constexpr std::string_view kWindows = "C:\\Windows\\";
    if (!ieq_prefix(rest, kWindows)) return full;
    rest.remove_prefix(kWindows.size());
    const usize dir_at = at + kWindows.size();
    // Sysnative is the native System32, whatever the thread's switch says.
    if (names_dir(rest, "Sysnative")) {
        full.replace(dir_at, 9, "System32");
        return full;
    }
    if (t_wow64_redirection_disabled || !names_dir(rest, "System32")) return full;
    if (!relative) {
        std::string_view sub = rest.substr(8);
        if (!sub.empty()) sub.remove_prefix(1);
        for (std::string_view exempt : {"catroot", "catroot2", "drivers\\etc", "driverstore", "logfiles", "spool"}) {
            if (names_dir(sub, exempt)) return full;
        }
    }
    full.replace(dir_at, 8, "SysWOW64");
    return full;
}

Result<std::pair<IFileSystem*, std::string>, VfsError> Vfs::resolve_path(std::string_view path) {
    // *A callers hand CP1252 bytes (® = 0xAE). Host FS needs UTF-8.
    const std::string utf8_path = guest_path_to_host_utf8(path);

    // Empty CreateFile name -> ERROR_PATH_NOT_FOUND (files_core_probe
    // CreateFileW_empty_name), not INVALID_NAME from win32_full_path.
    if (utf8_path.empty()) {
        return Result<std::pair<IFileSystem*, std::string>, VfsError>::err(
            VfsError::PathNotFound);
    }

    auto volume_path = volume_path_locked(utf8_path);
    if (volume_path.is_err()) {
        return Result<std::pair<IFileSystem*, std::string>, VfsError>::err(volume_path.error());
    }
    const std::string_view lookup_path = volume_path.value()
        ? std::string_view(*volume_path.value()) : std::string_view(utf8_path);
    const auto ns = win32_namespace_path(lookup_path);
    using Kind = Win32NamespacePath::Kind;
    if (ns.kind == Kind::Network || ns.kind == Kind::OtherDevice)
        return Result<std::pair<IFileSystem*, std::string>, VfsError>::err(VfsError::NotSupported);
    if (ns.literal()) {
        // Never send literal dot components to a host pathname: host traversal
        // would violate the capsule, and Windows reports errors in prefix order.
        std::string redirected = wow64_redirect(R"(\\?\)" + std::string(ns.body), false);
        std::string_view body(redirected); body.remove_prefix(4);
        if (body.size() < 3 || body[2] != '\\')
            return Result<std::pair<IFileSystem*, std::string>, VfsError>::err(VfsError::PathNotFound);
        auto it = drives_.find(normalize_drive_letter(body[0]));
        if (it == drives_.end())
            return Result<std::pair<IFileSystem*, std::string>, VfsError>::err(VfsError::DriveNotMounted);
        auto tail = body.substr(3);
        // Windows accepts one additional root separator, not arbitrary runs.
        if (tail.starts_with(R"(\)")) tail.remove_prefix(1);
        std::string relative;
        while (!tail.empty()) {
            const auto end = tail.find('\\');
            const auto part = tail.substr(0, end);
            const bool terminal = end == std::string_view::npos || end + 1 == tail.size();
            if (part.empty() || part == ".." || part.find('/') != std::string_view::npos ||
                (part == "." && terminal))
                return Result<std::pair<IFileSystem*, std::string>, VfsError>::err(VfsError::InvalidPath);
            if (part == ".")
                return Result<std::pair<IFileSystem*, std::string>, VfsError>::err(VfsError::PathNotFound);
            if (!relative.empty()) relative += '/';
            relative += part;
            if (terminal) break;
            const auto prefix = it->second->stat(relative);
            if (prefix.is_err()) {
                const auto error = prefix.error();
                return Result<std::pair<IFileSystem*, std::string>, VfsError>::err(
                    error == VfsError::FileNotFound || error == VfsError::PathNotFound
                        ? VfsError::PathNotFound : error);
            }
            if (!has_attribute(prefix.value().attributes, FileAttributes::Directory))
                return Result<std::pair<IFileSystem*, std::string>, VfsError>::err(VfsError::NotADirectory);
            tail.remove_prefix(end + 1);
        }
        return Result<std::pair<IFileSystem*, std::string>, VfsError>::ok({it->second.get(), std::move(relative)});
    }

    // Learn (Naming Files) + X3: Win32 paths are normalized lexically before
    // lookup -- `C:\a\missing\..\b.txt` names `C:\a\b.txt`, `C:\..\x` stays
    // under the drive root, trailing dots/spaces on the last component are
    // stripped (files_ns_probe gfp_* / CreateFile open of the same shapes).
    const auto full = win32_full_path(utf8_path, cwd_);
    if (!full.has_value()) {
        return Result<std::pair<IFileSystem*, std::string>, VfsError>::err(
            VfsError::InvalidPath);
    }

    auto parsed = parse_windows_path(wow64_redirect(win32_dos_lookup_path(full->path), is_cwd_relative(utf8_path)));

    char drive = parsed.drive_letter;
    if (drive == 0) {
        drive = default_drive_;
    }

    std::string resolved_path = std::move(parsed.relative_path);

    // Find the filesystem
    auto it = drives_.find(drive);
    if (it == drives_.end()) {
        return Result<std::pair<IFileSystem*, std::string>, VfsError>::err(
            VfsError::DriveNotMounted
        );
    }

    return Result<std::pair<IFileSystem*, std::string>, VfsError>::ok(
        std::make_pair(it->second.get(), std::move(resolved_path))
    );
}

Result<IFileSystem*, VfsError> Vfs::get_fs_for_handle(FileHandle handle) {
    auto it = handle_to_drive_.find(handle);
    if (it == handle_to_drive_.end()) {
        return Result<IFileSystem*, VfsError>::err(VfsError::InvalidHandle);
    }
    
    auto drive_it = drives_.find(it->second);
    if (drive_it == drives_.end()) {
        return Result<IFileSystem*, VfsError>::err(VfsError::DriveNotMounted);
    }
    
    return Result<IFileSystem*, VfsError>::ok(drive_it->second.get());
}

// =============================================================================
// File Operations
// =============================================================================

Result<FileHandle, VfsError> Vfs::open(
    std::string_view path,
    AccessMode access,
    ShareMode share,
    CreationDisposition disposition
) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto resolve_result = resolve_path(path);
    if (resolve_result.is_err()) {
        return Result<FileHandle, VfsError>::err(resolve_result.error());
    }
    
    auto [fs, relative_path] = std::move(resolve_result.value());
    // A creating disposition would make a real file that shadows a generated
    // one, which Windows refuses for a protected system file
    // (builtin_dll_file_probe): consult the generated file first whenever
    // the mount does not hold one.
    std::shared_ptr<const std::vector<u8>> generated;
    if (disposition != CreationDisposition::OpenExisting &&
        disposition != CreationDisposition::TruncateExisting) {
        const auto host = fs->stat(relative_path);
        if (host.is_err() && (host.error() == VfsError::FileNotFound ||
                              host.error() == VfsError::PathNotFound)) {
            generated = generated_file_locked(path);
        }
    }
    auto open_result =
        generated ? Result<FileHandle, VfsError>::err(VfsError::FileNotFound)
                  : fs->open(relative_path, access, share, disposition);

    if (open_result.is_err()) {
        const auto error = open_result.error();
        if (error != VfsError::FileNotFound &&
            error != VfsError::PathNotFound) {
            return Result<FileHandle, VfsError>::err(error);
        }
        if (!generated) generated = generated_file_locked(path);
        if (!generated) {
            return Result<FileHandle, VfsError>::err(error);
        }
        if (disposition == CreationDisposition::CreateNew) {
            return Result<FileHandle, VfsError>::err(
                VfsError::PathAlreadyExists);
        }
        // A generated file is a protected system file: nothing may write
        // its data, delete it, or change its metadata or security
        // (ERROR_ACCESS_DENIED for each, builtin_dll_file_probe).
        if (disposition == CreationDisposition::CreateAlways ||
            disposition == CreationDisposition::TruncateExisting ||
            has_access(access, AccessMode::Write) ||
            has_access(access, AccessMode::Delete) ||
            has_access(access, AccessMode::WriteMetadata)) {
            return Result<FileHandle, VfsError>::err(VfsError::AccessDenied);
        }
        while (next_generated_handle_ == INVALID_FILE_HANDLE ||
               handle_to_drive_.contains(next_generated_handle_) ||
               generated_handles_.contains(next_generated_handle_)) {
            --next_generated_handle_;
        }
        const FileHandle handle = next_generated_handle_--;
        const auto volume_path = volume_path_locked(path);
        const std::string_view generated_path = volume_path && volume_path.value()
            ? std::string_view(*volume_path.value()) : path;
        const auto name = generated_names_.find(generated_path_key(generated_path));
        generated_handles_.emplace(
            handle, GeneratedOpenFile{std::move(generated), 0,
                                      name != generated_names_.end()
                                          ? name->second : std::string{}});
        return Result<FileHandle, VfsError>::ok(handle);
    }
    
    FileHandle handle = open_result.value();
    
    // The resolved mount owns the handle even when the input had no drive
    // letter (a volume GUID or a relative path from another drive).
    const auto parsed = parse_windows_path(path);
    char drive = parsed.drive_letter ? parsed.drive_letter : default_drive_;
    const auto preferred = drives_.find(drive);
    if (preferred == drives_.end() || preferred->second.get() != fs) {
        for (const auto& [letter, mount] : drives_) {
            if (mount.get() == fs) {
                drive = letter;
                break;
            }
        }
    }
    handle_to_drive_[handle] = drive;
    
    return Result<FileHandle, VfsError>::ok(handle);
}

Result<void, VfsError> Vfs::close(FileHandle handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generated_handles_.erase(handle) != 0) {
        return Result<void, VfsError>::ok();
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<void, VfsError>::err(fs_result.error());
    }
    
    auto close_result = fs_result.value()->close(handle);
    
    if (close_result.is_ok()) {
        handle_to_drive_.erase(handle);
    }
    
    return close_result;
}

Result<int, VfsError> Vfs::duplicate_native_fd(FileHandle handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generated_handles_.contains(handle)) {
        return Result<int, VfsError>::err(VfsError::NotSupported);
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<int, VfsError>::err(fs_result.error());
    }
    return fs_result.value()->duplicate_native_fd(handle);
}

Result<FileHandle, VfsError> Vfs::adopt_native_fd(
    int fd,
    AccessMode access,
    ShareMode share,
    std::string_view path,
    char drive) {
    if (fd < 0) {
        return Result<FileHandle, VfsError>::err(VfsError::InvalidArgument);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    char target = drive ? normalize_drive_letter(drive) : default_drive_;
    auto it = drives_.find(target);
    if (it == drives_.end()) {
        return Result<FileHandle, VfsError>::err(VfsError::DriveNotMounted);
    }
    auto adopted = it->second->adopt_native_fd(fd, access, share, path);
    if (adopted.is_err()) {
        return Result<FileHandle, VfsError>::err(adopted.error());
    }
    handle_to_drive_[adopted.value()] = target;
    return adopted;
}

std::shared_ptr<IFileSystem> Vfs::host_mount_locked(FileHandle handle) const {
    const auto route = handle_to_drive_.find(handle);
    if (route == handle_to_drive_.end()) return nullptr;
    const auto drive = drives_.find(route->second);
    if (drive == drives_.end() || drive->second->as_host_filesystem() == nullptr) return nullptr;
    return drive->second;
}

Result<usize, VfsError> Vfs::read(FileHandle handle, std::span<u8> buffer) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (auto it = generated_handles_.find(handle);
        it != generated_handles_.end()) {
        const u64 remaining = it->second.bytes->size() -
            std::min<u64>(it->second.position, it->second.bytes->size());
        const usize count = std::min<u64>(remaining, buffer.size());
        if (count != 0) {
            std::copy_n(it->second.bytes->data() + it->second.position,
                        count, buffer.data());
            it->second.position += count;
        }
        return Result<usize, VfsError>::ok(count);
    }
    if (const auto mount = host_mount_locked(handle)) {
        lock.unlock();
        return mount->read(handle, buffer);
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<usize, VfsError>::err(fs_result.error());
    }
    
    return fs_result.value()->read(handle, buffer);
}

Result<usize, VfsError> IFileSystem::read_at(FileHandle handle, u64 offset,
                                             std::span<u8> buffer, bool move_pointer) {
    if (offset > static_cast<u64>(std::numeric_limits<i64>::max())) {
        return Result<usize, VfsError>::err(VfsError::InvalidArgument);
    }
    const auto before = seek(handle, 0, SeekOrigin::Current);
    if (before.is_err()) return Result<usize, VfsError>::err(before.error());
    if (const auto at = seek(handle, static_cast<i64>(offset), SeekOrigin::Begin); at.is_err()) {
        return Result<usize, VfsError>::err(at.error());
    }
    auto result = read(handle, buffer);
    if (!move_pointer || result.is_err() || (result.value() == 0 && !buffer.empty())) {
        (void)seek(handle, static_cast<i64>(before.value()), SeekOrigin::Begin);
    }
    return result;
}

Result<usize, VfsError> Vfs::read_at(FileHandle handle, u64 offset,
                                     std::span<u8> buffer, bool move_pointer) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (auto it = generated_handles_.find(handle);
        it != generated_handles_.end()) {
        const auto& bytes = *it->second.bytes;
        const u64 start = std::min<u64>(offset, bytes.size());
        const usize count = std::min<u64>(bytes.size() - start, buffer.size());
        std::copy_n(bytes.data() + start, count, buffer.data());
        if (move_pointer && (count != 0 || buffer.empty())) {
            it->second.position = offset + count;
        }
        return Result<usize, VfsError>::ok(count);
    }
    if (const auto mount = host_mount_locked(handle)) {
        lock.unlock();
        return mount->read_at(handle, offset, buffer, move_pointer);
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<usize, VfsError>::err(fs_result.error());
    }
    return fs_result.value()->read_at(handle, offset, buffer, move_pointer);
}

Result<usize, VfsError> Vfs::write(FileHandle handle, std::span<const u8> data) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generated_handles_.contains(handle)) {
        return Result<usize, VfsError>::err(VfsError::AccessDenied);
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<usize, VfsError>::err(fs_result.error());
    }
    
    return fs_result.value()->write(handle, data);
}

Result<u64, VfsError> Vfs::seek(FileHandle handle, i64 offset, SeekOrigin origin) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = generated_handles_.find(handle);
        it != generated_handles_.end()) {
        u64 base = 0;
        if (origin == SeekOrigin::Current) {
            base = it->second.position;
        } else if (origin == SeekOrigin::End) {
            base = it->second.bytes->size();
        }
        u64 position = base;
        if (offset < 0) {
            const u64 magnitude = static_cast<u64>(-(offset + 1)) + 1;
            if (magnitude > base) {
                return Result<u64, VfsError>::err(VfsError::InvalidArgument);
            }
            position -= magnitude;
        } else {
            const u64 delta = static_cast<u64>(offset);
            if (delta > std::numeric_limits<u64>::max() - base) {
                return Result<u64, VfsError>::err(VfsError::InvalidArgument);
            }
            position += delta;
        }
        it->second.position = position;
        return Result<u64, VfsError>::ok(it->second.position);
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<u64, VfsError>::err(fs_result.error());
    }
    
    return fs_result.value()->seek(handle, offset, origin);
}

Result<void, VfsError> Vfs::truncate(FileHandle handle, u64 new_size) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generated_handles_.contains(handle)) {
        return Result<void, VfsError>::err(VfsError::AccessDenied);
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<void, VfsError>::err(fs_result.error());
    }
    
    return fs_result.value()->truncate(handle, new_size);
}

Result<void, VfsError> Vfs::flush(FileHandle handle) {
    std::shared_ptr<IFileSystem> mount;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (generated_handles_.contains(handle)) {
            return Result<void, VfsError>::ok();
        }
        const auto route = handle_to_drive_.find(handle);
        if (route == handle_to_drive_.end()) {
            return Result<void, VfsError>::err(VfsError::InvalidHandle);
        }
        const auto drive = drives_.find(route->second);
        if (drive == drives_.end()) {
            return Result<void, VfsError>::err(VfsError::DriveNotMounted);
        }
        mount = drive->second;
    }

    // Keep the original mount alive while the backend synchronizes this
    // handle and waits for durability. Other files can use the router.
    return mount->flush(handle);
}

Result<void, VfsError> Vfs::set_file_times(
    FileHandle handle,
    i64 atime_unix_seconds,
    i64 mtime_unix_seconds
) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generated_handles_.contains(handle)) {
        return Result<void, VfsError>::err(VfsError::AccessDenied);
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<void, VfsError>::err(fs_result.error());
    }
    return fs_result.value()->set_file_times(
        handle, atime_unix_seconds, mtime_unix_seconds);
}

Result<FileInfo, VfsError> Vfs::stat(std::string_view path) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto resolve_result = resolve_path(path);
    if (resolve_result.is_err()) {
        return Result<FileInfo, VfsError>::err(resolve_result.error());
    }
    
    auto [fs, relative_path] = std::move(resolve_result.value());
    auto result = fs->stat(relative_path);
    if (result.is_ok() || (result.error() != VfsError::FileNotFound &&
                           result.error() != VfsError::PathNotFound)) {
        return result;
    }
    const auto generated = generated_file_locked(path);
    if (!generated) return result;
    return Result<FileInfo, VfsError>::ok(generated_file_info(generated->size()));
}

Result<std::string, VfsError> Vfs::final_path_for_handle(FileHandle handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = generated_handles_.find(handle); it != generated_handles_.end()) {
        if (it->second.final_path.empty()) {
            return Result<std::string, VfsError>::err(VfsError::NotSupported);
        }
        return Result<std::string, VfsError>::ok(it->second.final_path);
    }
    auto drive_it = handle_to_drive_.find(handle);
    if (drive_it == handle_to_drive_.end()) {
        return Result<std::string, VfsError>::err(VfsError::InvalidHandle);
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<std::string, VfsError>::err(fs_result.error());
    }
    auto rel = fs_result.value()->final_path(handle);
    if (rel.is_err()) return Result<std::string, VfsError>::err(rel.error());
    std::string guest{normalize_drive_letter(drive_it->second), ':', '\\'};
    for (char c : rel.value()) guest.push_back(c == '/' ? '\\' : c);
    return Result<std::string, VfsError>::ok(std::move(guest));
}

Result<FileInfo, VfsError> Vfs::lstat(std::string_view path) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto resolve_result = resolve_path(path);
    if (resolve_result.is_err()) {
        return Result<FileInfo, VfsError>::err(resolve_result.error());
    }
    auto [fs, relative_path] = std::move(resolve_result.value());
    auto result = fs->lstat(relative_path);
    if (result.is_ok() || (result.error() != VfsError::FileNotFound &&
                           result.error() != VfsError::PathNotFound)) {
        return result;
    }
    const auto generated = generated_file_locked(path);
    if (!generated) return result;
    return Result<FileInfo, VfsError>::ok(generated_file_info(generated->size()));
}

Result<FileInfo, VfsError> Vfs::stat_handle(FileHandle handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = generated_handles_.find(handle);
        it != generated_handles_.end()) {
        return Result<FileInfo, VfsError>::ok(
            generated_file_info(it->second.bytes->size()));
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<FileInfo, VfsError>::err(fs_result.error());
    }
    return fs_result.value()->stat_handle(handle);
}

Result<void, VfsError> Vfs::set_attributes(std::string_view path, u32 attributes) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto resolve_result = resolve_path(path);
    if (resolve_result.is_err()) {
        return Result<void, VfsError>::err(resolve_result.error());
    }
    auto [fs, rel] = resolve_result.value();
    auto result = fs->set_attributes(rel, attributes);
    if (result.is_err() && (result.error() == VfsError::FileNotFound ||
                            result.error() == VfsError::PathNotFound) &&
        generated_file_locked(path)) {
        return Result<void, VfsError>::err(VfsError::AccessDenied);
    }
    return result;
}

Result<void, VfsError> Vfs::set_handle_attributes(FileHandle handle, u32 attributes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generated_handles_.contains(handle)) {
        return Result<void, VfsError>::err(VfsError::AccessDenied);
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) return Result<void, VfsError>::err(fs_result.error());
    return fs_result.value()->set_handle_attributes(handle, attributes);
}

Result<void, VfsError> Vfs::set_file_times_ft(FileHandle handle, const u64* creation,
                                              const u64* access, const u64* write) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generated_handles_.contains(handle)) {
        return Result<void, VfsError>::err(VfsError::AccessDenied);
    }
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) return Result<void, VfsError>::err(fs_result.error());
    return fs_result.value()->set_file_times_ft(handle, creation, access, write);
}

Result<void, VfsError> Vfs::lock_range(FileHandle handle, u64 offset, u64 length,
                                       bool exclusive) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) return Result<void, VfsError>::err(fs_result.error());
    return fs_result.value()->lock_range(handle, offset, length, exclusive);
}

Result<void, VfsError> Vfs::unlock_range(FileHandle handle, u64 offset, u64 length) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) return Result<void, VfsError>::err(fs_result.error());
    return fs_result.value()->unlock_range(handle, offset, length);
}

Result<std::vector<DirectoryEntry>, VfsError> Vfs::list_dir(std::string_view path) {
    std::unique_lock<std::mutex> lock(mutex_);
    auto resolve_result = resolve_path(path);
    if (resolve_result.is_err()) {
        return Result<std::vector<DirectoryEntry>, VfsError>::err(resolve_result.error());
    }
    
    auto [fs, relative_path] = std::move(resolve_result.value());
    // Directory enumeration can issue thousands of host metadata queries.
    // Retain the resolved mount, but do not block unrelated file I/O while
    // the backend enumerates. Unmount/remount must not destroy or redirect
    // an enumeration already in progress.
    std::shared_ptr<IFileSystem> mount;
    for (const auto& [letter, candidate] : drives_) {
        if (candidate.get() == fs) {
            mount = candidate;
            break;
        }
    }
    lock.unlock();
    auto listed = mount->list_dir(relative_path);
    if (listed.is_err()) return listed;

    // Generated files of this directory the mount does not hold: those the
    // generated listing names (built-in DLLs in System32, loaded or not,
    // spelled as the source spells them), then any other published one. A
    // real file of the same name wins.
    lock.lock();
    auto entries = std::move(listed.value());
    std::unordered_set<std::string> seen;
    for (const auto& entry : entries) seen.insert(ascii_to_lower(entry.name));
    const auto add = [&](std::string_view name, u64 size) {
        if (name.empty() || !seen.insert(ascii_to_lower(name)).second) return;
        entries.push_back(DirectoryEntry{std::string(name),
                                         generated_file_info(size)});
    };
    if (generated_listing_) {
        for (const auto& [name, size] :
             generated_listing_(generated_spelling(path))) {
            add(name, size);
        }
    }
    std::string dir_key = generated_path_key(path);
    while (!dir_key.empty() && (dir_key.back() == '/' || dir_key.back() == '\\')) {
        dir_key.pop_back();
    }
    for (const auto& [key, bytes] : generated_files_) {
        const auto sep = key.find_last_of("/\\");
        if (sep == std::string::npos || key.compare(0, sep, dir_key) != 0 ||
            sep != dir_key.size()) {
            continue;
        }
        const auto spelled = generated_names_.find(key);
        const std::string& full =
            spelled != generated_names_.end() ? spelled->second : key;
        const auto leaf = full.find_last_of("/\\");
        add(leaf == std::string::npos ? std::string_view(full)
                                      : std::string_view(full).substr(leaf + 1),
            bytes->size());
    }
    return Result<std::vector<DirectoryEntry>, VfsError>::ok(std::move(entries));
}

Result<std::vector<DirectoryEntry>, VfsError>
Vfs::list_dir_handle(FileHandle handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<std::vector<DirectoryEntry>, VfsError>::err(
            fs_result.error());
    }
    return fs_result.value()->list_dir_handle(handle);
}

Result<std::pair<IFileSystem*, std::string>, VfsError>
Vfs::resolve_components(std::string_view path) {
    std::lock_guard<std::mutex> lock(mutex_);
    return resolve_path(path);
}

Result<std::string, VfsError> Vfs::resolve_host_path(std::string_view path) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto resolved = resolve_path(path);
    if (resolved.is_err()) {
        return Result<std::string, VfsError>::err(resolved.error());
    }

    auto [fs, rel] = std::move(resolved.value());
    return fs->resolve_host_path(rel);
}

Result<void, VfsError> Vfs::create_dir(std::string_view path) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto resolve_result = resolve_path(path);
    if (resolve_result.is_err()) {
        return Result<void, VfsError>::err(resolve_result.error());
    }
    
    auto [fs, relative_path] = std::move(resolve_result.value());
    return fs->create_dir(relative_path);
}

Result<void, VfsError> Vfs::remove(std::string_view path) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto resolve_result = resolve_path(path);
    if (resolve_result.is_err()) {
        return Result<void, VfsError>::err(resolve_result.error());
    }
    
    auto [fs, relative_path] = std::move(resolve_result.value());
    auto result = fs->remove(relative_path);
    // A generated file is a protected system file (builtin_dll_file_probe:
    // DELETE access is ERROR_ACCESS_DENIED).
    if (result.is_err() && (result.error() == VfsError::FileNotFound ||
                            result.error() == VfsError::PathNotFound) &&
        generated_file_locked(path)) {
        return Result<void, VfsError>::err(VfsError::AccessDenied);
    }
    return result;
}

Result<void, VfsError> Vfs::rename(std::string_view old_path, std::string_view new_path) {
    // Same CP1252-to-UTF-8 normalization as open/stat. MoveFileA of a path
    // that contains a CP1252 byte (® = 0xAE) must find the UTF-8 host path
    // CreateFileA wrote. Raw 0xAE is invalid UTF-8 and yields ENOENT.
    const std::string old_utf8 = guest_path_to_host_utf8(old_path);
    const std::string new_utf8 = guest_path_to_host_utf8(new_path);

    std::lock_guard<std::mutex> lock(mutex_);

    if (split_volume_guid_path(old_utf8) || split_volume_guid_path(new_utf8)) {
        const auto from = resolve_path(old_utf8);
        if (!from) return Result<void, VfsError>::err(from.error());
        const auto to = resolve_path(new_utf8);
        if (!to) return Result<void, VfsError>::err(to.error());
        const auto& [source, old_relative] = from.value();
        const auto& [destination, new_relative] = to.value();
        if (source != destination) {
            return Result<void, VfsError>::err(VfsError::NotSameDevice);
        }
        if ((!source->stat(old_relative) && generated_file_locked(old_utf8)) ||
            (!destination->stat(new_relative) && generated_file_locked(new_utf8))) {
            return Result<void, VfsError>::err(VfsError::AccessDenied);
        }
        return source->rename(old_relative, new_relative);
    }

    // Learn (Naming Files) + X5: relative / drive-relative names resolve
    // against the process CWD (files_ns_probe MoveFileW_relative /
    // MoveFileW_drive_relative). win32_full_path matches GetFullPathNameW.
    const auto old_full = win32_full_path(old_utf8, cwd_);
    const auto new_full = win32_full_path(new_utf8, cwd_);
    if (!old_full.has_value() || !new_full.has_value()) {
        return Result<void, VfsError>::err(VfsError::InvalidPath);
    }

    auto old_parsed = parse_windows_path(old_full->path);
    auto new_parsed = parse_windows_path(new_full->path);

    char old_drive = old_parsed.drive_letter ? old_parsed.drive_letter : default_drive_;
    char new_drive = new_parsed.drive_letter ? new_parsed.drive_letter : default_drive_;
    
    if (old_drive != new_drive) {
        // This is the rename primitive, without copy/delete fallback. Learn
        // MoveFileExW requires COPY_ALLOWED for a cross-volume file move;
        // its API owner performs that fallback. Preserve the cross-volume
        // error here rather than reporting an unsupported operation.
        return Result<void, VfsError>::err(VfsError::NotSameDevice);
    }
    
    auto it = drives_.find(old_drive);
    if (it == drives_.end()) {
        return Result<void, VfsError>::err(VfsError::DriveNotMounted);
    }

    // A generated file is a protected system file at either end of a move
    // (builtin_dll_file_probe: DELETE / write access is ERROR_ACCESS_DENIED).
    const auto generated_end = [&](std::string_view full,
                                   std::string_view relative) {
        const auto host = it->second->stat(relative);
        return host.is_err() &&
               (host.error() == VfsError::FileNotFound ||
                host.error() == VfsError::PathNotFound) &&
               generated_file_locked(full) != nullptr;
    };
    if (generated_end(old_full->path, old_parsed.relative_path) ||
        generated_end(new_full->path, new_parsed.relative_path)) {
        return Result<void, VfsError>::err(VfsError::AccessDenied);
    }

    return it->second->rename(old_parsed.relative_path, new_parsed.relative_path);
}

Result<void, VfsError> Vfs::rename_open(
    FileHandle handle,
    std::string_view new_path,
    bool replace_existing
) {
    const std::string new_utf8 = guest_path_to_host_utf8(new_path);
    std::lock_guard<std::mutex> lock(mutex_);
    auto fs_result = get_fs_for_handle(handle);
    if (fs_result.is_err()) {
        return Result<void, VfsError>::err(fs_result.error());
    }
    auto drive_it = handle_to_drive_.find(handle);
    if (drive_it == handle_to_drive_.end()) {
        return Result<void, VfsError>::err(VfsError::InvalidHandle);
    }
    const auto full = win32_full_path(new_utf8, cwd_);
    if (!full.has_value()) {
        return Result<void, VfsError>::err(VfsError::InvalidPath);
    }
    auto parsed = parse_windows_path(full->path);
    const char new_drive = parsed.drive_letter ? parsed.drive_letter : default_drive_;
    if (new_drive != drive_it->second) {
        return Result<void, VfsError>::err(VfsError::NotSameDevice);
    }
    return fs_result.value()->rename_open(
        handle, parsed.relative_path, replace_existing);
}

Result<void, VfsError> Vfs::create_hard_link(
    std::string_view new_path,
    std::string_view existing_path
) {
    // Both names are Win32 paths: relative and drive-relative names resolve
    // against the process current directory like every other file name
    // (Learn "Naming Files"; mklink_cmd: `mklink /h hard.txt t.txt` after CD).
    std::lock_guard<std::mutex> lock(mutex_);
    const auto existing = resolve_path(existing_path);
    if (!existing) return Result<void, VfsError>::err(existing.error());
    const auto created = resolve_path(new_path);
    if (!created) return Result<void, VfsError>::err(created.error());
    const auto& [existing_fs, existing_relative] = existing.value();
    const auto& [new_fs, new_relative] = created.value();
    if (existing_fs != new_fs) {
        return Result<void, VfsError>::err(VfsError::NotSameDevice);
    }
    auto linked = new_fs->create_hard_link(new_relative, existing_relative);
    // The host reports a missing directory of the new name as a missing
    // file; Windows says ERROR_PATH_NOT_FOUND (link_relative_probe
    // hard_missing_dir), and ERROR_FILE_NOT_FOUND only for a missing
    // existing file (hard_missing).
    if (linked.is_err() && linked.error() == VfsError::FileNotFound &&
        existing_fs->stat(existing_relative).is_ok()) {
        return Result<void, VfsError>::err(VfsError::PathNotFound);
    }
    return linked;
}

} // namespace vitreo::capsule
