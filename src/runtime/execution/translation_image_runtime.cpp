// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file translation_image_runtime.cpp
/// @brief When a process maps and builds shared translation images.
///
/// On a dispatcher miss in a clean PE image a loader checks for and maps
/// that image's translation image once. The dispatcher can keep executing
/// using private translations while the loader runs. A separate worker
/// checks whether the store needs a build or rebuild, then
/// compiles every block the translation store holds for the image in image
/// mode (JitCompiler::compile_for_image), lays them out, signs and writes the
/// file. One process per store builds a given image (flock on a build lock).
/// A large build keeps its finished blocks in a journal beside the image, so
/// one that is cut short is continued by the next process, not repeated.
/// On by default; VITREO_TRANSLATION_IMAGES=0 disables both.

#include "runtime/execution/translation_image_runtime.hpp"

#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"
#include "core/cpu/jit/translation_image.hpp"
#include "core/cpu/jit/translation_image_journal.hpp"
#include "core/cpu/jit/translation_store.hpp"
#include "core/memory/guest_memory.hpp"
#include "runtime/execution/block_decoder.hpp"
#include "runtime/execution/runtime_execution_switches.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <vector>

#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <pthread/qos.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace vitreo::cli {

namespace {

using cpu::jit::JitCompiler;
using cpu::jit::StoredEmission;
using cpu::jit::TranslationStore;

constexpr usize kMinBlocks = 256;
/// Images smaller than this compile in a fraction of a second: no journal.
constexpr usize kMinJournalBlocks = 8192;
/// Blocks a worker compiles between two journal frames (~50 ms).
constexpr usize kBatchBlocks = 2048;

/// Settle before rebuilds and retries. Default 2 s (switch
/// VITREO_TRANSLATION_IMAGE_BUILD_DELAY_SEC). A 20 s settle left Ubisoft's
/// first window entirely in the private MAP_JIT arena while the CEF image
/// itself compiled in 0.6 s once started.
[[nodiscard]] std::chrono::seconds build_delay() {
    const char* raw =
        switches::runtime_execution::translation_image_build_delay_sec.c_str();
    if (raw == nullptr || raw[0] == '\0') return std::chrono::seconds(2);
    char* end = nullptr;
    const unsigned long v = std::strtoul(raw, &end, 10);
    if (end == raw || (end != nullptr && *end != '\0') || v > 600) {
        return std::chrono::seconds(2);
    }
    return std::chrono::seconds(v);
}

struct Request {
    GuestMemory* memory;
    u64 base;
    u64 end;
    u64 id;
    bool is_64bit;
    u64 thunk_lo;
    u64 thunk_hi;
    const u8* inchain_map;
    std::string path;
    bool rebuild{false};  ///< replace an image the store has outgrown
    dev_t checked_device{0};
    ino_t checked_inode{0};
};

/// An image is rebuilt once the store holds this many more of its blocks.
[[nodiscard]] bool outgrown(usize image_blocks, usize store_blocks) {
    return store_blocks > image_blocks + image_blocks / 4 + 1000;
}

struct State {
    std::mutex mutex;
    std::mutex stop_mutex;
    std::condition_variable cv;
    std::set<std::tuple<u64, u64, bool>> tried;
    std::deque<Request> map_queue;
    std::deque<Request> queue;
    std::thread loader;
    std::thread builder;
    std::atomic<bool> stop{false};
    std::chrono::steady_clock::time_point first_request{};
};

State& state() {
    static auto* s = new State();
    return *s;
}

bool enabled() {
    // Default on;
    // VITREO_TRANSLATION_IMAGES=0 turns mapping and building off.
    static const bool on = switches::runtime_execution::translation_images.enabled();
    return on;
}

std::string image_path(const std::string& dir, u64 id, u64 base, bool is_64bit) {
    char name[96];
    const char* suffix = switches::core_jit::jit_image_inline_tso.read_now() ? "-ordered" : "";
    // Table version and layout name the file: binaries of another version
    // (sharing this store) and the two layouts never read or replace each
    // other's images.
    const char* layout = cpu::jit::JitCompiler::image_split_enabled() ? "" : "-whole";
    std::snprintf(name, sizeof name, "/ti-%016llx-%016llx-%d%s-t%u%s.tci",
                  static_cast<unsigned long long>(id), static_cast<unsigned long long>(base),
                  is_64bit ? 64 : 32, suffix, cpu::jit::timage::kTableVersion, layout);
    return dir + name;
}

void map_existing_image(const Request& r, const u8* key, bool just_built = false) {
    namespace timage = cpu::jit::timage;
    const auto* have = timage::image_for_identity(r.id, r.base, r.is_64bit);
    if (have != nullptr && !just_built &&
        have->header.count >= timage::image_block_count(r.path, key)) {
        return;
    }
    std::string error;
    const timage::LoadTarget target{r.memory->images(), r.base, r.end, r.id, r.is_64bit};
    const auto* img = timage::load_image(r.path, key, error, &target);
    if (img != nullptr) {
        std::fprintf(stderr, "[timage] mapped %s: %u blocks pid=%d\n", r.path.c_str(),
                     img->header.count, static_cast<int>(::getpid()));
    } else if (have == nullptr || just_built) {
        std::fprintf(stderr, "[timage] refused %s: %s pid=%d\n", r.path.c_str(),
                     error.c_str(), static_cast<int>(::getpid()));
    }
}

/// Retry on lock contention or when an early request has no usable index yet.
bool build_one(const Request& r, bool early) {
    const u8* key = TranslationStore::mac_key_for_images();
    if (key == nullptr) return true;
    struct stat st{};
    if (!r.rebuild && ::stat(r.path.c_str(), &st) == 0) {
        map_existing_image(r, key);
        return true;
    }
    const std::string lock_path = TranslationStore::directory() + "/ti-build.lock";
    const int lock = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock < 0) return true;
    struct Unlock {
        int fd;
        void release() {
            if (fd < 0) return;
            ::close(fd);
            fd = -1;
        }
        ~Unlock() { release(); }
    } unlock{lock};
    if (::flock(lock, LOCK_EX | LOCK_NB) != 0) return false;  // another process builds

