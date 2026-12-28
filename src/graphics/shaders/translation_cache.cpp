// SPDX-License-Identifier: LGPL-2.1-only

/// @file translation_cache.cpp
/// @brief TranslationCache (translation_cache.hpp).

#include "graphics/common/background_work.hpp"
#include "graphics/common/graphics_core_switches.hpp"
#include "translation_cache.hpp"
#include "vitreo_translator_hash.hpp"  // generated: VITREO_TRANSLATOR_HASH

#include <CommonCrypto/CommonDigest.h>
#include <compression.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <thread>

namespace vitreo::graphics {

namespace {

constexpr char kMagic[8] = {'V', 'T', 'R', 'C', 'A', 'C', 'H', '1'};

/// File: magic, u32 header version, u32 stored payload bytes, the 32-byte
/// key, the stored payload's 32-byte SHA-256; version 2 then a u32 of the
/// payload's bytes once decoded (equal to the stored bytes: stored as is,
/// else LZ4). Then the stored payload. Version 1 files (no size word, never
/// compressed) still read.
constexpr usize kHeaderBytes = 8 + 4 + 4 + 32 + 32;
constexpr usize kHeaderBytesV2 = kHeaderBytes + 4;
constexpr u32 kVersion = 2;

constexpr char kLibraryFolder[] = "metal-libraries";

std::array<u8, 32> sha256(const void* data, usize size) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    const auto* p = static_cast<const u8*>(data);
    usize off = 0;
    while (off < size) {
        const usize n = std::min<usize>(size - off, usize{1} << 30);
        CC_SHA256_Update(&ctx, p + off, static_cast<CC_LONG>(n));
        off += n;
    }
    std::array<u8, 32> digest{};
    CC_SHA256_Final(digest.data(), &ctx);
    return digest;
}

std::string hex(const u8* p, usize n) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (usize i = 0; i < n; ++i) {
        out += kDigits[p[i] >> 4];
        out += kDigits[p[i] & 15];
    }
    return out;
}

bool write_all(int fd, const u8* data, usize size) {
    while (size != 0) {
        const ssize_t n = ::write(fd, data, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        size -= static_cast<usize>(n);
    }
    return true;
}

}  // namespace

TranslationKey::TranslationKey(TranslationKind kind) {
    static constexpr char kTag[] = "vitreo-translation-cache\x01";
    m_material.insert(m_material.end(), kTag, kTag + sizeof kTag - 1);
    const char* translator = kind == TranslationKind::MslToLibrary
                                 ? TranslationCache::system_build()
                                 : TranslationCache::translator_hash();
    bytes(translator, std::strlen(translator));
    u32_value(static_cast<u32>(kind));
}

TranslationKey& TranslationKey::bytes(const void* data, usize size) {
    const u64 n = size;
    const auto* len = reinterpret_cast<const u8*>(&n);
    m_material.insert(m_material.end(), len, len + 8);
    const auto* p = static_cast<const u8*>(data);
    m_material.insert(m_material.end(), p, p + size);
    return *this;
}

std::array<u8, 32> TranslationKey::finish() const {
    return sha256(m_material.data(), m_material.size());
}

const char* TranslationCache::translator_hash() { return VITREO_TRANSLATOR_HASH; }

const char* TranslationCache::system_build() {
    static const std::string build = [] {
        char text[64] = {};
        usize size = sizeof text - 1;
        if (::sysctlbyname("kern.osversion", text, &size, nullptr, 0) != 0) return std::string("unknown");
        return std::string(text);
    }();
    return build.c_str();
}

std::string persistent_cache_directory(const char* folder) {
    if (const char* forced = switches::graphics_core::shader_cache_dir.read_now();
        forced != nullptr && forced[0] != '\0') {
        if (std::strcmp(forced, "off") == 0) return {};
        return std::string(forced) + "/" + folder;
    }
    if (const char* scope = std::getenv("VITREO_IPC_SCOPE"); scope != nullptr && scope[0] != '\0') {
        return std::string(scope) + "/cache/" + folder;
    }
    return {};
}

TranslationCache& TranslationCache::instance() {
    static TranslationCache* cache = [] {
        // The translations are $VITREO_SHADER_CACHE_DIR's own entries.
        std::string root = persistent_cache_directory("shader-translations");
        if (const char* forced = switches::graphics_core::shader_cache_dir.read_now();
            !root.empty() && forced != nullptr && forced[0] != '\0') {
            root = forced;
        }
        return new TranslationCache(root, translator_hash(), kMaxBytes);
    }();
    return *cache;
}

TranslationCache& TranslationCache::metal_libraries() {
    static TranslationCache* cache = new TranslationCache(
        persistent_cache_directory(kLibraryFolder), system_build(), kMaxLibraryBytes);
    return *cache;
}

