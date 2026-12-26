// SPDX-License-Identifier: LGPL-2.1-only

#include "ncrypt_key_store.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace vitreo::winapi::inline ncrypt {
namespace {

constexpr usize kMaxRecordSize = 32768;
constexpr mode_t kDirectoryMode = S_IRWXU;
constexpr mode_t kFileMode = S_IRUSR | S_IWUSR;

struct Fd {
    int value{-1};
    ~Fd() { if (value >= 0) ::close(value); }
    [[nodiscard]] int release() {
        const int fd = value;
        value = -1;
        return fd;
    }
};

bool owner_file(int fd, struct stat& info) {
    return ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
           info.st_uid == ::geteuid() && (info.st_mode & 077) == 0 && info.st_nlink == 1;
}

bool write_all(int fd, std::span<const u8> bytes) {
    while (!bytes.empty()) {
        const ssize_t count = ::write(fd, bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        bytes = bytes.subspan(static_cast<usize>(count));
    }
    return true;
}

} // namespace

std::string key_store_digest(std::span<const u8> bytes) {
    u8 digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest);
    std::string hex;
    hex.reserve(sizeof(digest) * 2);
    constexpr char digits[] = "0123456789abcdef";
    for (const u8 byte : digest) {
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 15]);
    }
    return hex;
}

KeyStoreFile::KeyStoreFile(const std::string& capsule_root,
                           std::span<const u8> identity) {
    if (capsule_root.empty()) return;
    constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
    Fd root{::open(capsule_root.c_str(), directory_flags)};
    if (root.value < 0) return;
    if (::mkdirat(root.value, "runtime", kDirectoryMode) != 0 && errno != EEXIST) return;
    Fd runtime{::openat(root.value, "runtime", directory_flags)};
    if (runtime.value < 0) return;
    if (::mkdirat(runtime.value, "ncrypt", kDirectoryMode) != 0 && errno != EEXIST) return;
    Fd directory{::openat(runtime.value, "ncrypt", directory_flags)};
    struct stat dir_info{};
    if (directory.value < 0 || ::fstat(directory.value, &dir_info) != 0 ||
        dir_info.st_uid != ::geteuid() || (dir_info.st_mode & 077) != 0) return;

    const std::string hash = key_store_digest(identity);
    m_name = hash + ".key";
    const std::string lock_name = hash + ".lock";
    Fd lock{::openat(directory.value, lock_name.c_str(),
                     O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, kFileMode)};
    struct stat lock_info{};
    if (lock.value < 0 || !owner_file(lock.value, lock_info)) return;
    while (::flock(lock.value, LOCK_EX) != 0) {
        if (errno != EINTR) return;
    }
    m_directory = directory.release();
    m_lock = lock.release();
}

KeyStoreFile::~KeyStoreFile() {
    if (m_lock >= 0) ::close(m_lock);
    if (m_directory >= 0) ::close(m_directory);
}

KeyStoreResult KeyStoreFile::read(std::vector<u8>& out) const {
    if (m_directory < 0) return KeyStoreResult::Failure;
    Fd file{::openat(m_directory, m_name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (file.value < 0) return errno == ENOENT ? KeyStoreResult::Missing : KeyStoreResult::Failure;
    struct stat info{};
    if (!owner_file(file.value, info) || info.st_size <= 0 ||
        static_cast<u64>(info.st_size) > kMaxRecordSize) return KeyStoreResult::Failure;
    out.resize(static_cast<usize>(info.st_size));
    usize current = 0;
    while (current < out.size()) {
        const ssize_t count = ::read(file.value, out.data() + current, out.size() - current);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return KeyStoreResult::Failure;
        current += static_cast<usize>(count);
    }
    return KeyStoreResult::Success;
}

KeyStoreResult KeyStoreFile::write(std::span<const u8> record) const {
    if (m_directory < 0 || record.empty() || record.size() > kMaxRecordSize) {
        return KeyStoreResult::Failure;
    }
    u64 random = 0;
    ::arc4random_buf(&random, sizeof(random));
    const std::string temp = m_name + ".tmp-" + std::to_string(random);
    Fd file{::openat(m_directory, temp.c_str(),
        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, kFileMode)};
    if (file.value < 0) return KeyStoreResult::Failure;
    if (write_all(file.value, record) && ::fsync(file.value) == 0 &&
        ::renameat(m_directory, temp.c_str(), m_directory, m_name.c_str()) == 0) {
        return KeyStoreResult::Success;
    }
    (void)::unlinkat(m_directory, temp.c_str(), 0);
    return KeyStoreResult::Failure;
}

KeyStoreResult KeyStoreFile::erase() const {
    if (m_directory < 0) return KeyStoreResult::Failure;
    if (::unlinkat(m_directory, m_name.c_str(), 0) == 0) return KeyStoreResult::Success;
    return errno == ENOENT ? KeyStoreResult::Missing : KeyStoreResult::Failure;
}

} // namespace vitreo::winapi::ncrypt
