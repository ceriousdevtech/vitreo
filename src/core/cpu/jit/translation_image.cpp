// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file translation_image.cpp
/// @brief Signed, shared translation image files (translation_image.hpp).

#include "translation_image.hpp"
#include "platform/host_bulk_mapping.hpp"

#include "translation_store.hpp"
#include "jit_host_helpers.hpp"
#include "jit_code_arena.hpp"
#include "jit_compiler.hpp"
#include "linear_fault.hpp"
#include "core/memory/guest_image_registry.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <mutex>
#include <cstddef>
#include <cstring>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace vitreo::cpu::jit::timage {

namespace {

constexpr u32 kMagic = 0x31495456u;  // "VTI1"
constexpr u32 kVersion = 1;

// xnu osfmk/kern/cs_blobs.h.
constexpr u32 kCsMagicEmbeddedSignature = 0xfade0cc0u;
constexpr u32 kCsMagicCodeDirectory = 0xfade0c02u;
constexpr u32 kCsSupportsExecSeg = 0x20400u;
constexpr u32 kCsAdhoc = 0x2u;
constexpr u8 kCsHashTypeSha256 = 2;
constexpr u8 kPageShift = 14;  // 16 KiB
constexpr usize kCodeDirectoryHeader = 88;  // through execSegFlags (v0x20400)

struct Header {
    u32 magic;
    u32 version;
    u64 code_offset;
    u64 code_size;
    u64 tables_offset;
    u64 tables_size;
    u64 sig_offset;
    u64 sig_size;
    u64 tables_mac;
    u64 header_mac;  ///< over every byte before this field
};
static_assert(sizeof(Header) == 72);

void put_be32(u8* p, u32 v) noexcept {
    p[0] = static_cast<u8>(v >> 24);
    p[1] = static_cast<u8>(v >> 16);
    p[2] = static_cast<u8>(v >> 8);
    p[3] = static_cast<u8>(v);
}

[[nodiscard]] usize round_up(usize v) noexcept { return (v + kPageSize - 1) & ~(kPageSize - 1); }

[[nodiscard]] bool write_all(int fd, const u8* data, usize size, u64 offset) {
    while (size != 0) {
        const ssize_t n = ::pwrite(fd, data, size, static_cast<off_t>(offset));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        data += n;
        size -= static_cast<usize>(n);
        offset += static_cast<u64>(n);
    }
    return true;
}

[[nodiscard]] bool read_all(int fd, u8* data, usize size, u64 offset) {
    while (size != 0) {
        const ssize_t n = ::pread(fd, data, size, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        size -= static_cast<usize>(n);
        offset += static_cast<u64>(n);
    }
    return true;
}

[[nodiscard]] u64 header_mac(const Header& h, const u8 key[16]) noexcept {
    return TranslationStore::siphash24(key, &h, offsetof(Header, header_mac));
}

}  // namespace

std::vector<u8> adhoc_signature(std::span<const u8> code, const char* identifier) {
    const usize pages = code.size() / kPageSize;
    const usize ident_len = std::strlen(identifier) + 1;
    const usize hash_offset = kCodeDirectoryHeader + ident_len;
    const usize cd_len = hash_offset + CC_SHA256_DIGEST_LENGTH * pages;
    const usize sb_len = 12 + 8 + cd_len;  // SuperBlob, one BlobIndex, CD
    std::vector<u8> sb(sb_len, 0);
    put_be32(&sb[0], kCsMagicEmbeddedSignature);
    put_be32(&sb[4], static_cast<u32>(sb_len));
    put_be32(&sb[8], 1);
    put_be32(&sb[12], 0);  // CSSLOT_CODEDIRECTORY
    put_be32(&sb[16], 20);
    u8* cd = &sb[20];
    put_be32(cd + 0, kCsMagicCodeDirectory);
    put_be32(cd + 4, static_cast<u32>(cd_len));
    put_be32(cd + 8, kCsSupportsExecSeg);
    put_be32(cd + 12, kCsAdhoc);
    put_be32(cd + 16, static_cast<u32>(hash_offset));
    put_be32(cd + 20, static_cast<u32>(kCodeDirectoryHeader));  // identOffset
    put_be32(cd + 24, 0);                                       // nSpecialSlots
    put_be32(cd + 28, static_cast<u32>(pages));                 // nCodeSlots
    put_be32(cd + 32, static_cast<u32>(code.size()));           // codeLimit
    cd[36] = CC_SHA256_DIGEST_LENGTH;
    cd[37] = kCsHashTypeSha256;
    cd[38] = 0;
    cd[39] = kPageShift;
    // spare2, scatterOffset, teamOffset, spare3, codeLimit64, execSegBase,
    // execSegLimit, execSegFlags: zero.
    std::memcpy(cd + kCodeDirectoryHeader, identifier, ident_len);
    for (usize i = 0; i < pages; ++i) {
        CC_SHA256(code.data() + i * kPageSize, static_cast<CC_LONG>(kPageSize),
                  cd + hash_offset + CC_SHA256_DIGEST_LENGTH * i);
    }
    return sb;
}

bool write_image(const std::string& path, std::span<const u8> code, std::span<const u8> tables,
                 const u8 mac_key[16], std::string& error) {
    if (code.empty()) {
        error = "empty code section";
        return false;
    }
    std::vector<u8> padded(round_up(code.size()), 0);
    std::memcpy(padded.data(), code.data(), code.size());
    const std::vector<u8> sig = adhoc_signature(padded, "vitreo.translation-image");

    Header h{};
    h.magic = kMagic;
    h.version = kVersion;
    h.code_offset = kPageSize;
    h.code_size = padded.size();
    h.tables_offset = h.code_offset + h.code_size;
    h.tables_size = tables.size();
    h.sig_offset = round_up(h.tables_offset + h.tables_size);
    h.sig_size = sig.size();
    h.tables_mac = TranslationStore::siphash24(mac_key, tables.data(), tables.size());
    h.header_mac = header_mac(h, mac_key);

    const std::string tmp = path + ".tmp." + std::to_string(::getpid());
    const int fd = ::open(tmp.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        error = "create " + tmp + ": " + std::strerror(errno);
        return false;
    }
    const bool ok = write_all(fd, reinterpret_cast<const u8*>(&h), sizeof h, 0) &&
                    write_all(fd, padded.data(), padded.size(), h.code_offset) &&
                    (tables.empty() || write_all(fd, tables.data(), tables.size(), h.tables_offset)) &&
                    write_all(fd, sig.data(), sig.size(), h.sig_offset) && ::fsync(fd) == 0;
    ::close(fd);
    if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
        error = "write " + path + ": " + std::strerror(errno);
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

usize image_block_count(const std::string& path, const u8 mac_key[16]) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    Header h{};
    TableHeader t{};
    const bool ok = read_all(fd, reinterpret_cast<u8*>(&h), sizeof h, 0) && h.magic == kMagic &&
                    h.version == kVersion && h.header_mac == header_mac(h, mac_key) &&
                    h.tables_size >= sizeof t &&
                    read_all(fd, reinterpret_cast<u8*>(&t), sizeof t, h.tables_offset) &&
                    t.magic == kTableMagic;
    ::close(fd);
    return ok ? t.count : 0;
}

MappedImage::~MappedImage() {
    if (m_code != nullptr) ::munmap(m_code, m_code_size);
    if (m_tables_map != nullptr) ::munmap(m_tables_map, m_tables_map_size);
    if (m_fd >= 0) ::close(m_fd);
}

std::unique_ptr<MappedImage> map_image(const std::string& path, const u8 mac_key[16],
                                       std::string& error) {
    std::unique_ptr<MappedImage> img(new MappedImage());
    img->m_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (img->m_fd < 0) {
        error = "open " + path + ": " + std::strerror(errno);
        return nullptr;
    }
    struct stat st{};
    Header h{};
    if (::fstat(img->m_fd, &st) != 0 || st.st_uid != ::getuid() ||
        !read_all(img->m_fd, reinterpret_cast<u8*>(&h), sizeof h, 0)) {
        error = "unreadable or foreign image";
        return nullptr;
    }
    const u64 file = static_cast<u64>(st.st_size);
    if (h.magic != kMagic || h.version != kVersion || h.header_mac != header_mac(h, mac_key) ||
        h.code_offset != kPageSize || h.code_size == 0 || h.code_size % kPageSize != 0 ||
        h.tables_offset != h.code_offset + h.code_size || h.tables_size > file ||
        h.tables_offset + h.tables_size > h.sig_offset || h.sig_offset % kPageSize != 0 ||
        h.sig_size == 0 || h.sig_size > (1u << 26) || h.sig_offset + h.sig_size > file) {
        error = "bad image header";
        return nullptr;
    }
    std::vector<u8> sig(h.sig_size);
    if (!read_all(img->m_fd, sig.data(), sig.size(), h.sig_offset)) {
        error = "unreadable signature";
        return nullptr;
    }
    fsignatures_t fs{};
    fs.fs_file_start = static_cast<off_t>(h.code_offset);
    fs.fs_blob_start = sig.data();
    fs.fs_blob_size = sig.size();
    if (::fcntl(img->m_fd, F_ADDSIGS, &fs) != 0) {
        error = std::string("F_ADDSIGS: ") + std::strerror(errno);
        return nullptr;
    }
    void* code = ::mmap(::vitreo::platform::host_bulk_mapping_hint(), h.code_size, PROT_READ | PROT_EXEC, MAP_SHARED, img->m_fd,
                        static_cast<off_t>(h.code_offset));
    if (code == MAP_FAILED) {
        error = std::string("map code: ") + std::strerror(errno);
        return nullptr;
    }
    img->m_code = static_cast<u8*>(code);
    img->m_code_size = h.code_size;
    if (h.tables_size != 0) {
        const u64 start = h.tables_offset;  // page aligned: code is whole pages
        img->m_tables_map_size = h.tables_size;
        void* t = ::mmap(::vitreo::platform::host_bulk_mapping_hint(), img->m_tables_map_size, PROT_READ, MAP_SHARED, img->m_fd,
                         static_cast<off_t>(start));
        if (t == MAP_FAILED) {
            error = std::string("map tables: ") + std::strerror(errno);
            return nullptr;
        }
        img->m_tables_map = static_cast<u8*>(t);
        img->m_tables = img->m_tables_map;
        img->m_tables_size = h.tables_size;
    }
    if (TranslationStore::siphash24(mac_key, img->m_tables, img->m_tables_size) != h.tables_mac) {
        error = "table MAC mismatch";
        return nullptr;
    }
    return img;
}

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------

namespace {

constexpr usize kMaxImages = 64;
// Append-only: a registered image stays mapped for the process lifetime, so
// a pointer read from the table is never dangling (signal-safe readers).
std::array<std::atomic<const LoadedImage*>, kMaxImages> g_images{};
std::atomic<usize> g_image_count{0};
std::atomic<u64> g_image_map_epoch{0};
std::mutex g_register_mutex;
std::atomic<bool> g_withdrawn{false};

[[nodiscard]] bool code_in(const LoadedImage& img, const void* code) noexcept {
    const u8* p = static_cast<const u8*>(code);
    return p >= img.map->code() && p < img.map->code() + img.map->code_size();
}

}  // namespace

const BlockEntry* LoadedImage::find(u64 addr) const noexcept {
    const BlockEntry* end = entries + header.count;
    const BlockEntry* it = std::lower_bound(
        entries, end, addr,
        [](const BlockEntry& e, u64 a) { return e.guest_addr < a; });
    return it != end && it->guest_addr == addr ? it : nullptr;
}

u32 current_link_token() noexcept {
    return g_withdrawn.load(std::memory_order_acquire) ? 0u : kImageLinkTokenValid;
}

const LoadedImage* load_image(const std::string& path, const u8 mac_key[16],
                              std::string& error, const LoadTarget* target) {
    auto map = map_image(path, mac_key, error);
    if (!map) return nullptr;
    const auto tables = map->tables();
    TableHeader h{};
    if (tables.size() < sizeof h) {
        error = "short tables";
        return nullptr;
    }
    std::memcpy(&h, tables.data(), sizeof h);
    const u64 entries_end = sizeof h + static_cast<u64>(h.count) * sizeof(BlockEntry);
    if (h.magic != kTableMagic || h.version != kTableVersion || h.count == 0 ||
        h.image_size == 0 || h.image_base + h.image_size < h.image_base ||
        entries_end > tables.size() ||
        reinterpret_cast<uintptr_t>(tables.data() + sizeof h) % alignof(BlockEntry) != 0) {
        error = "bad tables";
        return nullptr;
    }
    if (h.code_ranges_offset % alignof(CodeRange) != 0 || h.code_ranges_offset > tables.size() ||
        h.code_range_count > (tables.size() - h.code_ranges_offset) / sizeof(CodeRange)) {
        error = "bad code ranges";
        return nullptr;
    }
    const std::span<const CodeRange> ranges{
        reinterpret_cast<const CodeRange*>(tables.data() + h.code_ranges_offset),
        h.code_range_count};
    for (usize i = 0; i < ranges.size(); ++i) {
        if (ranges[i].block >= h.count || (i != 0 && ranges[i - 1].begin >= ranges[i].begin)) {
            error = "bad code ranges";
            return nullptr;
        }
    }
    if (h.helper_list_hash != host_helper_list_hash()) {
        error = "built against another host helper list";
        return nullptr;
    }
    if (target != nullptr &&
        (h.image_base != target->base || h.image_size != target->end - target->base ||
         h.image_id != target->id || h.is_64bit != static_cast<u32>(target->is_64bit))) {
        error = "image identity mismatch";
        return nullptr;
    }
    const u64 image_end = h.image_base + h.image_size;
    constexpr u32 page_shift = GuestImageRegistry::kPageShift;
    std::vector<u64> pages;
    if (target != nullptr) {
        const usize last_page = (h.image_size - 1) >> page_shift;
        pages.resize(last_page / 64 + 1);
    }
    const auto* entries = reinterpret_cast<const BlockEntry*>(tables.data() + sizeof h);
    for (u32 i = 0; i < h.count; ++i) {
        const BlockEntry& e = entries[i];
        if ((i != 0 && entries[i - 1].guest_addr >= e.guest_addr) || e.guest_size == 0 ||
            e.guest_addr < h.image_base || e.guest_addr >= image_end ||
            e.guest_size > image_end - e.guest_addr ||
            e.code_size == 0 || e.code_size % 4 != 0 || e.code_offset % 4 != 0 ||
            static_cast<u64>(e.code_offset) + e.code_size > map->code_size() ||
            (e.cold_size != 0 &&
             (e.cold_offset < e.code_size || e.cold_offset % 4 != 0 ||
              e.cold_size % 4 != 0 ||
              static_cast<u64>(e.cold_offset) + e.cold_size > 0xFFFFu ||
              static_cast<u64>(e.code_offset) + e.cold_offset + e.cold_size >
                  map->code_size())) ||
            static_cast<u64>(e.guest_bytes_offset) + e.guest_size > tables.size() ||
            static_cast<u64>(e.meta_offset) + e.meta_len > tables.size() ||
            (e.rip_map_offset != 0 &&
             (e.rip_map_offset % 8 != 0 || e.rip_map_offset > tables.size() ||
              !packed_rip_map_fits(tables.data() + e.rip_map_offset,
                                   tables.size() - e.rip_map_offset)))) {
            error = "bad block entry";
            return nullptr;
        }
        if (target != nullptr) {
            const usize first = (e.guest_addr - h.image_base) >> page_shift;
            const usize last = (e.guest_addr - h.image_base + e.guest_size - 1) >> page_shift;
            for (usize page = first; page <= last; ++page) {
                pages[page / 64] |= u64{1} << (page % 64);
            }
        }
    }
    auto img = std::make_unique<LoadedImage>();
    img->header = h;
    img->entries = entries;
    img->tables = tables;
    img->code_ranges = ranges;
    img->map = std::move(map);
    const LoadedImage* published = nullptr;
    const auto publish = [&] {
        std::lock_guard lock(g_register_mutex);
        const usize n = g_image_count.load(std::memory_order_relaxed);
        if (n >= kMaxImages) {
            error = "image table full";
            return;
        }
        const auto lo = reinterpret_cast<uintptr_t>(img->map->code());
        if (!note_jit_code_range(lo, lo + img->map->code_size())) {
            error = "no fault-handler range slot";
            return;
        }
        GuestImageRegistry::set_modified_listener(&note_guest_range_unclean);
        published = img.release();
        g_images[n].store(published, std::memory_order_release);
        g_image_count.store(n + 1, std::memory_order_release);
        g_image_map_epoch.fetch_add(1, std::memory_order_acq_rel);
    };
    if (target == nullptr) {
        publish();
    } else if (!target->registry.publish_if_clean(
                   GuestImageIdentity{h.image_base, image_end, h.image_id}, pages, publish)) {
        error = "guest image changed before publication";
    }
    return published;
}

const LoadedImage* image_for(u64 addr, bool is_64bit) noexcept {
    if (g_withdrawn.load(std::memory_order_acquire)) return nullptr;
    const usize n = g_image_count.load(std::memory_order_acquire);
    // Newest registration first: a rebuilt .tci is appended beside the
    // process's earlier mapping of the same PE range, and adopters must
    // see the larger file (an old map of 83k blocks once shadowed
    // a rebuild of 397k).
    for (usize i = n; i > 0; --i) {
        const LoadedImage* img = g_images[i - 1].load(std::memory_order_acquire);
        if (img != nullptr && (img->header.is_64bit != 0) == is_64bit &&
            addr >= img->header.image_base &&
            addr < img->header.image_base + img->header.image_size) {
            return img;
        }
    }
    return nullptr;
}

const LoadedImage* image_for_identity(u64 image_id, u64 image_base,
                                      bool is_64bit) noexcept {
    if (g_withdrawn.load(std::memory_order_acquire)) return nullptr;
    const usize n = g_image_count.load(std::memory_order_acquire);
    for (usize i = n; i > 0; --i) {
        const LoadedImage* img = g_images[i - 1].load(std::memory_order_acquire);
        if (img != nullptr && (img->header.is_64bit != 0) == is_64bit &&
            img->header.image_id == image_id && img->header.image_base == image_base) {
            return img;
        }
    }
    return nullptr;
}

bool any_images_mapped() noexcept {
    return g_image_count.load(std::memory_order_acquire) != 0 &&
           !g_withdrawn.load(std::memory_order_acquire);
}

u64 image_map_epoch() noexcept {
    return g_image_map_epoch.load(std::memory_order_acquire);
}

std::vector<MappedImageRange> mapped_image_ranges() {
    std::vector<MappedImageRange> out;
    if (g_withdrawn.load(std::memory_order_acquire)) return out;
    const usize n = g_image_count.load(std::memory_order_acquire);
    out.reserve(n);
    for (usize i = 0; i < n; ++i) {
        const LoadedImage* img = g_images[i].load(std::memory_order_acquire);
        if (img == nullptr) continue;
        out.push_back(MappedImageRange{img->header.image_base, img->header.image_size,
                                       img->header.is_64bit != 0});
    }
    return out;
}

void withdraw_all_images() noexcept {
    if (g_withdrawn.exchange(true, std::memory_order_acq_rel)) return;
    const usize n = g_image_count.load(std::memory_order_acquire);
    if (n == 0) return;
    // Image edges fail closed through image_link_token (current_link_token
    // now answers 0). Private blocks may hold direct links patched INTO
    // image entries, guarded only by the link generation: fail those closed
    // too, and drop every thread's return predictors (the 32-bit RSB and the
    // RET sticky ring hold host entries that may lie in image code).
    for (usize i = 0; i < n; ++i) {
        const LoadedImage* img = g_images[i].load(std::memory_order_acquire);
        if (img == nullptr) continue;
        JitCompiler::withdraw_image_links(img->header.image_base,
                                          static_cast<usize>(img->header.image_size), false);
    }
    JitCompiler::withdraw_image_links(0, 0, true);
    std::fprintf(stderr, "[timage] images withdrawn in pid %d\n", static_cast<int>(::getpid()));
}

void reset_for_test() noexcept {
    std::lock_guard lock(g_register_mutex);
    g_image_count.store(0, std::memory_order_release);
    for (auto& slot : g_images) slot.store(nullptr, std::memory_order_release);
    g_withdrawn.store(false, std::memory_order_release);
    g_image_map_epoch.store(0, std::memory_order_release);
}

bool g_withdrawn_for_liveness() noexcept {
    return g_withdrawn.load(std::memory_order_acquire);
}

bool code_in_any_image(const void* code) noexcept {
    const usize n = g_image_count.load(std::memory_order_acquire);
    for (usize i = 0; i < n; ++i) {
        const LoadedImage* img = g_images[i].load(std::memory_order_acquire);
        if (img != nullptr && code_in(*img, code)) return true;
    }
    return false;
}

const void* rip_map_for(uintptr_t pc, u32& offset) noexcept {
    const usize n = g_image_count.load(std::memory_order_acquire);
    for (usize i = 0; i < n; ++i) {
        const LoadedImage* img = g_images[i].load(std::memory_order_acquire);
        if (img == nullptr || !code_in(*img, reinterpret_cast<const void*>(pc))) continue;
        const u32 at = static_cast<u32>(pc - reinterpret_cast<uintptr_t>(img->map->code()));
        const auto next = std::upper_bound(
            img->code_ranges.begin(), img->code_ranges.end(), at,
            [](u32 a, const CodeRange& r) { return a < r.begin; });
        if (next == img->code_ranges.begin()) return nullptr;
        const BlockEntry& e = img->entries[(next - 1)->block];
        if (at < e.code_offset || e.rip_map_offset == 0) return nullptr;
        const u32 in = at - e.code_offset;
        if (in >= e.code_size && (in < e.cold_offset || in - e.cold_offset >= e.cold_size)) {
            return nullptr;
        }
        offset = in;
        return img->tables.data() + e.rip_map_offset;
    }
    return nullptr;
}

void note_guest_range_unclean(u64 lo, u64 hi) noexcept {
    if (g_withdrawn.load(std::memory_order_acquire)) return;
    const usize n = g_image_count.load(std::memory_order_acquire);
    for (usize i = 0; i < n; ++i) {
        const LoadedImage* img = g_images[i].load(std::memory_order_acquire);
        if (img == nullptr || lo >= img->header.image_base + img->header.image_size ||
            hi <= img->header.image_base) {
            continue;
        }
        // Only a write over a block the image holds makes its code stale.
        // Blocks are < 64 KiB of guest bytes, so one starting before lo-64K
        // cannot reach lo.
        bool overlaps = (lo == 0 && hi == ~u64{0});
        const BlockEntry* end = img->entries + img->header.count;
        const u64 from = lo > (u64{1} << 16) ? lo - (u64{1} << 16) : 0;
        for (const BlockEntry* e = std::lower_bound(
                 img->entries, end, from,
                 [](const BlockEntry& b, u64 a) { return b.guest_addr < a; });
             !overlaps && e != end && e->guest_addr < hi; ++e) {
            overlaps = e->guest_addr + e->guest_size > lo;
        }
        if (overlaps) {
            char buf[128];
            const int len = std::snprintf(buf, sizeof buf,
                                          "[timage] guest range %llx-%llx unclean\n",
                                          static_cast<unsigned long long>(lo),
                                          static_cast<unsigned long long>(hi));
            (void)!::write(2, buf, static_cast<size_t>(len));
            withdraw_all_images();
            return;
        }
    }
}

}  // namespace vitreo::cpu::jit::timage

namespace vitreo::cpu::jit {

bool image_code_live(const void* code) noexcept {
    if (timage::g_withdrawn_for_liveness()) return false;
    return timage::code_in_any_image(code);
}

}  // namespace vitreo::cpu::jit
