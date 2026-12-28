// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_drawn_pipelines.cpp
/// @brief DrawnPipelineList (d3d12_drawn_pipelines.hpp).

#include "winapi/graphics/d3d12/d3d12_drawn_pipelines.hpp"

#include "graphics/shaders/translation_cache.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>

namespace vitreo::winapi::inline d3d12 {

namespace {

constexpr char kMagic[16] = {'V', 'T', 'R', 'D', 'R', 'A', 'W', 'N', 'P', 'S', 'O', '1'};
constexpr i64 kFlushDelayNs = 5'000'000'000;

struct Record {
    u64 digest;
    u64 check;
};

/// A record cut short, zeroed or overwritten does not match.
[[nodiscard]] constexpr u64 check_of(u64 digest) noexcept {
    return (digest ^ 0x9E3779B97F4A7C15ull) * 0xD6E8FEB86659FD93ull;
}

[[nodiscard]] std::vector<Record> records_of(const std::vector<u64>& digests) {
    std::vector<Record> out;
    out.reserve(digests.size());
    for (u64 digest : digests) out.push_back({digest, check_of(digest)});
    return out;
}

[[nodiscard]] bool write_all(int fd, const void* data, usize size) {
    const auto* at = static_cast<const char*>(data);
    while (size != 0) {
        const ssize_t wrote = ::write(fd, at, size);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) return false;
        at += wrote;
        size -= static_cast<usize>(wrote);
    }
    return true;
}

/// One file per program: named by the guest's app bundle, as Metal names its
/// own cache, or by the executable outside of one.
[[nodiscard]] std::string program_file() {
    const std::string dir = ::vitreo::graphics::persistent_cache_directory("drawn-pipelines");
    if (dir.empty()) return {};
    char name[256] = {};
    CFBundleRef bundle = CFBundleGetMainBundle();
    CFStringRef id = bundle != nullptr ? CFBundleGetIdentifier(bundle) : nullptr;
    if (id == nullptr || !CFStringGetCString(id, name, sizeof(name), kCFStringEncodingUTF8)) {
        ::strlcpy(name, ::getprogname(), sizeof(name));
    }
    for (char& c : name) {
        if (c == '/') c = '_';
    }
    return dir + "/" + name + ".bin";
}

}  // namespace

DrawnPipelineList& DrawnPipelineList::instance() {
    static DrawnPipelineList* list = [] {
        auto* made = new DrawnPipelineList(program_file());
        made->m_writes_itself = true;
        if (made->size() != 0) {
            std::fprintf(stderr, "[d3d12] %zu pipelines used by earlier runs are compiled first\n",
                         made->size());
        }
        return made;
    }();
    return *list;
}

DrawnPipelineList::DrawnPipelineList(std::string path) : m_path(std::move(path)) {
    if (m_path.empty()) return;
    m_rewrite = true;
    const int fd = ::open(m_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    struct stat info{};
    char magic[sizeof(kMagic)];
    if (::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
        ::read(fd, magic, sizeof(magic)) == static_cast<ssize_t>(sizeof(magic)) &&
        std::memcmp(magic, kMagic, sizeof(kMagic)) == 0) {
        const usize bytes = static_cast<usize>(info.st_size) - sizeof(magic);
        // Runs of one program at once may have made it longer than one does.
        const usize count = std::min(bytes / sizeof(Record), MAX_ENTRIES * 4);
        std::vector<Record> records(count);
        usize got = 0;
        while (got < count * sizeof(Record)) {
            const ssize_t n = ::read(fd, reinterpret_cast<char*>(records.data()) + got,
                                     count * sizeof(Record) - got);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            got += static_cast<usize>(n);
        }
        records.resize(got / sizeof(Record));
        usize bad = 0;
        for (const Record& record : records) {
            if (record.check != check_of(record.digest)) {
                ++bad;
            } else if (m_known.insert(record.digest).second) {
                m_order.push_back(record.digest);
            }
        }
        m_rewrite = bad != 0 || bytes % sizeof(Record) != 0 || m_order.size() > MAX_ENTRIES;
    }
    ::close(fd);
}

void DrawnPipelineList::note(u64 digest) {
    if (m_path.empty()) return;
    std::lock_guard lock(m_mutex);
    if (!m_used.insert(digest).second || m_known.contains(digest)) return;
    m_pending.push_back(digest);
    if (!m_writes_itself || m_flush_scheduled) return;
    m_flush_scheduled = true;
    ::dispatch_after_f(::dispatch_time(DISPATCH_TIME_NOW, kFlushDelayNs),
                       ::dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), this,
                       [](void* self) { static_cast<DrawnPipelineList*>(self)->flush(); });
}

void DrawnPipelineList::flush() {
    std::lock_guard lock(m_mutex);
    m_flush_scheduled = false;
    if (m_pending.empty()) return;
    m_added.insert(m_added.end(), m_pending.begin(), m_pending.end());
    const std::vector<Record> records = records_of(m_pending);
    m_pending.clear();
    if (m_rewrite || m_order.size() + m_added.size() > MAX_ENTRIES) {
        rewrite();
        return;
    }
    // One write of whole records at the end: another run of the program may
    // add its own between two of them.
    const int fd = ::open(m_path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd < 0) {
        rewrite();  // deleted meanwhile
        return;
    }
    if (!write_all(fd, records.data(), records.size() * sizeof(Record))) m_rewrite = true;
    ::close(fd);
}

void DrawnPipelineList::rewrite() {
    // The entries this run used are the newest, then the file's own order.
    // Three quarters of the bound, so that the next batches are appended.
    std::vector<u64> kept;
    for (u64 digest : m_order) {
        if (!m_used.contains(digest)) kept.push_back(digest);
    }
    for (u64 digest : m_order) {
        if (m_used.contains(digest)) kept.push_back(digest);
    }
    kept.insert(kept.end(), m_added.begin(), m_added.end());
    if (kept.size() > MAX_ENTRIES) {
        kept.erase(kept.begin(), kept.end() - static_cast<std::ptrdiff_t>(MAX_ENTRIES / 4 * 3));
    }
    const std::string dir = m_path.substr(0, m_path.rfind('/'));
    std::error_code ignored;
    std::filesystem::create_directories(dir, ignored);
    std::string temporary = m_path + ".tmp-XXXXXX";
    const int fd = ::mkstemp(temporary.data());
    if (fd < 0) return;
    const std::vector<Record> records = records_of(kept);
    const bool written = write_all(fd, kMagic, sizeof(kMagic)) &&
                         write_all(fd, records.data(), records.size() * sizeof(Record));
    ::close(fd);
    if (!written || ::rename(temporary.c_str(), m_path.c_str()) != 0) {
        (void)::unlink(temporary.c_str());
        m_rewrite = true;
        return;
    }
    m_rewrite = false;
    m_order = std::move(kept);
    m_added.clear();
}

}  // namespace vitreo::winapi::inline d3d12