    // A sibling may have published since the loader's first check or while
    // this worker waited for the build lock. Adopt its file before returning.
    const bool exists = ::stat(r.path.c_str(), &st) == 0;
    if (exists && !r.rebuild) {
        unlock.release();
        map_existing_image(r, key);
        return true;
    }
    std::vector<u64> addrs;
    const usize stored = TranslationStore::addresses_in(r.base, r.end, r.is_64bit, addrs);
    if (early && stored < kMinBlocks) return false;
    const usize available = exists ? cpu::jit::timage::image_block_count(r.path, key) : 0;
    if (stored < kMinBlocks || (available != 0 && !outgrown(available, stored))) {
        unlock.release();
        // The loader already validated the original file, even if it was
        // refused. A sibling publishes replacements by atomic rename.
        if (exists && (st.st_dev != r.checked_device || st.st_ino != r.checked_inode)) {
            map_existing_image(r, key);
        }
        return true;
    }
    const auto t0 = std::chrono::steady_clock::now();
    cpu::jit::timage::TableHeader header{};
    header.is_64bit = r.is_64bit ? 1 : 0;
    header.image_base = r.base;
    header.image_id = r.id;
    header.image_size = r.end - r.base;
    header.thunk_lo = r.thunk_lo;
    header.thunk_hi = r.thunk_hi;

