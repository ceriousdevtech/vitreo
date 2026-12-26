// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file translation_store_index.cpp
/// @brief See translation_store_index.hpp.

#include "translation_store_index.hpp"

#include "platform/host_bulk_mapping.hpp"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace vitreo::cpu::jit::tstore {

namespace {

constexpr u32 kIndexMagic = 0x32495354u;  // "TSI2"

struct FileHeader {
    u32 magic;
    u32 version;
    u64 identity;
    u64 segments;
    u64 slots;
    u64 shapes;
    u64 reserved[3];
};
static_assert(sizeof(FileHeader) == 64);

/// A power of two that @p n entries fill to at most three quarters.
usize table_size(usize n) noexcept {
    return n == 0 ? 0 : std::bit_ceil(std::max<usize>(64, n + n / 3 + 1));
}

bool table_size_ok(u64 n) noexcept {
    return n == 0 || (std::has_single_bit(n) && n <= u64{1} << 32);
}

bool write_all(int fd, const void* data, usize n) noexcept {
    const auto* p = static_cast<const u8*>(data);
    while (n != 0) {
        const ssize_t w = ::write(fd, p, std::min<usize>(n, usize{1} << 30));
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= static_cast<usize>(w);
    }
    return true;
}

}  // namespace

IndexTables::IndexTables(std::span<const IndexRecord> records) {
    if (records.empty()) return;
    m_slots.resize(table_size(records.size()));
    const usize mask = m_slots.size() - 1;
    usize shaped = 0;
    for (const IndexRecord& r : records) {
        if (r.segment >= kIndexMaxSegments || (r.offset & 7) != 0) continue;
        usize i = static_cast<usize>(r.tag) & mask;
        while (m_slots[i] != 0) i = (i + 1) & mask;
        m_slots[i] = IndexView::pack(r.tag, r.segment, r.offset);
        shaped += r.shape != 0;
    }
    m_shapes.resize(table_size(shaped));
    for (const IndexRecord& r : records) {
        if (r.shape == 0 || r.segment >= kIndexMaxSegments || (r.offset & 7) != 0) continue;
        const usize shape_mask = m_shapes.size() - 1;
        for (usize i = IndexView::shape_home(r.start_addr) & shape_mask;;
             i = (i + 1) & shape_mask) {
            IndexShape& s = m_shapes[i];
            if (s.shape == 0) {
                s = IndexShape{r.start_addr, r.guest_size, r.shape};
                break;
            }
            if (s.addr == r.start_addr && s.guest_size == r.guest_size && s.shape == r.shape) {
                break;  // tier/pin/policy siblings share one shape
            }
        }
    }
}

std::optional<SharedIndexFile> SharedIndexFile::open(const std::string& path, u32 version) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return std::nullopt;
    struct stat sb{};
    void* map = MAP_FAILED;
    usize size = 0;
    if (::fstat(fd, &sb) == 0 && sb.st_size >= static_cast<off_t>(sizeof(FileHeader))) {
        size = static_cast<usize>(sb.st_size);
        map = ::mmap(::vitreo::platform::host_bulk_mapping_hint(), size, PROT_READ, MAP_SHARED,
                     fd, 0);
    }
    ::close(fd);
    if (map == MAP_FAILED) return std::nullopt;
    SharedIndexFile file;
    file.m_map = map;
    file.m_size = size;
    FileHeader h;
    std::memcpy(&h, map, sizeof h);
    if (h.magic != kIndexMagic || h.version != version || h.segments > kIndexMaxSegments ||
        !table_size_ok(h.slots) || !table_size_ok(h.shapes) ||
        size != sizeof h + h.segments * sizeof(IndexSegment) + h.slots * sizeof(u64) +
                    h.shapes * sizeof(IndexShape)) {
        return std::nullopt;
    }
    const auto* p = static_cast<const u8*>(map) + sizeof h;
    file.m_identity = h.identity;
    file.m_segments = {reinterpret_cast<const IndexSegment*>(p), h.segments};
    p += h.segments * sizeof(IndexSegment);
    file.m_view.shapes = {reinterpret_cast<const IndexShape*>(p), h.shapes};
    p += h.shapes * sizeof(IndexShape);
    file.m_view.slots = {reinterpret_cast<const u64*>(p), h.slots};
    // Probes are random: have the pages read in one go, not one by one.
    (void)::madvise(map, size, MADV_WILLNEED);
    return file;
}

bool SharedIndexFile::write(const std::string& path, const std::string& tmp_path, u32 version,
                            std::span<const IndexSegment> segments,
                            std::span<const IndexRecord> records) {
    if (segments.size() > kIndexMaxSegments) return false;
    const int fd = ::open(tmp_path.c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool ok = ::flock(fd, LOCK_EX | LOCK_NB) == 0;
    {
        const IndexTables tables(records);
        const IndexView view = tables.view();
        FileHeader h{};
        h.magic = kIndexMagic;
        h.version = version;
        ::arc4random_buf(&h.identity, sizeof h.identity);
        h.segments = segments.size();
        h.slots = view.slots.size();
        h.shapes = view.shapes.size();
        ok = ok && write_all(fd, &h, sizeof h) &&
             write_all(fd, segments.data(), segments.size_bytes()) &&
             write_all(fd, view.shapes.data(), view.shapes.size_bytes()) &&
             write_all(fd, view.slots.data(), view.slots.size_bytes()) && ::fsync(fd) == 0;
    }
    ok = ok && ::rename(tmp_path.c_str(), path.c_str()) == 0;
    if (!ok) ::unlink(tmp_path.c_str());
    ::close(fd);
    return ok;
}

SharedIndexFile::SharedIndexFile(SharedIndexFile&& o) noexcept { *this = std::move(o); }

SharedIndexFile& SharedIndexFile::operator=(SharedIndexFile&& o) noexcept {
    std::swap(m_map, o.m_map);
    std::swap(m_size, o.m_size);
    std::swap(m_identity, o.m_identity);
    std::swap(m_segments, o.m_segments);
    std::swap(m_view, o.m_view);
    return *this;
}

SharedIndexFile::~SharedIndexFile() {
    if (m_map != nullptr) ::munmap(m_map, m_size);
}

}  // namespace vitreo::cpu::jit::tstore
