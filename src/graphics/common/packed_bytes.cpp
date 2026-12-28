// SPDX-License-Identifier: LGPL-2.1-only

#include "graphics/common/packed_bytes.hpp"

#include "graphics/common/background_work.hpp"

#include <compression.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/mount.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace vitreo::graphics {

namespace {

constexpr u64 kMemoryLimit = u64{64} << 20;
std::atomic<u64> g_memory_limit{kMemoryLimit};
std::atomic<u64> g_memory_bytes{0};
std::atomic<u64> g_plain_bytes{0};

/// An unlinked temporary file of 4 KB blocks. Its pages are the system's to
/// drop when memory is short, where the same bytes on the heap would be
/// swapped out: they do not compress again.
class PackedFile {
public:
    /// The offset @p size bytes at @p data were written to; nothing when they
    /// must stay in memory (no file, the volume is nearly full, a write error).
    std::optional<u64> store(const u8* data, usize size) {
        const u64 length = blocks(size);
        u64 offset = 0;
        {
            std::lock_guard lock(m_mutex);
            if (!open() || !take(length, offset)) return std::nullopt;
        }
        for (usize done = 0; done < size;) {
            const ssize_t n = ::pwrite(m_fd, data + done, size - done,
                                       static_cast<off_t>(offset + done));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                release(offset, size);
                return std::nullopt;
            }
            done += static_cast<usize>(n);
        }
        return offset;
    }

    [[nodiscard]] bool load(u64 offset, u8* out, usize size) const {
        for (usize done = 0; done < size;) {
            const ssize_t n = ::pread(m_fd, out + done, size - done,
                                      static_cast<off_t>(offset + done));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            done += static_cast<usize>(n);
        }
        return true;
    }

    void release(u64 offset, usize size) {
        const u64 length = blocks(size);
        std::lock_guard lock(m_mutex);
        m_live -= length;
        auto next = m_free.lower_bound(offset);
        if (next != m_free.begin()) {
            const auto previous = std::prev(next);
            if (previous->first + previous->second == offset) {
                previous->second += length;
                if (next != m_free.end() && offset + length == next->first) {
                    previous->second += next->second;
                    m_free.erase(next);
                }
                return;
            }
        }
        if (next != m_free.end() && offset + length == next->first) {
            const u64 joined = length + next->second;
            next = m_free.erase(next);
            m_free.emplace_hint(next, offset, joined);
            return;
        }
        m_free.emplace_hint(next, offset, length);
    }

    void usage(PackedUsage& out) {
        std::lock_guard lock(m_mutex);
        out.file_bytes = m_live;
        out.file_size = m_end;
    }

private:
    static constexpr u64 kBlock = 4096;
    static constexpr u64 kLargest = u64{4} << 30;
    /// The volume's free space is looked at once per this much growth, and
    /// the file does not grow when less than kSpare is left.
    static constexpr u64 kGrowth = u64{64} << 20;
    static constexpr u64 kSpare = u64{4} << 30;

    static u64 blocks(usize size) { return (u64{size} + kBlock - 1) / kBlock * kBlock; }

    bool open() {
        if (m_fd >= 0) return true;
        if (m_refused) return false;
        char directory[PATH_MAX] = "/tmp/";
        (void)::confstr(_CS_DARWIN_USER_TEMP_DIR, directory, sizeof(directory));
        std::string path = std::string(directory) + "/vitreo-shaders.XXXXXX";
        m_fd = ::mkostemp(path.data(), O_CLOEXEC);
        if (m_fd >= 0) (void)::unlink(path.c_str());
        m_refused = m_fd < 0;
        return !m_refused;
    }

    /// First fit in the freed blocks, else the end of the file.
    bool take(u64 length, u64& offset) {
        for (auto at = m_free.begin(); at != m_free.end(); ++at) {
            if (at->second < length) continue;
            offset = at->first;
            const u64 rest = at->second - length;
            const auto next = m_free.erase(at);
            if (rest != 0) m_free.emplace_hint(next, offset + length, rest);
            m_live += length;
            return true;
        }
        if (m_end + length > kLargest) return false;
        if (m_end + length > m_checked) {
            struct statfs volume {};
            if (::fstatfs(m_fd, &volume) != 0 ||
                u64{volume.f_bavail} * volume.f_bsize < kSpare + length) {
                return false;
            }
            m_checked = m_end + length + kGrowth;
        }
        offset = m_end;
        m_end += length;
        m_live += length;
        return true;
    }

    std::mutex m_mutex;
    int m_fd{-1};
    bool m_refused{false};
    u64 m_end{0};
    u64 m_checked{0};
    u64 m_live{0};
    std::map<u64, u64> m_free;  ///< length by offset
};