TranslationCache::TranslationCache(const std::string& root, const char* maker, u64 max_bytes)
    : m_maker(maker), m_max_bytes(max_bytes) {
    open(root);
}

void TranslationCache::open(const std::string& root) {
    std::lock_guard lock(m_mutex);
    m_root = root;
    m_dir.clear();
    if (root.empty()) return;
    std::error_code ec;
    const std::string dir = root + "/" + m_maker;
    std::filesystem::create_directories(dir, ec);
    if (ec) return;
    m_dir = dir;
    // Bound the cache once per process, off the creating threads.
    std::thread([this] { prune(); }).detach();
}

void TranslationCache::reset_for_test(const std::string& root) {
    flush();
    open(root);
}

void TranslationCache::flush() { finish_background_work(); }

std::string TranslationCache::directory() const {
    std::lock_guard lock(m_mutex);
    return m_dir;
}

std::string TranslationCache::path_of(const std::array<u8, 32>& key) const {
    const std::string name = hex(key.data(), key.size());
    return m_dir + "/" + name.substr(0, 2) + "/" + name + ".bin";
}

bool TranslationCache::lookup(const std::array<u8, 32>& key, std::vector<u8>& payload,
                              StoredSlice* stored) {
    if (stored != nullptr) *stored = {};
    std::string path;
    Entry waiting;
    {
        std::lock_guard lock(m_mutex);
        if (m_dir.empty()) return false;
        if (const auto it = m_waiting.find(key); it != m_waiting.end()) waiting = it->second;
        path = path_of(key);
    }
    if (waiting != nullptr) {
        payload = *waiting;
        return true;
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st {};
    std::vector<u8> file;
    bool read_ok = ::fstat(fd, &st) == 0 && st.st_size >= static_cast<off_t>(kHeaderBytes) &&
                   st.st_size < (off_t{1} << 31);
    if (read_ok) {
        file.resize(static_cast<usize>(st.st_size));
        usize at = 0;
        while (at < file.size()) {
            const ssize_t n = ::read(fd, file.data() + at, file.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            at += static_cast<usize>(n);
        }
        read_ok = at == file.size();
    }
    ::close(fd);
    u32 version = 0;
    u32 size = 0;
    u32 decoded = 0;
    if (read_ok) {
        std::memcpy(&version, file.data() + 8, 4);
        std::memcpy(&size, file.data() + 12, 4);
    }
    const usize header = version == kVersion ? kHeaderBytesV2 : kHeaderBytes;
    if (read_ok && version == kVersion && file.size() >= kHeaderBytesV2) {
        std::memcpy(&decoded, file.data() + kHeaderBytes, 4);
    }
    const bool valid =
        read_ok && std::memcmp(file.data(), kMagic, 8) == 0 &&
        (version == 1 || version == kVersion) && file.size() >= header &&
        size == file.size() - header && std::memcmp(file.data() + 16, key.data(), 32) == 0 &&
        sha256(file.data() + header, size) ==
            [&] {
                std::array<u8, 32> d{};
                std::memcpy(d.data(), file.data() + 48, 32);
                return d;
            }();
    bool decoded_ok = valid;
    if (valid && version == kVersion && decoded != size) {
        payload.resize(decoded);
        decoded_ok = decoded != 0 &&
                     compression_decode_buffer(payload.data(), payload.size(),
                                               file.data() + header, size, nullptr,
                                               COMPRESSION_LZ4) == decoded;
    } else if (valid) {
        payload.assign(file.begin() + static_cast<std::ptrdiff_t>(header), file.end());
    }
    if (!decoded_ok) {
        // Torn, truncated or foreign: drop it, the caller translates again
        // and stores a whole one.
        (void)::unlink(path.c_str());
        payload.clear();
        return false;
    }
    if (stored != nullptr && version == kVersion && decoded != size) {
        file.erase(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(header));
        stored->lz4 = std::move(file);
        stored->decoded = decoded;
    }
    // Pruning removes the least recently used files first: a hit marks the
    // entry used (at most once every ten minutes), so a game's working set
    // outlives entries it no longer reads. Marking it only once a day made
    // same-day launches evict, oldest first, exactly the entries the next
    // launch reads first, whenever the working set passed the bound.
    if (std::time(nullptr) - st.st_mtimespec.tv_sec > 10 * 60) {
        (void)::utimes(path.c_str(), nullptr);
    }
    return true;
}

void TranslationCache::store(const std::array<u8, 32>& key, std::vector<u8> payload) {
    const Entry entry = std::make_shared<const std::vector<u8>>(std::move(payload));
    std::string path;
    {
        std::lock_guard lock(m_mutex);
        if (m_dir.empty()) return;
        path = path_of(key);
        // Another thread translated the same shader: its entry is the same.
        if (!m_waiting.emplace(key, entry).second) return;
    }
    auto write = [this, path = std::move(path), key, entry] {
        write_waiting(path, key, entry);
    };
    if (!run_in_background(BackgroundWork::Store, entry->size(), write)) write();
}

void TranslationCache::write_waiting(const std::string& path, const std::array<u8, 32>& key,
                                     const Entry& entry) {
    const auto still_waits = [&](bool take) {
        std::lock_guard lock(m_mutex);
        const auto it = m_waiting.find(key);
        if (it == m_waiting.end() || it->second != entry) return false;
        if (take) m_waiting.erase(it);
        return true;
    };
    if (!still_waits(false)) return;
    write_entry(path, key, *entry);
    // remove() came while the file was being written.
    if (!still_waits(true)) (void)::unlink(path.c_str());
}

void TranslationCache::write_entry(const std::string& path, const std::array<u8, 32>& key,
                                   const std::vector<u8>& payload) {
    const std::string dir = path.substr(0, path.rfind('/'));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return;
    // LZ4 (MSL text shrinks severalfold); as is when that does not help.
    std::vector<u8> stored(payload.size());
    usize stored_size = payload.empty()
                            ? 0
                            : compression_encode_buffer(stored.data(), stored.size(),
                                                        payload.data(), payload.size(),
                                                        nullptr, COMPRESSION_LZ4);
    if (stored_size == 0 || stored_size >= payload.size()) {
        stored = payload;
        stored_size = payload.size();
    }
    stored.resize(stored_size);
    std::vector<u8> file(kHeaderBytesV2);
    std::memcpy(file.data(), kMagic, 8);
    const u32 version = kVersion;
    const u32 size = static_cast<u32>(stored.size());
    const u32 decoded = static_cast<u32>(payload.size());
    std::memcpy(file.data() + 8, &version, 4);
    std::memcpy(file.data() + 12, &size, 4);
    std::memcpy(file.data() + 16, key.data(), 32);
    const std::array<u8, 32> digest = sha256(stored.data(), stored.size());
    std::memcpy(file.data() + 48, digest.data(), 32);
    std::memcpy(file.data() + kHeaderBytes, &decoded, 4);
    file.insert(file.end(), stored.begin(), stored.end());
    // A temporary in the same directory, then rename(2): atomic, so a
    // concurrent reader sees the old entry, the new one or none. No fsync:
    // a power loss can leave a torn file, which lookup's checksum refuses.
    std::string tmp = dir + "/.tmp-XXXXXX";
    const int fd = ::mkstemp(tmp.data());
    if (fd < 0) return;
    const bool ok = write_all(fd, file.data(), file.size());
    ::close(fd);
    if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
        (void)::unlink(tmp.c_str());
        return;
    }
    if (m_stores.fetch_add(1, std::memory_order_relaxed) % kPruneEvery == kPruneEvery - 1) {
        std::thread([this] { prune(); }).detach();
    }
}

void TranslationCache::remove(const std::array<u8, 32>& key) {
    std::string path;
    {
        std::lock_guard lock(m_mutex);
        if (m_dir.empty()) return;
        m_waiting.erase(key);
        path = path_of(key);
    }
    (void)::unlink(path.c_str());
}

void TranslationCache::prune() {
    namespace fs = std::filesystem;
    std::string root;
    {
        std::lock_guard lock(m_mutex);
        root = m_root;
    }
    if (root.empty()) return;
    struct Entry {
        fs::file_time_type time;
        u64 size;
        fs::path path;
    };
    std::vector<Entry> entries;
    u64 total = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        // Entries are below a directory named by what made them; another
        // cache beside those ($VITREO_SHADER_CACHE_DIR) has its own bound.
        if (it.depth() == 0 && it->path().filename().string().find('-') != std::string::npos) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        const u64 size = it->file_size(ec);
        if (ec) continue;
        const auto time = it->last_write_time(ec);
        if (ec) continue;
        // A temporary older than a minute was left by a process that died
        // mid-write.
        if (it->path().filename().string().starts_with(".tmp-")) {
            if (fs::file_time_type::clock::now() - time > std::chrono::minutes(1)) {
                fs::remove(it->path(), ec);
            }
            continue;
        }
        total += size;
        entries.push_back({time, size, it->path()});
    }
    if (total <= m_max_bytes) return;
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.time < b.time; });
    for (const Entry& e : entries) {
        if (total <= m_max_bytes / 4 * 3) break;
        fs::remove(e.path, ec);
        if (!ec) total -= e.size;
    }
}

}  // namespace vitreo::graphics
