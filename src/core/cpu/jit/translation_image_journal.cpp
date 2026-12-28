// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file translation_image_journal.cpp
/// @brief See translation_image_journal.hpp.

#include "core/cpu/jit/translation_image_journal.hpp"

#include "core/cpu/jit/jit_host_helpers.hpp"
#include "core/cpu/jit/translation_store.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace vitreo::cpu::jit::timage {

namespace {

constexpr u32 kFrameMagic = 0x464A4956u;  // "VIJF"
constexpr u64 kIdentityMagic = 0x31304A4956ull;  // "VIJ01"
/// The journal of a large image reaches the image's own size (~1 GB).
constexpr u64 kMinFreeBytes = u64{4} << 30;

struct FileHeader {
    u64 magic{kIdentityMagic};
    TableHeader identity{};
    u64 mac{0};
};
static_assert(sizeof(FileHeader) == 112);

struct FrameHeader {
    u32 magic{kFrameMagic};
    u32 count{0};
    u64 size{0};  ///< whole frame, MAC included
    u64 at{0};    ///< file offset, so that a frame is valid only in its place
};
static_assert(sizeof(FrameHeader) == 24);

struct BlockHeader {
    u64 addr{0};
    u32 guest_size{0};
    u32 emission_size{0};
};
static_assert(sizeof(BlockHeader) == 16);

[[nodiscard]] bool write_at(int fd, const void* data, usize size, u64 at) {
    const u8* p = static_cast<const u8*>(data);
    while (size != 0) {
        const ssize_t n = ::pwrite(fd, p, size, static_cast<off_t>(at));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        size -= static_cast<usize>(n);
        at += static_cast<u64>(n);
    }
    return true;
}

template <typename T>
void put(std::vector<u8>& out, const T& value) {
    const u8* p = reinterpret_cast<const u8*>(&value);
    out.insert(out.end(), p, p + sizeof value);
}

}  // namespace

std::unique_ptr<ImageJournal> ImageJournal::open(const std::string& path, const u8 mac_key[16],
                                                 TableHeader identity) {
    std::unique_ptr<ImageJournal> j(new ImageJournal());
    j->m_path = path;
    std::memcpy(j->m_key, mac_key, sizeof j->m_key);
    j->m_fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    struct stat st{};
    if (j->m_fd < 0 || ::fstat(j->m_fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != ::getuid()) {
        return nullptr;
    }
    identity.count = 0;
    identity.helper_list_hash = host_helper_list_hash();
    FileHeader want{};
    want.identity = identity;
    want.mac = TranslationStore::siphash24(mac_key, &want, offsetof(FileHeader, mac));

    FileHeader have{};
    const u64 file = static_cast<u64>(st.st_size);
    j->m_end = sizeof want;
    if (::pread(j->m_fd, &have, sizeof have, 0) == static_cast<ssize_t>(sizeof have) &&
        std::memcmp(&have, &want, sizeof want) == 0) {
        for (;;) {
            FrameHeader f{};
            if (file - j->m_end < sizeof f + sizeof(u64) ||
                ::pread(j->m_fd, &f, sizeof f, static_cast<off_t>(j->m_end)) !=
                    static_cast<ssize_t>(sizeof f) ||
                f.magic != kFrameMagic || f.at != j->m_end ||
                f.size < sizeof f + sizeof(u64) || f.size > file - j->m_end) {
                break;
            }
            j->m_frames.push_back(Frame{f.at, f.size});
            j->m_end += f.size;
        }
        if (file != j->m_end && ::ftruncate(j->m_fd, static_cast<off_t>(j->m_end)) != 0) {
            return nullptr;
        }
    } else if (::ftruncate(j->m_fd, 0) != 0 || !write_at(j->m_fd, &want, sizeof want, 0)) {
        return nullptr;
    }
    if (!j->m_frames.empty()) {
        void* map = ::mmap(nullptr, j->m_end, PROT_READ, MAP_PRIVATE, j->m_fd, 0);
        if (map == MAP_FAILED) return nullptr;
        j->m_map = static_cast<const u8*>(map);
        j->m_map_size = j->m_end;
    }
    struct statvfs vfs{};
    j->m_failed = ::fstatvfs(j->m_fd, &vfs) != 0 ||
                  static_cast<u64>(vfs.f_bavail) * vfs.f_frsize < kMinFreeBytes;
    return j;
}

ImageJournal::~ImageJournal() {
    if (m_map != nullptr) ::munmap(const_cast<u8*>(m_map), m_map_size);
    if (m_fd >= 0) ::close(m_fd);
}

std::vector<ImageJournal::Block> ImageJournal::read(usize index) const {
    const Frame& f = m_frames[index];
    const u8* p = m_map + f.at;
    const u8* const end = p + f.size - sizeof(u64);
    u64 mac = 0;
    std::memcpy(&mac, end, sizeof mac);
    if (TranslationStore::siphash24(m_key, p, f.size - sizeof mac) != mac) return {};
    FrameHeader h{};
    std::memcpy(&h, p, sizeof h);
    p += sizeof h;
    std::vector<Block> out;
    out.reserve(std::min<usize>(h.count, f.size / sizeof(BlockHeader)));
    for (u32 i = 0; i < h.count; ++i) {
        BlockHeader b{};
        if (static_cast<usize>(end - p) < sizeof b) return {};
        std::memcpy(&b, p, sizeof b);
        p += sizeof b;
        if (b.guest_size == 0 ||
            static_cast<u64>(end - p) < u64{b.guest_size} + b.emission_size) {
            return {};
        }
        Block& block = out.emplace_back();
        block.addr = b.addr;
        block.guest_bytes.assign(p, p + b.guest_size);
        p += b.guest_size;
        if (!decode_stored_emission(p, b.emission_size, block.emission) ||
            !stored_emission_well_formed(block.emission)) {
            return {};
        }
        p += b.emission_size;
    }
    return out;
}

void ImageJournal::append(std::span<const Block> batch) {
    std::vector<u8> frame(sizeof(FrameHeader));
    std::vector<u8> emission;
    FrameHeader h{};
    for (const Block& block : batch) {
        if (block.guest_bytes.empty()) continue;
        emission.clear();
        encode_stored_emission(block.emission, emission);
        put(frame, BlockHeader{block.addr, static_cast<u32>(block.guest_bytes.size()),
                               static_cast<u32>(emission.size())});
        frame.insert(frame.end(), block.guest_bytes.begin(), block.guest_bytes.end());
        frame.insert(frame.end(), emission.begin(), emission.end());
        ++h.count;
    }
    if (h.count == 0) return;
    h.size = frame.size() + sizeof(u64);
    {
        std::lock_guard lock(m_mutex);
        if (m_failed) return;
        h.at = m_end;
        m_end += h.size;
    }
    std::memcpy(frame.data(), &h, sizeof h);
    put(frame, TranslationStore::siphash24(m_key, frame.data(), frame.size()));
    std::lock_guard lock(m_mutex);
    if (!m_failed && !write_at(m_fd, frame.data(), frame.size(), h.at)) m_failed = true;
}

void ImageJournal::discard() noexcept { ::unlink(m_path.c_str()); }

}  // namespace vitreo::cpu::jit::timage