    // Keep the sorted address order required by layout and linking. Workers
    // take batches of slots and own private emitters. Compact holes only
    // after join.
    constexpr usize max_workers = 4;
    const usize workers = addrs.size() >= 8192 &&
            !switches::runtime_execution::translation_image_serial.enabled()
        ? max_workers : 1;
    struct Counts {
        usize declined{};
        usize reasons[10]{};
    } counts[max_workers];
    std::vector<JitCompiler::ImageBlockInput> blocks(addrs.size());
    auto& stop = state().stop;
    {
        JitCompiler compiler(*r.memory);
        compiler.set_thunk_region(r.thunk_lo, r.thunk_hi);
        compiler.image_identity(r.is_64bit, header.cfg_hash, header.pin_layout,
                                header.ir_policy, header.flags);
    }
    const auto in_parallel = [&](auto& work) {
        if (workers == 1) {
            work(0);
            return;
        }
        dispatch_apply_f(workers, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), &work,
                         [](void* ctx, size_t i) {
                             (*static_cast<std::remove_reference_t<decltype(work)>*>(ctx))(i);
                         });
    };
    // The guest bytes of a block at @p addr while they are clean bytes of
    // this image, else nullptr.
    const auto image_bytes = [&](u64 addr, usize size) -> const u8* {
        GuestImageIdentity image{};
        if (!r.memory->images().lookup_clean(addr, size, image) || image.base != r.base ||
            image.id != r.id) {
            return nullptr;
        }
        return reinterpret_cast<const u8*>(r.memory->fetch_ptr(addr, size));
    };

    // Take over what an earlier build of this image finished.
    std::unique_ptr<cpu::jit::timage::ImageJournal> journal;
    if (addrs.size() >= kMinJournalBlocks) {
        journal = cpu::jit::timage::ImageJournal::open(r.path + ".journal", key, header);
    }
    std::vector<std::atomic<bool>> taken(addrs.size());
    std::atomic<usize> resumed{0};
    if (journal && journal->frames() != 0) {
        std::atomic<usize> next{0};
        auto restore = [&](usize) {
            for (usize f; (f = next.fetch_add(1)) < journal->frames();) {
                if (stop.load(std::memory_order_relaxed)) return;
                for (auto& block : journal->read(f)) {
                    const auto at = std::lower_bound(addrs.begin(), addrs.end(), block.addr);
                    if (at == addrs.end() || *at != block.addr) continue;
                    const u8* now = image_bytes(block.addr, block.guest_bytes.size());
                    if (now == nullptr ||
                        std::memcmp(now, block.guest_bytes.data(), block.guest_bytes.size()) != 0) {
                        continue;
                    }
                    const auto i = static_cast<usize>(at - addrs.begin());
                    if (taken[i].exchange(true)) continue;
                    blocks[i] = std::move(block);
                    resumed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        };
        in_parallel(restore);
    }

    std::atomic<usize> next_batch{0};
    auto compile = [&](usize index) {
        JitCompiler compiler(*r.memory);
        compiler.set_thunk_region(r.thunk_lo, r.thunk_hi);
        compiler.set_inchain_slot_map(r.inchain_map);
        auto& part = counts[index];
        std::vector<JitCompiler::ImageBlockInput> batch;
        std::vector<usize> slots;
        const auto finish_batch = [&] {
            if (journal) journal->append(batch);
            for (usize k = 0; k < batch.size(); ++k) blocks[slots[k]] = std::move(batch[k]);
            batch.clear();
            slots.clear();
        };
        for (;;) {
            const usize begin = next_batch.fetch_add(kBatchBlocks);
            if (begin >= addrs.size()) break;
            const usize end = std::min(begin + kBatchBlocks, addrs.size());
            for (usize i = begin; i < end && !stop.load(std::memory_order_relaxed); ++i) {
                if (taken[i].load(std::memory_order_relaxed)) continue;
                const u64 addr = addrs[i];
                cpu::jit::BasicBlock block = decode_basic_block(*r.memory, addr, r.is_64bit);
                if (block.instruction_count == 0 || block.byte_length == 0) continue;
                if (image_bytes(addr, block.byte_length) == nullptr) continue;
                JitCompiler::ImageBlockInput in;
                in.addr = addr;
                if (!compiler.compile_for_image(block, in.emission)) {
                    ++part.declined;
                    ++part.reasons[std::min<u32>(compiler.m_image_decline, 9)];
                    continue;
                }
                const u8* bytes = image_bytes(addr, block.byte_length);
                if (bytes == nullptr) continue;
                in.guest_bytes.assign(bytes, bytes + block.byte_length);
                batch.push_back(std::move(in));
                slots.push_back(i);
            }
            if (batch.size() >= kBatchBlocks / 2 || stop.load(std::memory_order_relaxed)) {
                finish_batch();
            }
            if (stop.load(std::memory_order_relaxed)) return;
        }
        finish_batch();
    };
    in_parallel(compile);
    if (stop.load()) return true;
    std::erase_if(blocks, [](const auto& block) { return block.guest_bytes.empty(); });
    usize declined = 0;
    usize reasons[10]{};
    for (const auto& part : counts) {
        declined += part.declined;
        for (usize j = 0; j < std::size(reasons); ++j) reasons[j] += part.reasons[j];
    }
    std::vector<u8> code, tables;
    if (!JitCompiler::build_image_payload(blocks, header, code, tables)) {
        if (journal) journal->discard();
        return true;
    }
    std::string error;
    const bool ok = cpu::jit::timage::write_image(r.path, code, tables, key, error);
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::fprintf(stderr,
                 "[timage] %s %s: %zu blocks (%zu declined, %zu resumed), code %zu MB, "
                 "tables %zu MB, %.1f s\n",
                 ok ? "built" : "FAILED", r.path.c_str(), blocks.size(), declined, resumed.load(),
                 code.size() >> 20, tables.size() >> 20, secs);
    if (!ok) std::fprintf(stderr, "[timage]   %s\n", error.c_str());
    std::fprintf(stderr,
                 "[timage]   declined: delegate %zu unrelocatable %zu pinless %zu reloc %zu "
                 "lazy %zu tso2 %zu reach %zu nothing %zu sites %zu\n",
                 reasons[1], reasons[2], reasons[3], reasons[4], reasons[5], reasons[6],
                 reasons[7], reasons[8], reasons[9]);
    if (ok && journal) journal->discard();
    unlock.release();
    if (ok) map_existing_image(r, key, true);
    return true;
}

void builder_main() {
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    State& s = state();
    // The index can already cover previous launches. A short-lived process
    // can exit before the normal settle time, permanently missing its first
    // image. Try missing images once early, without delaying the loader.
    // Explicit delay overrides still apply to all builds.
    const bool eager = !switches::runtime_execution::translation_image_build_delay_sec.is_set();
    const auto ready = s.first_request + build_delay();
    std::deque<Request> deferred;
    for (;;) {
        Request r;
        bool early = false;
        {
            std::unique_lock lk(s.mutex);
            const auto pending = [&] { return s.stop || !s.queue.empty(); };
            if (deferred.empty()) s.cv.wait(lk, pending);
            else s.cv.wait_until(lk, ready, pending);
            if (s.stop) return;
            if (!eager && s.cv.wait_until(lk, ready, [&] { return s.stop.load(); })) return;
            early = std::chrono::steady_clock::now() < ready;
            auto& queue = !early && !deferred.empty() ? deferred : s.queue;
            r = std::move(queue.front());
            queue.pop_front();
        }
        if (early) {
            if (r.rebuild || !build_one(r, true)) deferred.push_back(std::move(r));
        } else if (!build_one(r, false)) {
            // A sibling is building. Recheck for its published image without
            // a fixed multi-second delay, and keep the worker asleep between checks.
            std::unique_lock lk(s.mutex);
            if (s.cv.wait_for(lk, std::chrono::milliseconds(250), [&] { return s.stop.load(); })) return;
            s.queue.push_back(std::move(r));
        }
    }
}

void loader_main() {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    State& s = state();
    for (;;) {
        Request r;
        {
            std::unique_lock lk(s.mutex);
            s.cv.wait(lk, [&] { return s.stop || !s.map_queue.empty(); });
            if (s.stop) return;
            r = std::move(s.map_queue.front());
            s.map_queue.pop_front();
        }
        const u8* key = TranslationStore::mac_key_for_images();
        if (key == nullptr) continue;
        struct stat st{};
        r.rebuild = ::stat(r.path.c_str(), &st) == 0;
        if (r.rebuild) {
            r.checked_device = st.st_dev;
            r.checked_inode = st.st_ino;
            map_existing_image(r, key);
        }
        {
            std::lock_guard lk(s.mutex);
            if (s.stop) return;
            if (!s.builder.joinable()) {
                s.first_request = std::chrono::steady_clock::now();
                s.builder = std::thread(builder_main);
            }
            // The builder already scans the index to decide whether an
            // existing image has been outgrown. Keep that work off dispatch.
            s.queue.push_back(std::move(r));
        }
        s.cv.notify_all();
    }
}

}  // namespace

