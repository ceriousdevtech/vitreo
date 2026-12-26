// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// On-disk, section-aligned image layouts that back SEC_IMAGE mappings.

#include "image_layout_file.hpp"
#include "core/pe/core_pe_switches.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <dispatch/dispatch.h>

#include <array>
#include <vector>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace vitreo::pe {

namespace {

// The v2 layout identity includes the ordered copy plan. Hash large files
// in fixed chunks so the result is independent of scheduling and CPU count.
// This is a private cache key, never used for PE signature verification.
constexpr char kLayoutVersion[] = "vitreo-image-layout-v2";
constexpr usize kChunk = usize{4} << 20;
using Digest = std::array<u8, CC_SHA256_DIGEST_LENGTH>;

struct ChunkWork {
    std::span<const u8> bytes;
    Digest* hashes;
};

void hash_chunk(void* context, usize i) {
    const auto& work = *static_cast<const ChunkWork*>(context);
    const usize offset = i * kChunk;
    const usize size = std::min(kChunk, work.bytes.size() - offset);
    CC_SHA256(work.bytes.data() + offset, static_cast<CC_LONG>(size), work.hashes[i].data());
}

std::string layout_key(std::span<const u8> pe_data, u32 image_size,
                       std::span<const ImageLayoutCopy> copies) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    CC_SHA256_Update(&ctx, kLayoutVersion, sizeof(kLayoutVersion));
    const auto append = [&](u64 value) {
        CC_SHA256_Update(&ctx, &value, sizeof(value));
    };
    append(image_size);
    append(copies.size());
    for (const auto& copy : copies) {
        append(copy.rva);
        append(copy.file_offset);
        append(copy.size);
    }
    append(pe_data.size());
    if (pe_data.size() <= kChunk) {
        if (!pe_data.empty()) {
            CC_SHA256_Update(&ctx, pe_data.data(), static_cast<CC_LONG>(pe_data.size()));
        }
    } else {
        std::vector<Digest> hashes(1 + (pe_data.size() - 1) / kChunk);
        ChunkWork work{pe_data, hashes.data()};
        // Synchronous join keeps the source span live and publishes every
        // worker's separate output slot before the ordered reduction.
        if (switches::core_pe::image_layout_serial.read_now()) {
            for (usize i = 0; i < hashes.size(); ++i) hash_chunk(&work, i);
        } else {
            // A null queue is DISPATCH_APPLY_AUTO on macOS 10.9+.
            dispatch_apply_f(hashes.size(), nullptr, &work, hash_chunk);
        }
        for (const auto& hash : hashes) {
            CC_SHA256_Update(&ctx, hash.data(), CC_SHA256_DIGEST_LENGTH);
        }
    }
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    char hex[CC_SHA256_DIGEST_LENGTH * 2 + 1];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    return std::string(hex, CC_SHA256_DIGEST_LENGTH * 2);
}

int open_existing(const std::string& path, u32 image_size) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size != static_cast<off_t>(image_size)) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool write_all(int fd, const u8* src, usize size, off_t at) {
    while (size != 0) {
        const ssize_t n = ::pwrite(fd, src, size, at);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        src += n;
        size -= static_cast<usize>(n);
        at += n;
    }
    return true;
}

}  // namespace

std::string image_layout_cache_dir() {
    if (!switches::core_pe::image_file_backing.read_now()) {
        return {};
    }
    if (const char* dir = switches::core_pe::image_layout_cache_dir.read_now();
        dir != nullptr && dir[0] != '\0') {
        return dir;
    }
    const char* home = std::getenv("HOME");
    if (home == nullptr || home[0] != '/') return {};
    return std::string(home) + "/Library/Caches/Vitreo/image-layouts";
}

int open_image_layout_file(std::span<const u8> pe_data, u32 image_size,
                           std::span<const ImageLayoutCopy> copies) {
    if (image_size == 0) return -1;
    for (const auto& c : copies) {
        if (c.file_offset > pe_data.size() ||
            c.size > pe_data.size() - c.file_offset ||
            c.rva > image_size || c.size > usize{image_size} - c.rva) {
            return -1;
        }
    }
    const std::string dir = image_layout_cache_dir();
    if (dir.empty()) return -1;

    const std::string path = dir + "/" + layout_key(pe_data, image_size, copies) + ".img";
    if (const int fd = open_existing(path, image_size); fd >= 0) return fd;

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::string tmp = dir + "/.tmp-XXXXXX";
    const int wfd = ::mkstemp(tmp.data());
    if (wfd < 0) return -1;
    bool ok = ::ftruncate(wfd, static_cast<off_t>(image_size)) == 0;
    for (const auto& c : copies) {
        if (!ok) break;
        ok = write_all(wfd, pe_data.data() + c.file_offset, c.size,
                       static_cast<off_t>(c.rva));
    }
    ok = ok && ::fchmod(wfd, 0444) == 0;
    ::close(wfd);
    // RENAME_EXCL: a concurrent loader that published first wins, and both
    // processes then map the same inode.
    if (!ok || ::renamex_np(tmp.c_str(), path.c_str(), RENAME_EXCL) != 0) {
        const bool lost_race = ok && errno == EEXIST;
        ::unlink(tmp.c_str());
        if (!lost_race) return -1;
    }
    return open_existing(path, image_size);
}

}  // namespace vitreo::pe