PackedFile& packed_file() {
    // Never destroyed: pipelines may be released during process exit.
    static auto* const file = new PackedFile();
    return *file;
}

}  // namespace

PackedUsage packed_usage() {
    PackedUsage usage;
    usage.plain_bytes = g_plain_bytes.load(std::memory_order_relaxed);
    usage.memory_bytes = g_memory_bytes.load(std::memory_order_relaxed);
    packed_file().usage(usage);
    return usage;
}

u64 set_packed_memory_limit_for_test(u64 bytes) { return g_memory_limit.exchange(bytes); }

PackedBytes::PackedBytes(std::shared_ptr<const std::string> content)
    : m_plain(std::move(content)), m_size(m_plain->size()), m_decoded_size(m_size) {
    g_plain_bytes.fetch_add(m_size, std::memory_order_relaxed);
}

PackedBytes::PackedBytes(usize size, const StoredSlice& stored)
    : m_size(size), m_decoded_size(stored.decoded), m_offset(stored.offset) {
    keep(stored.lz4.data(), stored.lz4.size(), Form::Lz4);
}

std::shared_ptr<const std::string> PackedBytes::plain() const {
    os_unfair_lock_lock(&m_lock);
    std::shared_ptr<const std::string> held = m_plain;
    os_unfair_lock_unlock(&m_lock);
    return held;
}

usize PackedBytes::packed_size() const { return plain() != nullptr ? m_size : m_packed_size; }

void PackedBytes::pack(bool quick) {
    std::shared_ptr<const std::string> content = plain();
    if (content == nullptr) return;
    const auto* bytes = reinterpret_cast<const u8*>(content->data());
    if (m_size != 0) {
        // LZFSE: MSL shrinks 5 to 6 times (LZ4: 3 to 3.5) and unpacks as
        // fast, about 2 GB/s.
        // Room for less than the content: what does not shrink is kept as it is.
        std::vector<u8> packed(m_size);
        const usize written =
            compression_encode_buffer(packed.data(), packed.size() - 1, bytes, m_size, nullptr,
                                      quick ? COMPRESSION_LZ4 : COMPRESSION_LZFSE);
        if (written == 0) {
            keep(bytes, m_size, Form::Raw);
        } else {
            keep(packed.data(), written, quick ? Form::Lz4 : Form::Lzfse);
        }
    }
    os_unfair_lock_lock(&m_lock);
    m_plain.reset();
    os_unfair_lock_unlock(&m_lock);
    g_plain_bytes.fetch_sub(m_size, std::memory_order_relaxed);
}

void PackedBytes::keep(const u8* bytes, usize size, Form form) {
    m_form = form;
    m_packed_size = size;
    if (g_memory_bytes.fetch_add(m_packed_size, std::memory_order_relaxed) + m_packed_size >
        g_memory_limit.load(std::memory_order_relaxed)) {
        if (const auto offset = packed_file().store(bytes, m_packed_size)) {
            g_memory_bytes.fetch_sub(m_packed_size, std::memory_order_relaxed);
            m_file_offset = *offset;
            return;
        }
    }
    m_packed = std::make_unique_for_overwrite<u8[]>(m_packed_size);
    std::memcpy(m_packed.get(), bytes, m_packed_size);
}

PackedBytes::~PackedBytes() {
    if (m_plain != nullptr) {
        g_plain_bytes.fetch_sub(m_size, std::memory_order_relaxed);
    } else if (m_packed != nullptr) {
        g_memory_bytes.fetch_sub(m_packed_size, std::memory_order_relaxed);
    } else if (m_packed_size != 0) {
        packed_file().release(m_file_offset, m_packed_size);
    }
}

void PackedBytes::unpack(u8* out) const {
    if (m_size == 0) return;
    if (const auto held = plain()) {
        std::memcpy(out, held->data(), m_size);
        return;
    }
    const u8* packed = m_packed.get();
    std::unique_ptr<u8[]> loaded;
    bool whole = true;
    if (packed == nullptr) {
        loaded = std::make_unique_for_overwrite<u8[]>(m_packed_size);
        whole = packed_file().load(m_file_offset, loaded.get(), m_packed_size);
        packed = loaded.get();
    }
    if (whole && m_form == Form::Raw) {
        std::memcpy(out, packed, m_size);
        return;
    }
    std::unique_ptr<u8[]> around;
    u8* decoded = out;
    if (m_decoded_size != m_size) {
        around = std::make_unique_for_overwrite<u8[]>(m_decoded_size);
        decoded = around.get();
    }
    const usize read =
        whole ? compression_decode_buffer(
                    decoded, m_decoded_size, packed, m_packed_size, nullptr,
                    m_form == Form::Lz4 ? COMPRESSION_LZ4 : COMPRESSION_LZFSE)
              : 0;
    if (read != m_decoded_size) {
        std::fprintf(stderr, "[graphics] PackedBytes: %s returned %zu of %zu bytes\n",
                     whole ? "decode" : "the shader file", static_cast<size_t>(read),
                     static_cast<size_t>(m_decoded_size));
        std::abort();
    }
    if (around != nullptr) std::memcpy(out, decoded + m_offset, m_size);
}

