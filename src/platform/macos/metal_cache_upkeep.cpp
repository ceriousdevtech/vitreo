// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_cache_upkeep.cpp
/// @brief metal_cache_upkeep.hpp

#include "platform/macos/metal_cache_upkeep.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace vitreo::platform {

namespace fs = std::filesystem;

namespace {

/// The identifier of the guest's own app bundle this process runs in, or "".
std::string guest_bundle_id() {
    char id[256] = {};
    CFBundleRef bundle = CFBundleGetMainBundle();
    CFStringRef name = bundle != nullptr ? CFBundleGetIdentifier(bundle) : nullptr;
    if (name == nullptr || !CFStringGetCString(name, id, sizeof(id), kCFStringEncodingUTF8) ||
        std::strncmp(id, "dev.vitreo.guest.", 17) != 0 || std::strchr(id, '/') != nullptr) {
        return {};
    }
    return id;
}

/// Where Metal keeps what it compiled for the app @p id; "" without one.
std::string metal_cache_directory(const std::string& id) {
    char root[PATH_MAX] = {};
    if (id.empty()) return {};
    const usize length = ::confstr(_CS_DARWIN_USER_CACHE_DIR, root, sizeof(root));
    if (length == 0 || length > sizeof(root)) return {};
    return std::string(root) + "/" + id + "/com.apple.metal";
}

std::string read_mark(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

}  // namespace

u64 drop_full_metal_cache(const std::string& directory, bool libraries_kept, u64 full_bytes,
                          const MetalCacheMark& mark) {
    const bool marked = !mark.path.empty();
    const bool same_translator = !marked || read_mark(mark.path) == mark.translator;
    u64 freed = 0;
    bool functions_left = false;
    std::error_code ec;
    for (auto it = fs::directory_iterator(directory, ec); !ec && it != fs::directory_iterator();
         it.increment(ec)) {
        for (const char* const name : {"functions", "libraries"}) {
            const bool functions = std::strcmp(name, "functions") == 0;
            if (!functions && !libraries_kept) continue;
            const fs::path data = it->path() / (std::string(name) + ".data");
            std::error_code missing;
            const u64 size = fs::file_size(data, missing);
            if (missing) continue;
            const u64 most = functions && !same_translator ? metal_cache_spare_bytes(full_bytes)
                                                           : full_bytes;
            std::error_code failed;
            if (size >= most) {
                // The index first: without it the data is not read. A process
                // that has the two open keeps its own.
                fs::remove(it->path() / (std::string(name) + ".list"), failed);
                if (!failed && fs::remove(data, failed)) {
                    freed += size;
                    continue;
                }
            }
            functions_left = functions_left || functions;
        }
    }
    // Whatever is compiled into it from now on is this version's.
    if (marked && !same_translator && !functions_left) {
        fs::create_directories(fs::path(mark.path).parent_path(), ec);
        std::ofstream(mark.path, std::ios::binary | std::ios::trunc) << mark.translator;
    }
    return freed;
}

void drop_full_metal_cache(const std::string& translator) {
    const std::string id = guest_bundle_id();
    const std::string directory = metal_cache_directory(id);
    if (directory.empty()) return;
    bool kept = false;
    MetalCacheMark mark;
    if (const char* scope = std::getenv("VITREO_IPC_SCOPE"); scope != nullptr && *scope != '\0') {
        const std::string cache = std::string(scope) + "/cache/";
        std::error_code ec;
        kept = fs::is_directory(cache + "metal-libraries", ec);
        mark = {cache + "metal-functions/" + id, translator};
    }
    const u64 freed = drop_full_metal_cache(directory, kept, kMetalCacheFullBytes, mark);
    if (freed != 0) {
        std::fprintf(stderr,
                     "[vitreo] Metal's compiler cache of this program had no room left and is "
                     "started over (%llu MB)\n",
                     static_cast<unsigned long long>(freed >> 20));
    }
}

bool metal_cache_has_spare_room(const std::string& directory, u64 full_bytes) {
    // One directory per GPU and version of its compiler: the one in use is
    // the one written last.
    fs::file_time_type newest = fs::file_time_type::min();
    u64 bytes = 0;
    std::error_code ec;
    for (auto it = fs::directory_iterator(directory, ec); !ec && it != fs::directory_iterator();
         it.increment(ec)) {
        const fs::path data = it->path() / "functions.data";
        std::error_code missing;
        const fs::file_time_type written = fs::last_write_time(data, missing);
        if (missing || written < newest) continue;
        const u64 size = fs::file_size(data, missing);
        if (missing) continue;
        newest = written;
        bytes = size;
    }
    return bytes < metal_cache_spare_bytes(full_bytes);
}

bool metal_cache_has_spare_room() {
    using Clock = std::chrono::steady_clock;
    static const std::string directory = metal_cache_directory(guest_bundle_id());
    static std::atomic<bool> room{true};
    static std::atomic<Clock::rep> next_look{0};
    if (directory.empty()) return true;
    const Clock::rep now = Clock::now().time_since_epoch().count();
    Clock::rep due = next_look.load(std::memory_order_relaxed);
    const Clock::rep next = now + Clock::duration(std::chrono::seconds(2)).count();
    // One thread looks, the others go by the last answer.
    if (now >= due && next_look.compare_exchange_strong(due, next, std::memory_order_relaxed)) {
        room.store(metal_cache_has_spare_room(directory), std::memory_order_relaxed);
    }
    return room.load(std::memory_order_relaxed);
}

}  // namespace vitreo::platform