void stop_translation_image_workers() {
    State& s = state();
    std::lock_guard stop_lock(s.stop_mutex);
    {
        std::lock_guard lk(s.mutex);
        s.stop = true;
    }
    s.cv.notify_all();
    if (s.loader.joinable()) s.loader.join();
    if (s.builder.joinable()) s.builder.join();
    {
        std::lock_guard lk(s.mutex);
        s.map_queue.clear();
        s.queue.clear();
        s.tried.clear();
        s.stop = false;
    }
}

void translation_image_on_miss(GuestMemory& memory, winapi::ThunkRegistry& thunks, u64 rip,
                               bool is_64bit) {
    if (!enabled()) return;
    GuestImageIdentity image{};
    if (!memory.images().lookup_clean(rip, 1, image)) return;
    const auto identity = std::tuple{image.id, image.base, is_64bit};
    State& s = state();

    // Already handled this PE image in this process. Avoid looking up the
    // store directory, formatting the path, or accessing the file.
    // Builder map-after-build / first-sighting below still pick up new files.
    {
        std::lock_guard lk(s.mutex);
        if (s.tried.count(identity) != 0) return;
    }

    const std::string dir = TranslationStore::directory();
    if (dir.empty() || TranslationStore::mac_key_for_images() == nullptr) return;

    std::lock_guard lk(s.mutex);
    if (s.stop || !s.tried.insert(identity).second) return;
    if (!s.loader.joinable()) {
        static const int registered = std::atexit(stop_translation_image_workers);
        (void)registered;
        s.loader = std::thread(loader_main);
    }
    s.map_queue.push_back(Request{&memory, image.base, image.end, image.id, is_64bit,
                                  thunks.thunk_base(), thunks.thunk_region_end(),
                                  thunks.in_chain_slot_map(),
                                  image_path(dir, image.id, image.base, is_64bit)});
    s.cv.notify_all();
}

}  // namespace vitreo::cli