std::string PackedBytes::str() const {
    std::string content(m_size, '\0');
    unpack(reinterpret_cast<u8*>(content.data()));
    return content;
}

std::vector<u8> PackedBytes::bytes() const {
    std::vector<u8> content(m_size);
    unpack(content.data());
    return content;
}

bool PackedBytes::holds(std::string_view content) const {
    if (content.size() != m_size) return false;
    if (const auto held = plain()) return *held == content;
    return str() == content;
}

namespace {

std::shared_ptr<const PackedBytes> held_copy(
    const std::vector<std::shared_ptr<const PackedBytes>>& candidates, std::string_view content) {
    for (const auto& candidate : candidates) {
        if (candidate->holds(content)) return candidate;
    }
    return nullptr;
}

/// The live copies by content hash. Entries of freed ones go when their hash
/// is next looked up, and all of them now and then.
struct PackedTable {
    std::mutex mutex;
    std::unordered_multimap<usize, std::weak_ptr<const PackedBytes>> entries;
    usize inserts{0};

    [[nodiscard]] std::vector<std::shared_ptr<const PackedBytes>> live(usize hash, usize size) {
        std::vector<std::shared_ptr<const PackedBytes>> found;
        auto [at, end] = entries.equal_range(hash);
        while (at != end) {
            if (auto held = at->second.lock()) {
                if (held->size() == size) found.push_back(std::move(held));
                ++at;
            } else {
                at = entries.erase(at);
            }
        }
        return found;
    }
};

PackedTable& packed_table() {
    // Never destroyed: pipelines may be released during process exit.
    static auto* const table = new PackedTable();
    return *table;
}

/// The live copy of @p content, or null. Unpacking to compare runs outside
/// the lock.
std::shared_ptr<const PackedBytes> find_copy(usize hash, std::string_view content) {
    PackedTable& table = packed_table();
    std::vector<std::shared_ptr<const PackedBytes>> candidates;
    {
        std::lock_guard lock(table.mutex);
        candidates = table.live(hash, content.size());
    }
    return held_copy(candidates, content);
}

/// Enters @p made, a copy of @p content, unless another thread added one
/// meanwhile; the copy the table has then.
std::shared_ptr<const PackedBytes> enter_copy(usize hash, std::string_view content,
                                              const std::shared_ptr<PackedBytes>& made) {
    PackedTable& table = packed_table();
    std::lock_guard lock(table.mutex);
    if (auto held = held_copy(table.live(hash, content.size()), content)) return held;
    table.entries.emplace(hash, made);
    if (++table.inserts % 4096u == 0) {
        std::erase_if(table.entries, [](const auto& entry) { return entry.second.expired(); });
    }
    return made;
}

/// A new copy, plain until the background worker packs it.
std::shared_ptr<const PackedBytes> enter_plain(usize hash, std::string content) {
    const auto plain = std::make_shared<const std::string>(std::move(content));
    const auto made = std::make_shared<PackedBytes>(plain);
    auto held = enter_copy(hash, *plain, made);
    if (held == made &&
        !run_in_background(BackgroundWork::Pack, made->size(),
                           [copy = std::weak_ptr<PackedBytes>(made)] {
                               if (const auto live = copy.lock()) live->pack(false);
                           })) {
        made->pack(true);
    }
    return held;
}

}  // namespace

std::shared_ptr<const PackedBytes> intern_packed(std::string_view content) {
    const usize hash = std::hash<std::string_view>{}(content);
    if (auto held = find_copy(hash, content)) return held;
    return enter_plain(hash, std::string(content));
}

std::shared_ptr<const PackedBytes> intern_packed(std::string&& content) {
    const usize hash = std::hash<std::string_view>{}(content);
    if (auto held = find_copy(hash, content)) return held;
    return enter_plain(hash, std::move(content));
}

std::shared_ptr<const PackedBytes> intern_packed(std::string_view content,
                                                 const StoredSlice& stored) {
    if (stored.decoded == 0) return intern_packed(content);
    const usize hash = std::hash<std::string_view>{}(content);
    if (auto held = find_copy(hash, content)) return held;
    return enter_copy(hash, content, std::make_shared<PackedBytes>(content.size(), stored));
}

}  // namespace vitreo::graphics
