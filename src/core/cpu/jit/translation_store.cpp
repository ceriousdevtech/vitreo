// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file translation_store.cpp
/// @brief Persistent translation store: record format, MAC, fingerprint,
///        directory lifecycle, index and writer. See translation_store.hpp.

#include "translation_store.hpp"
#include "platform/host_bulk_mapping.hpp"
#include "translation_store_index.hpp"

#include "core/cpu/jit/core_jit_switches.hpp"
#include "vitreo_jit_source_identity.hpp"
#include <vitreo/switch.hpp>

#include <vitreo/hash.hpp>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <limits>
#include <vector>

#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#include "core/base/status_log.hpp"

extern char** environ;

namespace vitreo::cpu::jit {

namespace {

// ---------------------------------------------------------------------------
// Hashing
// ---------------------------------------------------------------------------

inline u64 load64(const u8* p) noexcept {
    u64 v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

inline u64 rotl64(u64 x, int b) noexcept { return (x << b) | (x >> (64 - b)); }

/// A word-at-a-time mixing hash for the index tag and the header check:
/// hints whose collisions the full key compare and the MAC resolve, so they
/// need spread, not strength. Byte-wise FNV over the 80-byte key and the
/// 112-byte header cost ~0.1 us each, and an adoption ran five of them
/// (format 9 replaced them; earlier segments are foreign by version).
u64 mix_words(const u8* p, usize n) noexcept {
    u64 a = 0x9E3779B97F4A7C15ull ^ n;
    u64 b = 0xC2B2AE3D27D4EB4Full;
    usize i = 0;
    for (; i + 16 <= n; i += 16) {
        a = (a ^ load64(p + i)) * 0xFF51AFD7ED558CCDull;
        b = (b ^ load64(p + i + 8)) * 0xC4CEB9FE1A85EC53ull;
        a ^= a >> 29;
        b ^= b >> 31;
    }
    for (; i < n; ++i) a = (a ^ p[i]) * 0x100000001B3ull;
    u64 h = a ^ rotl64(b, 23);
    h = (h ^ (h >> 33)) * 0xFF51AFD7ED558CCDull;
    return h ^ (h >> 33);
}

// SipHash-2-4, 64-bit output: Aumasson & Bernstein, "SipHash: a fast
// short-input PRF" (INDOCRYPT 2012), section 2.
u64 siphash24_impl(const u8 key[16], const u8* in, usize len) noexcept {
    const u64 k0 = load64(key);
    const u64 k1 = load64(key + 8);
    u64 v0 = 0x736f6d6570736575ull ^ k0;
    u64 v1 = 0x646f72616e646f6dull ^ k1;
    u64 v2 = 0x6c7967656e657261ull ^ k0;
    u64 v3 = 0x7465646279746573ull ^ k1;
    const auto round = [&] {
        v0 += v1; v1 = rotl64(v1, 13); v1 ^= v0; v0 = rotl64(v0, 32);
        v2 += v3; v3 = rotl64(v3, 16); v3 ^= v2;
        v0 += v3; v3 = rotl64(v3, 21); v3 ^= v0;
        v2 += v1; v1 = rotl64(v1, 17); v1 ^= v2; v2 = rotl64(v2, 32);
    };
    const usize end = len - (len % 8);
    for (usize i = 0; i < end; i += 8) {
        const u64 m = load64(in + i);
        v3 ^= m;
        round();
        round();
        v0 ^= m;
    }
    u64 b = static_cast<u64>(len) << 56;
    for (usize i = 0; i < (len & 7); ++i) {
        b |= static_cast<u64>(in[end + i]) << (8 * i);
    }
    v3 ^= b;
    round();
    round();
    v0 ^= b;
    v2 ^= 0xff;
    round();
    round();
    round();
    round();
    return v0 ^ v1 ^ v2 ^ v3;
}

// ---------------------------------------------------------------------------
// Environment snapshot: every VITREO_* variable except those that differ per
// process or per launch and do not reach the emitter.
// ---------------------------------------------------------------------------

bool env_excluded(std::string_view name) noexcept {
    static constexpr std::string_view kExact[] = {
        "VITREO_LOG_DIR",
        "VITREO_IPC_SCOPE",
        "VITREO_SCOPED_ENV",
        "VITREO_SCOPED_ENV_REEXEC",
        "VITREO_PROCESS_MITIGATION_POLICY",
        // Process identity and the security token a parent hands its child:
        // unique per process (pid, grant) or per sandbox role, read only by
        // the winapi/ipc layers. Keying on them gave every process of a
        // multi-process guest its own store, so none was ever warm.
        "VITREO_GUEST_PROCESS_ID",
        "VITREO_FOREGROUND_GRANT",
        "VITREO_CHILD_PROCESS_RESTRICTED",
        // Whether this process maps / builds shared translation images
        // (translation_image_runtime.cpp). Images live in this directory and
        // are emitted by compile_for_image, never through the store's
        // records, so the switch does not reach any stored emission.
        "VITREO_TRANSLATION_IMAGES",
        // These change runtime reporting only, never emitted code. In
        // particular, a new trace filename must not create a cold store.
        "VITREO_INPUT_LATENCY",
        "VITREO_INPUT_LATENCY_ALL",
        "VITREO_INPUT_LATENCY_TRACE",
        "VITREO_WAKE_LATENCY",
        // Alternates changes outside the emitter while a program runs. A
        // measurement with it needs the same warm store as a run without.
        "VITREO_AB_CYCLE_S",
        "VITREO_AB_CYCLE_ONLY",
        "VITREO_LOG_PRESENT_VIEW",
        "VITREO_WINHTTP_DIAG",
        "VITREO_IOCP_DIAG",
        "VITREO_IOCP_DIAG_POSTS",
        "VITREO_IOCP_DIAG_PID",
        "VITREO_IOCP_DIAG_OBJECT",
        "VITREO_IOCP_DIAG_OV",
        "VITREO_IOCP_DIAG_DUMP_PING_CALLBACK",
        // Recorded at the thunk boundary and in the graphics backend; no
        // emitter reads them. A cold store makes a large title's startup
        // tens of seconds slower, which itself changes what is diagnosed.
        "VITREO_HOSTCALL_RING",
        "VITREO_HOSTCALL_DUMP_LIMIT",
        "VITREO_D3D11_DUMP_PRESENT",
        "VITREO_D3D11_DUMP_PRESENT_TRIGGER",
        "VITREO_D3D11_DUMP_PRESENT_AFTER",
        "VITREO_D3D9_DUMP_PRESENT",
    };
    static constexpr std::string_view kPrefix[] = {
        "VITREO_MACOS_",
        "VITREO_STARTUP",
        "VITREO_PRIMARY_THREAD_",
        "VITREO_TRANSLATION_STORE",
        "VITREO_TOKEN_",
    };
    for (std::string_view e : kExact) {
        if (name == e) return true;
    }
    for (std::string_view p : kPrefix) {
        if (name.starts_with(p)) return true;
    }
    return false;
}

/// True when @p name is a registered switch that cannot reach the emitter:
/// every registry row declaring it (views included) says NoEmitter, and no
/// JIT identity source names any of those rows (VITREO_JIT_SWITCH_REFS, the
/// ids the sources spell as `switches::<area>::<id>`, generated with the
/// source identity). Both conditions, because the column is a declaration:
/// VITREO_PROFILE and VITREO_WRITE_WATCH_TRAPS are NoEmitter rows the
/// emitter reads, and they stay in the key. A name any JIT identity source
/// quotes as a literal (VITREO_JIT_ENV_REFS: a raw getenv beside the registry)
/// stays in the key too. Unregistered names (raw getenv,
/// typos, tables not linked into this binary) are unknown and stay in the
/// key too. What this drops is launch plumbing and diagnostics the JIT never
/// sees -- above all VITREO_RESULT_FILE, a per-launch path every app launch
/// sets, which gave every launch its own cold store. Only valid after static
/// initialisation (the tables register then); the first call builds the set.
/// True when a JIT identity source quotes @p name ("VITREO_..."), i.e. may read
/// it with a raw getenv. Generated with the source identity (VITREO_JIT_ENV_REFS).
bool read_by_name_in_jit_sources(std::string_view name) {
    std::string needle;
    needle.reserve(name.size() + 2);
    needle += '\n';
    needle += name;
    needle += '\n';
    return std::string_view(VITREO_JIT_ENV_REFS).find(needle) != std::string_view::npos;
}

bool registered_non_emitter(std::string_view name) {
    struct Entry {
        bool emitter{false};
        bool read_by_jit{false};
    };
    static const std::unordered_map<std::string, Entry> table = [] {
        std::unordered_map<std::string, Entry> m;
        switches::for_each(
            [](const switches::Switch& sw, const char*, void* user) {
                const switches::Info& info = sw.info();
                if (info.kind == switches::Kind::Marker ||
                    info.kind == switches::Kind::PolledMarker) {
                    return;  // the Name column is a path, not a variable
                }
                if (info.name == nullptr || info.id == nullptr) return;
                auto& out = *static_cast<std::unordered_map<std::string, Entry>*>(user);
                Entry& e = out[info.name];
                e.emitter = e.emitter || info.emitter_affecting;
                const std::string needle = std::string("\n") + info.id + "\n";
                e.read_by_jit =
                    e.read_by_jit ||
                    std::string_view(VITREO_JIT_SWITCH_REFS).find(needle) != std::string_view::npos;
            },
            &m);
        return m;
    }();
    if (!switches::core_jit::translation_store_env_registry.enabled()) return false;
    const auto it = table.find(std::string(name));
    if (it == table.end() || it->second.emitter || it->second.read_by_jit) return false;
    return !read_by_name_in_jit_sources(name);
}

std::vector<std::string> collect_vitreo_env() {
    std::vector<std::string> lines;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        const std::string_view s(*e);
        if (!s.starts_with("VITREO_")) continue;
        const std::string_view name = s.substr(0, s.find('='));
        if (env_excluded(name)) continue;
        lines.emplace_back(s);
    }
    std::sort(lines.begin(), lines.end());
    return lines;
}

// What knobs latched at static initialization saw.
const std::vector<std::string> g_env_at_start = collect_vitreo_env();

// ---------------------------------------------------------------------------
// The host image whose helper addresses records relocate.
// ---------------------------------------------------------------------------

struct HostImage {
    bool ok{false};
    u64 base{0};  ///< Mach header address: relocation origin
    u64 lo{0};
    u64 hi{0};
    u8 uuid[16]{};
};

const HostImage& host_image() noexcept {
    static const HostImage image = [] {
        HostImage out;
        Dl_info info{};
        if (dladdr(reinterpret_cast<const void*>(&TranslationStore::active), &info) == 0 ||
            info.dli_fbase == nullptr) {
            return out;
        }
        const auto* mh = static_cast<const mach_header_64*>(info.dli_fbase);
        if (mh->magic != MH_MAGIC_64) return out;
        const auto* cmd = reinterpret_cast<const u8*>(mh + 1);
        u64 text_vmaddr = 0;
        u64 vm_lo = ~u64{0};
        u64 vm_hi = 0;
        bool have_uuid = false;
        bool have_text = false;
        for (u32 i = 0; i < mh->ncmds; ++i) {
            const auto* lc = reinterpret_cast<const load_command*>(cmd);
            if (lc->cmd == LC_UUID) {
                std::memcpy(out.uuid, reinterpret_cast<const uuid_command*>(lc)->uuid, 16);
                have_uuid = true;
            } else if (lc->cmd == LC_SEGMENT_64) {
                const auto* seg = reinterpret_cast<const segment_command_64*>(lc);
                // __GUEST_IMAGE holds guest addresses (low_image_reserve.hpp):
                // a constant in it is the guest's. __LINKEDIT lies behind it
                // and holds nothing translated code refers to.
                const auto is = [&](const char* name) {
                    return std::strncmp(seg->segname, name, 16) == 0;
                };
                if (!is("__PAGEZERO") && !is("__GUEST_IMAGE") && !is("__LINKEDIT")) {
                    vm_lo = std::min<u64>(vm_lo, seg->vmaddr);
                    vm_hi = std::max<u64>(vm_hi, seg->vmaddr + seg->vmsize);
                }
                if (std::strncmp(seg->segname, "__TEXT", 16) == 0) {
                    text_vmaddr = seg->vmaddr;
                    have_text = true;
                }
            }
            cmd += lc->cmdsize;
        }
        if (!have_uuid || !have_text || vm_lo >= vm_hi) return out;
        const u64 slide = reinterpret_cast<u64>(mh) - text_vmaddr;
        out.base = reinterpret_cast<u64>(mh);
        out.lo = vm_lo + slide;
        out.hi = vm_hi + slide;
        out.ok = true;
        return out;
    }();
    return image;
}

/// This binary's build (LC_UUID), folded to a nonzero 32-bit tag. Records
/// whose words bake host addresses are valid only for the build that wrote
/// them: each segment carries its producer's tag (SegmentHeader::reserved).
std::atomic<u32> g_build_tag_for_test{0};

u32 host_build_tag32() noexcept {
    if (const u32 forced = g_build_tag_for_test.load(std::memory_order_relaxed)) return forced;
    const HostImage& img = host_image();
    return fnv1a32_bytes(img.uuid, sizeof img.uuid) | 1u;
}

// ---------------------------------------------------------------------------
// File formats (little-endian, this host only)
// ---------------------------------------------------------------------------

constexpr u32 kRecordMagic = 0x31525354u;  // "TSR1"
// 9: StoredKey::shape, CompleteShape/TierDeclined, 32-byte sidecar entries
// carrying the shape for store-only adoption.
// 10: LEB128 payload integers, RIP deltas, raw code words.
// 12: records written before inline CALL continuations were excluded may
// carry them (and so continuation bytes the key never hashed): never adopt.
// 13: VITREO_JIT_IND_IC_ADAPT inline-cache tails (full-miss counter after
// the sets, ADR-named demote stub) and the wider ind_ic table.
// 14: StoredKey bit 10 is VolatileRelax (MSVC volatile metadata), the
// shadow-RET bits move to 11..13; native CALL/RET is on for image code by
// default.
// 16: 32-bit blocks reach memory through their JIT view, with its base in X15.
// 17: flag-recovery plans carry the previous iteration's record of a loop.
constexpr u32 kFormatVersion = 17;
constexpr usize kMaxRecordBytes = 1u << 20;
/// Compaction merges dead segments smaller than this into segments of at
/// most this size; full ones are left alone, so a store at its cap is not
/// rewritten every few launches and LRU eviction keeps a useful grain.
constexpr u64 kCompactFullBytes = 64ull << 20;
/// Dead small segments needed before a compaction runs.
constexpr u32 kDefaultCompactMin = 4;
/// How long the first compile of a process waits for the index. Measured
/// (M4 Pro, jit_bench kern64+app64, 432 processes): uncompacted, 432
/// segments / 37.7k records / 43 MB took 18-140 ms, while a whole guest's
/// compiles took ~1.5 ms, so a background index always lost; compacted, the
/// same workload is 3 segments / 3.7k records / 4 MB, ready in ~0.9 ms
/// (~0.24 us per record). A store at the 2 GB cap would exceed the budget;
/// the process then runs on, and its early records are checked against the
/// index before they are written.
constexpr u32 kDefaultIndexWaitMs = 100;
/// The record tables every process maps (translation_store_index.hpp), the
/// fewest records worth writing them for, and how long a process waits for
/// another one to write them.
constexpr const char* kSharedIndexFile = "/index.tsx";
constexpr u32 kSharedIndexMin = 16384;
constexpr u32 kSharedIndexWaitMs = 2000;

struct RecordHeader {
    u32 magic;
    u32 total_len;     ///< whole record, multiple of 8
    u64 mac;           ///< SipHash-2-4 over bytes [16, total_len)
    u64 tag;           ///< index tag of `key`
    u32 header_check;  ///< FNV of the header with mac and this field zero
    u32 payload_len;   ///< encoded StoredEmission bytes
    StoredKey key;
    // then the guest code (key.code_size(), padded to 8), then the payload
    // (padded to 8)
};
static_assert(sizeof(RecordHeader) == 112);

/// Sidecar index `seg-*.tsi` beside each segment: one entry per record, in
/// segment order, appended only after the record bytes are written. A new
/// process reads these (16 bytes per record) instead of walking every
/// record header of every segment (1.5 GB for one program that embeds a
/// browser engine). It is a hint: lookup re-checks bounds, header, key, guest
/// bytes and MAC, and the part of a segment the sidecar does not cover is
/// scanned record by record.
constexpr u32 kSidecarMagic = 0x31495354u;  // "TSI1"
struct SidecarHeader {
    u32 magic;
    u32 version;      ///< kFormatVersion
    u64 segment_mac;  ///< SegmentHeader::mac of the segment it indexes
};
static_assert(sizeof(SidecarHeader) == 16);
struct SidecarEntry {
    u64 tag;
    u32 offset;     ///< record start within the segment
    u32 total_len;  ///< RecordHeader::total_len
    u64 start_addr; ///< key.start_addr
    u32 guest_size; ///< key.guest_size
    u32 shape;      ///< sidecar_shape(key): what shapes_at serves
};
static_assert(sizeof(SidecarEntry) == 32);

/// The shape word of a key as the address index holds it: StoredKey::shape
/// (bits 0..16), Unpacked in bit 29, Is64 in bit 30, CompleteShape in bit 31.
/// Zero for a key without CompleteShape: such a record is never served by
/// shapes_at.
constexpr u32 kShapeUnpacked = 1u << 29;
constexpr u32 kShapeIs64 = 1u << 30;
constexpr u32 kShapeComplete = 1u << 31;
u32 sidecar_shape(const StoredKey& k) noexcept {
    if ((k.flags & StoredKey::CompleteShape) == 0 || (k.shape >> 17) != 0) return 0;
    return k.shape | kShapeComplete | ((k.flags & StoredKey::Is64) != 0 ? kShapeIs64 : 0u) |
           ((k.flags & StoredKey::Unpacked) != 0 ? kShapeUnpacked : 0u);
}

constexpr char kSegmentMagic[8] = {'V', 'T', 'S', 'S', 'E', 'G', '0', '1'};
struct SegmentHeader {
    char magic[8];
    u32 version;
    u32 header_len;
    u8 fingerprint[16];
    u64 producer_host_base;
    u64 created_ms;
    u32 pid;
    u32 producer_build;  ///< host_build_tag32() of the writer (0: unknown)
    u64 mac;  ///< SipHash-2-4 over the 56 bytes before it
};
static_assert(sizeof(SegmentHeader) == 64);

constexpr usize pad8(usize n) noexcept { return (n + 7) & ~usize{7}; }

u64 key_tag(const StoredKey& k) noexcept {
    return mix_words(reinterpret_cast<const u8*>(&k), sizeof k) | 1u;
}

u32 record_header_check(const RecordHeader& h) noexcept {
    RecordHeader c = h;
    c.mac = 0;
    c.header_check = 0;
    return static_cast<u32>(mix_words(reinterpret_cast<const u8*>(&c), sizeof c));
}

u64 realtime_ms() noexcept {
    timeval tv{};
    gettimeofday(&tv, nullptr);
    return static_cast<u64>(tv.tv_sec) * 1000u + static_cast<u64>(tv.tv_usec) / 1000u;
}

bool read_exact(int fd, void* out, usize n) noexcept {
    auto* p = static_cast<u8*>(out);
    while (n != 0) {
        const ssize_t r = ::read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        p += r;
        n -= static_cast<usize>(r);
    }
    return true;
}

bool write_exact(int fd, const void* data, usize n) noexcept {
    const auto* p = static_cast<const u8*>(data);
    while (n != 0) {
        const ssize_t w = ::write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= static_cast<usize>(w);
    }
    return true;
}

/// A record header that can be read whole inside [base, base + size): the
/// shape checks the full scan applies, for records reached through a
/// sidecar entry instead.
bool record_in_bounds(const u8* rec, const u8* base, usize size) noexcept {
    if (rec < base + sizeof(SegmentHeader) || rec + sizeof(RecordHeader) > base + size) {
        return false;
    }
    RecordHeader h;
    std::memcpy(&h, rec, sizeof h);
    const usize need = sizeof(RecordHeader) + pad8(h.key.code_size()) + pad8(h.payload_len);
    return h.magic == kRecordMagic && h.total_len == need && h.total_len <= kMaxRecordBytes &&
           static_cast<usize>(rec - base) + h.total_len <= size &&
           h.header_check == record_header_check(h) && h.tag == key_tag(h.key);
}

std::string sidecar_path(const std::string& segment_path) {
    return segment_path.substr(0, segment_path.size() - 4) + ".tsi";
}

/// Entries for the records in @p body (well formed: built by append_record),
/// which starts at @p at within its segment.
void sidecar_entries(const u8* body, usize size, u64 at, std::vector<SidecarEntry>& out) {
    usize off = 0;
    while (off + sizeof(RecordHeader) <= size) {
        RecordHeader h;
        std::memcpy(&h, body + off, sizeof h);
        if (h.total_len < sizeof(RecordHeader) || off + h.total_len > size) break;
        out.push_back(SidecarEntry{h.tag, static_cast<u32>(at + off), h.total_len,
                                   h.key.start_addr, h.key.guest_size,
                                   sidecar_shape(h.key)});
        off += h.total_len;
    }
}

/// Create the sidecar of @p segment_path (whose header MAC is @p segment_mac)
/// and return its append descriptor, or -1.
int create_sidecar(const std::string& segment_path, u64 segment_mac) {
    const std::string path = sidecar_path(segment_path);
    const int fd = ::open(path.c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    const SidecarHeader sh{kSidecarMagic, kFormatVersion, segment_mac};
    if (!write_exact(fd, &sh, sizeof sh)) {
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }
    return fd;
}

void unlink_segment(const std::string& segment_path) {
    ::unlink(segment_path.c_str());
    ::unlink(sidecar_path(segment_path).c_str());
}

bool make_private_dir(const std::string& path) noexcept {
    if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) return false;
    struct stat sb{};
    if (::lstat(path.c_str(), &sb) != 0 || !S_ISDIR(sb.st_mode) || sb.st_uid != ::getuid()) {
        return false;
    }
    if ((sb.st_mode & 0777) != 0700) (void)::chmod(path.c_str(), 0700);
    return true;
}

/// Keep Spotlight (and anything that honours the same marker) out of the
/// translation store. Segments are rewritten constantly and can be many
/// gigabytes; indexing them was measured at ~250% mdworker CPU across capsule
/// stores. Empty `.metadata_never_index` is the documented exclusion;
/// best-effort only.
void exclude_store_from_spotlight(const std::string& root) noexcept {
    const std::string marker = root + "/.metadata_never_index";
    const int fd = ::open(marker.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) ::close(fd);
}

std::string hex(const u8* b, usize n) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (usize i = 0; i < n; ++i) {
        s.push_back(kDigits[b[i] >> 4]);
        s.push_back(kDigits[b[i] & 15]);
    }
    return s;
}

// ---------------------------------------------------------------------------
// Process-wide state
// ---------------------------------------------------------------------------

struct Segment {
    int fd{-1};
    const u8* base{nullptr};
    usize size{0};
    u64 producer_base{0};
    u32 producer_build{0};
    u64 mac{0};  ///< SegmentHeader::mac: which segment this is
    std::string path;
    mutable std::atomic<bool> touched{false};
};

/// The records of every segment, by key tag, and (for store-only adoption) by
/// address: `shared` is the mapped index.tsx, `fresh` the records it lacks.
struct Index {
    std::optional<tstore::SharedIndexFile> shared;
    std::vector<const Segment*> shared_segments;  ///< null: gone, or too short
    tstore::IndexTables fresh;
    std::vector<const Segment*> fresh_segments;
    usize records{0};

    /// f(segment, record) for each record that may have @p tag, until true.
    template <typename F>
    bool for_tag(u64 tag, F&& f) const {
        const auto in = [&](const std::vector<const Segment*>& segments) {
            return [&segments, &f](u32 number, u32 offset) {
                const Segment* seg = number < segments.size() ? segments[number] : nullptr;
                return seg != nullptr && offset < seg->size && f(*seg, seg->base + offset);
            };
        };
        return (shared && shared->view().for_tag(tag, in(shared_segments))) ||
               fresh.view().for_tag(tag, in(fresh_segments));
    }
};

struct State {
    /// Cross-build helper relocation (relocate_across_builds): helper
    /// addresses this process has entered in its build's symbol map, and,
    /// per foreign producer build, producer image offset -> this build's
    /// address, with the map size last parsed.
    struct ForeignSyms {
        std::unordered_map<u64, u64> to_own;
        i64 parsed_size{-1};
    };
    std::mutex sym_mutex;
    std::unordered_set<u64> sym_noted;
    std::unordered_map<u32, ForeignSyms> foreign_syms;

    std::mutex mutex;  ///< activation and the writer
    std::string root;
    std::string dir;
    std::string fingerprint_hex;
    std::string build_tag;  ///< host LC_UUID hex: the build this store belongs to
    u8 mac_key[16]{};
    u8 fingerprint[16]{};
    int live_fd{-1};

    // writer. io_mutex orders segment writes and is taken BEFORE `mutex`;
    // `mutex` alone guards the buffer, so a compiling thread that offers a
    // record never waits for a file write.
    std::mutex io_mutex;
    int seg_fd{-1};
    std::string seg_path;
    std::vector<u8> buffer;
    /// Records offered before the index was ready, each checked against it
    /// before it is written (flush_locked).
    std::vector<std::vector<u8>> unchecked;
    u64 unchecked_bytes{0};
    u64 written{0};
    int idx_fd{-1};    ///< the open segment's sidecar, -1 when not kept
    u64 seg_bytes{0};  ///< bytes of the open segment written or claimed
    u64 existing_bytes{0};
    u64 cap_bytes{0};
    std::atomic<bool> producer_off{false};
    /// The volume is short of space: nothing more is stored (kMinFreeBytes).
    std::atomic<bool> low_space{false};

    // reader
    std::vector<std::unique_ptr<Segment>> segments;
    std::atomic<const Index*> index{nullptr};
    std::atomic<bool> index_done{false};
    std::mutex index_mutex;
    std::condition_variable index_cv;
    std::atomic<bool> gc_done{false};
    std::thread worker;
    std::atomic<bool> stop{false};
    std::atomic<bool> poisoned{false};
    u32 verify_every{256};
    u32 compact_min{kDefaultCompactMin};
    u32 index_wait_ms{kDefaultIndexWaitMs};
    std::atomic<u64> hits{0};

    std::shared_mutex seen_mutex;
    std::unordered_set<u64> seen;
};

State* g_state = new State();
std::atomic<int> g_active{-1};  // -1 undecided, 0 inactive, 1 active
std::mutex g_activation_mutex;
std::atomic<u32> g_index_delay_ms_for_test{0};
std::atomic<u64> g_free_bytes_for_test{0};  // 0: ask the volume

/// The store is a cache: below this much free space it writes nothing and its
/// dead directories go. macOS needs room for swap files, everything else for
/// its own data.
constexpr u64 kMinFreeBytes = 5ull << 30;
/// All directories of one store root together stay under this many caps.
constexpr u64 kRootCaps = 2;
/// A process may store this part of the cap when the others have filled the
/// store. The first processes of a guest would otherwise keep out the one
/// that matters: a launcher's browser wrote 4 GB before its game began. The
/// next activation evicts what was not used for longest.
constexpr u64 kOwnShare = 8;

u64 free_bytes(const std::string& dir) {
    if (const u64 forced = g_free_bytes_for_test.load(std::memory_order_relaxed)) return forced;
    struct statfs fs{};
    if (::statfs(dir.c_str(), &fs) != 0) return std::numeric_limits<u64>::max();
    return static_cast<u64>(fs.f_bavail) * fs.f_bsize;
}

void check_space(State& s) {
    const bool low = free_bytes(s.dir) < kMinFreeBytes;
    if (s.low_space.exchange(low, std::memory_order_relaxed) == low) return;
    if (low) {
        std::fprintf(stderr, "[tstore] less than %llu GB free: not storing translations\n",
                     static_cast<unsigned long long>(kMinFreeBytes >> 30));
    }
}
std::atomic<u32> g_shared_index_min{kSharedIndexMin};

void compact_segments(State& s);

/// Append one authenticated record for (key, guest code, payload) to @p out.
void append_record(const u8 mac_key[16], const StoredKey& key, const u8* guest_code,
                   const std::vector<u8>& payload, std::vector<u8>& out) {
    const usize total = sizeof(RecordHeader) + pad8(key.code_size()) + pad8(payload.size());
    const usize at = out.size();
    out.resize(at + total, 0);
    u8* rec = out.data() + at;
    RecordHeader h{};
    h.magic = kRecordMagic;
    h.total_len = static_cast<u32>(total);
    h.tag = key_tag(key);
    h.payload_len = static_cast<u32>(payload.size());
    h.key = key;
    h.header_check = record_header_check(h);
    std::memcpy(rec, &h, sizeof h);
    std::memcpy(rec + sizeof h, guest_code, key.code_size());
    std::memcpy(rec + sizeof h + pad8(key.code_size()), payload.data(), payload.size());
    const u64 mac = siphash24_impl(mac_key, rec + 16, total - 16);
    std::memcpy(rec + offsetof(RecordHeader, mac), &mac, sizeof mac);
}

/// An authentic record for @p key whose stored code equals @p guest_code.
/// A record from another build only suppresses a new write if it is portable.
const u8* find_valid_record(const State& s, const Index& index, const StoredKey& key,
                            const u8* guest_code, bool require_build_compatibility = false) {
    const u8* valid = nullptr;
    index.for_tag(key_tag(key), [&](const Segment& seg, const u8* rec) {
        if (!record_in_bounds(rec, seg.base, seg.size)) return false;
        RecordHeader h;
        std::memcpy(&h, rec, sizeof h);
        if (std::memcmp(&h.key, &key, sizeof key) != 0) return false;
        if (std::memcmp(rec + sizeof(RecordHeader), guest_code, key.code_size()) != 0) {
            return false;
        }
        if (h.mac != siphash24_impl(s.mac_key, rec + 16, h.total_len - 16)) return false;
        if (require_build_compatibility && seg.producer_build != host_build_tag32()) {
            const u8* payload = rec + sizeof(RecordHeader) + pad8(key.code_size());
            StoredEmission emission;
            if (!decode_stored_emission(payload, h.payload_len, emission) ||
                !emission.relocs.empty()) {
                return false;
            }
        }
        valid = rec;
        return true;
    });
    return valid;
}

std::string choose_root() {
    if (const char* forced = switches::core_jit::translation_store_dir.read_now();
        forced != nullptr && forced[0] != '\0') {
        return forced;
    }
    const char* scope = std::getenv("VITREO_IPC_SCOPE");
    if (scope == nullptr || scope[0] == '\0') return {};
    return std::string(scope) + "/cache/jit-store";
}

void host_cpu_identity(std::string& out) {
    const auto add = [&](const char* name) {
        u64 value = 0;
        usize size = sizeof value;
        if (sysctlbyname(name, &value, &size, nullptr, 0) != 0) value = ~u64{0};
        out += name;
        out += '=';
        out += std::to_string(value);
        out += '\n';
    };
    add("hw.cpufamily");
    add("hw.cpusubfamily");
    add("hw.optional.arm.FEAT_LSE");
    add("hw.optional.arm.FEAT_LSE2");
    add("hw.optional.arm.FEAT_LRCPC");
    add("hw.optional.arm.FEAT_LRCPC2");
    add("hw.optional.arm.FEAT_FlagM");
    add("hw.optional.arm.FEAT_FlagM2");
    add("hw.optional.arm.FEAT_AFP");
    add("hw.optional.arm.FEAT_FRINTTS");
    add("hw.optional.arm.FEAT_RPRES");
    add("hw.optional.arm.FEAT_CRC32");
    add("hw.optional.arm.FEAT_AES");
    add("hw.optional.arm.FEAT_SHA256");
    add("hw.optional.arm.FEAT_PMULL");
}

void compute_fingerprint(State& s, std::string& env_names) {
    const HostImage& img = host_image();
    // Keyed on what the emitter is built from, not on this binary: a rebuild
    // that changes nothing the JIT emits keeps the store (and its images).
    std::string material = "vitreo-translation-store/2\n";
    material += VITREO_JIT_SOURCE_IDENTITY;
    material += '\n';
    (void)img;
    host_cpu_identity(material);
    const auto add_env = [&](const char* tag, const std::vector<std::string>& lines) {
        material += tag;
        for (const std::string& line : lines) {
            material += line;
            material += '\n';
            const std::string name = line.substr(0, line.find('='));
            if (env_names.find(name) == std::string::npos) {
                if (!env_names.empty()) env_names += ',';
                env_names += name;
            }
        }
    };
    // The registry filter runs here, not in collect_vitreo_env: the start
    // snapshot is taken during static initialisation, before every table has
    // registered.
    const auto keyed = [](std::vector<std::string> lines) {
        std::erase_if(lines, [](const std::string& line) {
            return registered_non_emitter(std::string_view(line).substr(0, line.find('=')));
        });
        return lines;
    };
    add_env("env@start\n", keyed(g_env_at_start));
    add_env("env@jit\n", keyed(collect_vitreo_env()));
    static constexpr u8 kFpKey0[16] = {'v', 'i', 't', 'r', 'u', 'm', '-', 't',
                                       's', 't', 'o', 'r', 'e', '-', 'f', '0'};
    static constexpr u8 kFpKey1[16] = {'v', 'i', 't', 'r', 'u', 'm', '-', 't',
                                       's', 't', 'o', 'r', 'e', '-', 'f', '1'};
    const u64 a = siphash24_impl(kFpKey0, reinterpret_cast<const u8*>(material.data()),
                                 material.size());
    const u64 b = siphash24_impl(kFpKey1, reinterpret_cast<const u8*>(material.data()),
                                 material.size());
    std::memcpy(s.fingerprint, &a, 8);
    std::memcpy(s.fingerprint + 8, &b, 8);
    s.fingerprint_hex = hex(s.fingerprint, 16);
}

bool load_or_create_key(State& s) {
    const std::string path = s.root + "/key";
    for (int attempt = 0; attempt < 2; ++attempt) {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd >= 0) {
            struct stat sb{};
            const bool ok = ::fstat(fd, &sb) == 0 && sb.st_size == 16 &&
                            sb.st_uid == ::getuid() && read_exact(fd, s.mac_key, 16);
            ::close(fd);
            if (!ok) {
                std::fprintf(stderr, "[tstore] key file %s is not a 16-byte file of this user\n",
                             path.c_str());
            }
            return ok;
        }
        u8 fresh[16];
        arc4random_buf(fresh, sizeof fresh);
        char tmp[64];
        std::snprintf(tmp, sizeof tmp, "/key.tmp.%d.%08x", static_cast<int>(::getpid()),
                      arc4random());
        const std::string tmp_path = s.root + tmp;
        const int out = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (out < 0) return false;
        (void)::fchmod(out, 0600);
        const bool written = write_exact(out, fresh, sizeof fresh) && ::fsync(out) == 0;
        ::close(out);
        // link() never replaces: a racing creator's key wins and is re-read.
        if (written) (void)::link(tmp_path.c_str(), path.c_str());
        ::unlink(tmp_path.c_str());
        if (!written) return false;
    }
    return false;
}

struct DirEntryInfo {
    std::string path;
    std::string name;
    u64 size{0};
    i64 mtime{0};
    bool is_dir{false};
};

std::vector<DirEntryInfo> list_dir(const std::string& dir) {
    std::vector<DirEntryInfo> out;
    DIR* d = ::opendir(dir.c_str());
    if (d == nullptr) return out;
    while (dirent* e = ::readdir(d)) {
        if (e->d_name[0] == '.') continue;
        DirEntryInfo info;
        info.name = e->d_name;
        info.path = dir + "/" + info.name;
        struct stat sb{};
        if (::lstat(info.path.c_str(), &sb) != 0) continue;
        info.size = static_cast<u64>(sb.st_size);
        info.mtime = static_cast<i64>(sb.st_mtimespec.tv_sec);
        info.is_dir = S_ISDIR(sb.st_mode);
        out.push_back(std::move(info));
    }
    ::closedir(d);
    return out;
}

bool is_segment_name(const std::string& n) {
    return n.starts_with("seg-") && n.ends_with(".tss");
}

bool is_fingerprint_name(const std::string& n) {
    if (n.size() != 32) return false;
    return std::all_of(n.begin(), n.end(),
                       [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

u64 directory_bytes(const std::string& dir) {
    u64 total = 0;
    for (const DirEntryInfo& e : list_dir(dir)) {
        if (!e.is_dir) total += e.size;
    }
    return total;
}

/// What the directory's segments hold besides this process's own writes: the
/// other processes of a multi-process guest append to segments of theirs, and
/// the cap is the directory's, not each process's.
void measure_existing(State& s) {
    u64 total = 0;
    for (const DirEntryInfo& e : list_dir(s.dir)) {
        if (!e.is_dir && is_segment_name(e.name)) total += e.size;
    }
    std::lock_guard<std::mutex> lock(s.mutex);
    s.existing_bytes = total > s.written ? total - s.written : 0;
}

/// The build a fingerprint directory belongs to (the host LC_UUID in hex),
/// recorded in its `build` file so GC can tell another build's store from a
/// sibling fingerprint of this build (another VITREO_* knob set).
constexpr const char* kBuildFile = "/build";
/// Dead same-build directories kept (newest first) besides the live ones.
constexpr usize kMaxSameBuildDirs = 8;

std::string read_build_tag(const std::string& dir) {
    char buf[64]{};
    const int fd = ::open((dir + kBuildFile).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return {};
    const ssize_t n = ::read(fd, buf, sizeof buf - 1);
    ::close(fd);
    return n > 0 ? std::string(buf, static_cast<usize>(n)) : std::string{};
}

void write_build_tag(const std::string& dir, const std::string& tag) {
    if (read_build_tag(dir) == tag) return;
    const int fd =
        ::open((dir + kBuildFile).c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
               0600);
    if (fd < 0) return;
    (void)write_exact(fd, tag.data(), tag.size());
    ::close(fd);
}

/// Eviction (bounded): keep this fingerprint's directory under its cap by
/// deleting the least recently used segments no live process is writing; of
/// the dead directories, keep the newest one of another build and the newest
/// kMaxSameBuildDirs of this build. Same-build siblings are other processes
/// of the same guest with a different knob set: evicting them made each
/// process of a multi-process guest wipe the others' stores. The oldest of
/// them go first when the root holds more than kRootCaps caps, and all of
/// them when the volume is short of space.
void collect_garbage(State& s) {
    const std::string gc_path = s.root + "/gc.lock";
    const int gc = ::open(gc_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (gc < 0) return;
    if (::flock(gc, LOCK_EX | LOCK_NB) != 0) {
        ::close(gc);
        return;
    }
    std::vector<DirEntryInfo> dead;
    u64 root_bytes = directory_bytes(s.dir);
    for (DirEntryInfo& e : list_dir(s.root)) {
        if (!e.is_dir || !is_fingerprint_name(e.name) || e.name == s.fingerprint_hex) continue;
        e.size = directory_bytes(e.path);
        const int lock = ::open((e.path + "/live.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC,
                                0600);
        if (lock < 0) continue;
        if (::flock(lock, LOCK_EX | LOCK_NB) == 0) {
            dead.push_back(e);
        } else {
            root_bytes += e.size;
        }
        ::close(lock);
    }
    std::sort(dead.begin(), dead.end(),
              [](const DirEntryInfo& a, const DirEntryInfo& b) { return a.mtime > b.mtime; });
    usize kept_other = 0;
    usize kept_same = 0;
    for (const DirEntryInfo& e : dead) {
        const bool same_build = read_build_tag(e.path) == s.build_tag;
        const bool fits = !s.low_space.load(std::memory_order_relaxed) &&
                          root_bytes + e.size <= s.cap_bytes * kRootCaps;
        if (fits && (same_build ? kept_same++ < kMaxSameBuildDirs : kept_other++ < 1)) {
            root_bytes += e.size;
            continue;
        }
        std::error_code ec;
        std::filesystem::remove_all(e.path, ec);
        VITREO_LOG("[tstore] evicted store of %s (%s): %s, %llu MB\n",
                     same_build ? "this build" : "another build",
                     fits ? "over the sibling limit" : "over the size limit", e.name.c_str(),
                     static_cast<unsigned long long>(e.size >> 20));
    }

    std::vector<DirEntryInfo> segs;
    u64 total = 0;
    for (DirEntryInfo& e : list_dir(s.dir)) {
        if (e.is_dir || !is_segment_name(e.name)) continue;
        total += e.size;
        segs.push_back(std::move(e));
    }
    if (total > s.cap_bytes) {
        std::sort(segs.begin(), segs.end(),
                  [](const DirEntryInfo& a, const DirEntryInfo& b) { return a.mtime < b.mtime; });
        const u64 target = s.cap_bytes / 4 * 3;
        u64 evicted = 0;
        for (const DirEntryInfo& e : segs) {
            if (total <= target) break;
            const int fd = ::open(e.path.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) continue;
            if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
                unlink_segment(e.path);
                total -= e.size;
                evicted += e.size;
            }
            ::close(fd);
        }
        VITREO_LOG("[tstore] evicted %llu MB of least recently used segments\n",
                     static_cast<unsigned long long>(evicted >> 20));
    }
    // A compaction that died before its rename left a temporary no one
    // holds locked.
    for (const DirEntryInfo& e : list_dir(s.dir)) {
        if (e.is_dir || !e.name.starts_with("compact-") || !e.name.ends_with(".tmp")) continue;
        const int fd = ::open(e.path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) continue;
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) ::unlink(e.path.c_str());
        ::close(fd);
    }
    // A sidecar whose segment was unlinked by an older build (or a crash
    // between the two unlinks). Writers create the segment first.
    for (const DirEntryInfo& e : list_dir(s.dir)) {
        if (e.is_dir || !e.name.starts_with("seg-") || !e.name.ends_with(".tsi")) continue;
        struct stat sb{};
        const std::string seg = e.path.substr(0, e.path.size() - 4) + ".tss";
        if (::stat(seg.c_str(), &sb) != 0 && errno == ENOENT) ::unlink(e.path.c_str());
    }
    if (!s.poisoned.load(std::memory_order_acquire)) compact_segments(s);
    measure_existing(s);
    ::close(gc);
}

/// Map every segment of the store but this process's own into s.segments.
u64 map_segments(State& s, u64& foreign) {
    std::string own_segment;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        own_segment = s.seg_path;
    }
    u64 dir_bytes = 0;
    for (const DirEntryInfo& e : list_dir(s.dir)) {
        if (e.is_dir || !is_segment_name(e.name) || e.path == own_segment) continue;
        dir_bytes += e.size;
        if (e.size < sizeof(SegmentHeader)) continue;
        const int fd = ::open(e.path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) continue;
        struct stat sb{};
        if (::fstat(fd, &sb) != 0 || sb.st_size < static_cast<off_t>(sizeof(SegmentHeader))) {
            ::close(fd);
            continue;
        }
        const usize size = static_cast<usize>(sb.st_size);
        void* map = ::mmap(::vitreo::platform::host_bulk_mapping_hint(), size, PROT_READ,
                           MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            ::close(fd);
            continue;
        }
        const auto* base = static_cast<const u8*>(map);
        SegmentHeader sh;
        std::memcpy(&sh, base, sizeof sh);
        const bool header_ok =
            std::memcmp(sh.magic, kSegmentMagic, 8) == 0 && sh.version == kFormatVersion &&
            sh.header_len == sizeof(SegmentHeader) &&
            std::memcmp(sh.fingerprint, s.fingerprint, 16) == 0 &&
            sh.mac == siphash24_impl(s.mac_key, base, offsetof(SegmentHeader, mac));
        if (!header_ok) {
            ++foreign;
            ::munmap(map, size);
            ::close(fd);
            continue;
        }
        auto seg = std::make_unique<Segment>();
        seg->fd = fd;
        seg->base = base;
        seg->size = size;
        seg->producer_base = sh.producer_host_base;
        seg->producer_build = sh.producer_build;
        seg->mac = sh.mac;
        seg->path = e.path;
        s.segments.push_back(std::move(seg));
    }
    return dir_bytes;
}

/// Append the records of @p seg past its first @p from.bytes bytes (which
/// hold @p from.records records), numbered @p number; returns the extent now
/// covered. The sidecar's contiguous entries, then a scan of the rest (a live
/// writer's unflushed sidecar tail, or no sidecar).
tstore::IndexSegment scan_segment(const Segment& seg, u32 number, tstore::IndexSegment from,
                                  std::vector<tstore::IndexRecord>& found, u64& torn) {
    usize off = std::max<usize>(from.bytes, sizeof(SegmentHeader));
    u32 records = from.records;
    if (const int idx = ::open(sidecar_path(seg.path).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        idx >= 0) {
        struct stat ib{};
        SidecarHeader ih{};
        const usize skip = sizeof ih + usize{records} * sizeof(SidecarEntry);
        if (::fstat(idx, &ib) == 0 && ib.st_size >= static_cast<off_t>(skip) &&
            read_exact(idx, &ih, sizeof ih) && ih.magic == kSidecarMagic &&
            ih.version == kFormatVersion && ih.segment_mac == seg.mac &&
            ::lseek(idx, static_cast<off_t>(skip), SEEK_SET) == static_cast<off_t>(skip)) {
            std::vector<SidecarEntry> entries((static_cast<usize>(ib.st_size) - skip) /
                                              sizeof(SidecarEntry));
            if (entries.empty() ||
                read_exact(idx, entries.data(), entries.size() * sizeof(SidecarEntry))) {
                for (const SidecarEntry& se : entries) {
                    if (se.offset != off || se.total_len < sizeof(RecordHeader) ||
                        se.total_len != pad8(se.total_len) || se.total_len > kMaxRecordBytes ||
                        off + se.total_len > seg.size) {
                        break;
                    }
                    found.push_back({se.tag, se.start_addr, se.offset, number, se.guest_size,
                                     se.shape});
                    ++records;
                    off += se.total_len;
                }
            }
        }
        ::close(idx);
    }
    while (off + sizeof(RecordHeader) <= seg.size) {
        RecordHeader h;
        std::memcpy(&h, seg.base + off, sizeof h);
        const usize need = sizeof(RecordHeader) + pad8(h.key.code_size()) + pad8(h.payload_len);
        if (h.magic != kRecordMagic || h.total_len != need || h.total_len > kMaxRecordBytes ||
            off + h.total_len > seg.size || h.header_check != record_header_check(h) ||
            h.tag != key_tag(h.key)) {
            ++torn;
            break;
        }
        found.push_back({h.tag, h.key.start_addr, static_cast<u32>(off), number,
                         h.key.guest_size, sidecar_shape(h.key)});
        ++records;
        off += h.total_len;
    }
    return {seg.mac, static_cast<u32>(off), records};
}

/// What a process still has to index itself once index.tsx is attached.
struct IndexGap {
    std::vector<tstore::IndexRecord> fresh;
    u64 covered{0};  ///< records of index.tsx whose segment is still there
    u64 stale{0};    ///< the others
    u64 torn{0};
};

/// Point @p index at the current index.tsx, if there is one, and collect the
/// records it does not cover.
IndexGap attach_shared_index(const State& s, Index& index) {
    IndexGap gap;
    index.shared = tstore::SharedIndexFile::open(s.dir + kSharedIndexFile, kFormatVersion);
    index.shared_segments.clear();
    std::vector<tstore::IndexSegment> covered(s.segments.size());
    if (index.shared) {
        std::unordered_map<u64, usize> by_mac;
        for (usize i = 0; i < s.segments.size(); ++i) by_mac.emplace(s.segments[i]->mac, i);
        for (const tstore::IndexSegment& c : index.shared->segments()) {
            const auto it = by_mac.find(c.mac);
            const Segment* seg = it != by_mac.end() ? s.segments[it->second].get() : nullptr;
            if (seg != nullptr && c.bytes > seg->size) seg = nullptr;
            index.shared_segments.push_back(seg);
            (seg != nullptr ? gap.covered : gap.stale) += c.records;
            if (seg != nullptr) covered[it->second] = c;
        }
    }
    for (usize i = 0; i < s.segments.size(); ++i) {
        (void)scan_segment(*s.segments[i], static_cast<u32>(i), covered[i], gap.fresh, gap.torn);
    }
    return gap;
}

/// Whether index.tsx lags far enough behind the store to be written again:
/// each process keeps up to a sixteenth of the records privately, or up to a
/// sixteenth of the shared tables name records that are gone.
bool shared_index_lags(const IndexGap& gap) noexcept {
    const u64 allowed =
        std::max<u64>(g_shared_index_min.load(std::memory_order_relaxed), gap.covered / 16);
    return gap.fresh.size() >= allowed || gap.stale > allowed;
}

/// index.lock, so that one process writes index.tsx and the rest map it. Not
/// a blocking wait: a stopped writer must not cost the others their index.
int lock_shared_index(const State& s) {
    const int fd = ::open((s.dir + "/index.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    for (u32 waited = 0; ::flock(fd, LOCK_EX | LOCK_NB) != 0; waited += 2) {
        if (waited >= kSharedIndexWaitMs || s.stop.load(std::memory_order_acquire)) {
            ::close(fd);
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return fd;
}

bool write_shared_index(const State& s) {
    std::vector<tstore::IndexSegment> covered;
    std::vector<tstore::IndexRecord> records;
    u64 torn = 0;
    for (usize i = 0; i < std::min<usize>(s.segments.size(), tstore::kIndexMaxSegments); ++i) {
        covered.push_back(scan_segment(*s.segments[i], static_cast<u32>(i), {}, records, torn));
    }
    // "compact-*.tmp": what collect_garbage() removes after a crash.
    char tmp[96];
    std::snprintf(tmp, sizeof tmp, "/compact-index-%d-%08x.tmp", static_cast<int>(::getpid()),
                  arc4random());
    return tstore::SharedIndexFile::write(s.dir + kSharedIndexFile, s.dir + tmp, kFormatVersion,
                                          covered, records);
}

void build_index(State& s) {
    const auto t0 = std::chrono::steady_clock::now();
    u64 foreign = 0;
    const u64 dir_bytes = map_segments(s, foreign);
    {
        // The cap holds before eviction has measured the directory.
        std::lock_guard<std::mutex> lock(s.mutex);
        s.existing_bytes = dir_bytes;
    }
    auto* index = new Index();
    IndexGap gap = attach_shared_index(s, *index);
    bool wrote = false;
    if (shared_index_lags(gap)) {
        if (const int lock = lock_shared_index(s); lock >= 0) {
            // Another process may have written it while this one waited.
            const auto now = tstore::SharedIndexFile::open(s.dir + kSharedIndexFile, kFormatVersion);
            if (now && (!index->shared || now->identity() != index->shared->identity())) {
                gap = attach_shared_index(s, *index);
            }
            if (shared_index_lags(gap)) {
                gap.fresh = {};
                wrote = write_shared_index(s);
                gap = attach_shared_index(s, *index);
            }
            ::close(lock);
        }
    }
    index->records = gap.covered + gap.fresh.size();
    index->fresh = tstore::IndexTables(gap.fresh);
    for (const auto& seg : s.segments) index->fresh_segments.push_back(seg.get());
    s.index.store(index, std::memory_order_release);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    VITREO_LOG(
                 "[tstore] index pid=%d segments=%zu records=%zu (private %zu)%s bytes=%lluMB "
                 "torn_tails=%llu foreign_segments=%llu ms=%lld\n",
                 static_cast<int>(::getpid()), s.segments.size(), index->records,
                 gap.fresh.size(), wrote ? " wrote the shared index" : "",
                 static_cast<unsigned long long>(dir_bytes >> 20),
                 static_cast<unsigned long long>(gap.torn),
                 static_cast<unsigned long long>(foreign), static_cast<long long>(ms));
}

bool open_segment_locked(State& s) {
    char name[96];
    std::snprintf(name, sizeof name, "/seg-%llu-%d-%08x.tss",
                  static_cast<unsigned long long>(realtime_ms()), static_cast<int>(::getpid()),
                  arc4random());
    s.seg_path = s.dir + name;
    const int fd = ::open(s.seg_path.c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    (void)::fchmod(fd, 0600);
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return false;
    }
    SegmentHeader sh{};
    std::memcpy(sh.magic, kSegmentMagic, 8);
    sh.version = kFormatVersion;
    sh.header_len = sizeof(SegmentHeader);
    std::memcpy(sh.fingerprint, s.fingerprint, 16);
    sh.producer_host_base = host_image().base;
    sh.created_ms = realtime_ms();
    sh.pid = static_cast<u32>(::getpid());
    sh.producer_build = host_build_tag32();
    sh.mac = siphash24_impl(s.mac_key, reinterpret_cast<const u8*>(&sh),
                            offsetof(SegmentHeader, mac));
    if (!write_exact(fd, &sh, sizeof sh)) {
        ::close(fd);
        return false;
    }
    s.seg_fd = fd;
    s.written += sizeof sh;
    s.seg_bytes = sizeof sh;
    s.idx_fd = create_sidecar(s.seg_path, sh.mac);
    return true;
}

/// Append the sidecar entries for @p body, just written at @p at in the open
/// segment. Past 4 GB (u32 offsets) or after a failed write the sidecar
/// stops, so it always covers a contiguous prefix; the rest is scanned.
void append_sidecar(int& idx_fd, const std::vector<u8>& body, u64 at) {
    if (idx_fd < 0) return;
    if (at + body.size() > 0xffffffffull) {
        ::close(idx_fd);
        idx_fd = -1;
        return;
    }
    std::vector<SidecarEntry> entries;
    sidecar_entries(body.data(), body.size(), at, entries);
    if (!write_exact(idx_fd, entries.data(), entries.size() * sizeof(SidecarEntry))) {
        ::close(idx_fd);
        idx_fd = -1;
    }
}

/// Write buffered records. Records offered before the index was ready are
/// dropped when the index holds a build-compatible copy; with no index yet they
/// wait, unless @p final (process end), when they are written and a later
/// compaction removes any duplicate.
void drain_unchecked_locked(State& s, bool final) {
    if (!s.unchecked.empty()) {
        const Index* index = s.index.load(std::memory_order_acquire);
        if (index != nullptr || final) {
            for (const std::vector<u8>& rec : s.unchecked) {
                RecordHeader h;
                std::memcpy(&h, rec.data(), sizeof h);
                if (index != nullptr &&
                    find_valid_record(s, *index, h.key, rec.data() + sizeof h,
                                      /*require_build_compatibility=*/true) != nullptr) {
                    tstats::note(tstats::Event::SkipDuplicate);
                    continue;
                }
                s.buffer.insert(s.buffer.end(), rec.begin(), rec.end());
            }
            s.unchecked.clear();
            s.unchecked_bytes = 0;
        }
    }
}

/// Caller holds io_mutex and mutex (process end, tests).
void flush_locked(State& s, bool final) {
    drain_unchecked_locked(s, final);
    if (s.buffer.empty() || s.producer_off.load(std::memory_order_relaxed)) {
        s.buffer.clear();
        return;
    }
    if (s.seg_fd < 0 && !open_segment_locked(s)) {
        std::fprintf(stderr, "[tstore] cannot create a segment in %s (%s); not storing\n",
                     s.dir.c_str(), std::strerror(errno));
        s.producer_off.store(true, std::memory_order_relaxed);
        s.buffer.clear();
        return;
    }
    if (!write_exact(s.seg_fd, s.buffer.data(), s.buffer.size())) {
        std::fprintf(stderr, "[tstore] segment write failed (%s); not storing\n",
                     std::strerror(errno));
        s.producer_off.store(true, std::memory_order_relaxed);
    } else {
        append_sidecar(s.idx_fd, s.buffer, s.seg_bytes);
    }
    s.written += s.buffer.size();
    s.seg_bytes += s.buffer.size();
    s.buffer.clear();
}

/// The worker's periodic flush: take the buffer under `mutex`, write it
/// after releasing it (io_mutex keeps segment writes in order).
void flush_background(State& s) {
    std::lock_guard<std::mutex> io(s.io_mutex);
    std::vector<u8> out;
    int fd = -1;
    u64 at = 0;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        drain_unchecked_locked(s, false);
        if (s.buffer.empty() || s.producer_off.load(std::memory_order_relaxed)) {
            s.buffer.clear();
            return;
        }
        if (s.seg_fd < 0 && !open_segment_locked(s)) {
            std::fprintf(stderr, "[tstore] cannot create a segment in %s (%s); not storing\n",
                         s.dir.c_str(), std::strerror(errno));
            s.producer_off.store(true, std::memory_order_relaxed);
            s.buffer.clear();
            return;
        }
        out.swap(s.buffer);
        fd = s.seg_fd;
        at = s.seg_bytes;
        s.written += out.size();
        s.seg_bytes += out.size();
    }
    if (!write_exact(fd, out.data(), out.size())) {
        std::fprintf(stderr, "[tstore] segment write failed (%s); not storing\n",
                     std::strerror(errno));
        s.producer_off.store(true, std::memory_order_relaxed);
        return;
    }
    // idx_fd is only touched under io_mutex once the segment is open.
    append_sidecar(s.idx_fd, out, at);
}

void check_poison(State& s) {
    if (s.poisoned.load(std::memory_order_relaxed)) return;
    struct stat sb{};
    if (::stat((s.dir + "/poison").c_str(), &sb) == 0) {
        s.poisoned.store(true, std::memory_order_release);
        std::fprintf(stderr,
                     "[tstore] POISONED: %s/poison exists (a shadow verification mismatch); "
                     "no stored translation is adopted or written\n",
                     s.dir.c_str());
    }
}

void worker_main(State* s) {
    if (const u32 delay = g_index_delay_ms_for_test.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    }
    // Index first: the activating compile waits for it. Eviction and
    // compaction only unlink files; segments mapped here stay readable.
    build_index(*s);
    {
        std::lock_guard<std::mutex> lock(s->index_mutex);
        s->index_done.store(true, std::memory_order_release);
    }
    s->index_cv.notify_all();
    collect_garbage(*s);
    s->gc_done.store(true, std::memory_order_release);
    for (u32 tick = 0; !s->stop.load(std::memory_order_acquire); ++tick) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (s->stop.load(std::memory_order_acquire)) break;
        flush_background(*s);
        if (tick % 10 == 9) {
            check_poison(*s);
            check_space(*s);
        }
        if (tick % 100 == 99) measure_existing(*s);
    }
}

bool activate() {
    State& s = *g_state;
    if (translation_store_mode() != TranslationStoreMode::Warm) return false;
    const HostImage& img = host_image();
    if (!img.ok) {
        std::fprintf(stderr, "[tstore] inactive: host image identity unavailable\n");
        return false;
    }
    s.root = choose_root();
    if (s.root.empty()) {
        std::fprintf(stderr,
                     "[tstore] inactive: no capsule (VITREO_IPC_SCOPE unset) and no "
                     "VITREO_TRANSLATION_STORE_DIR\n");
        return false;
    }
    if (const char* scope = std::getenv("VITREO_IPC_SCOPE"); scope != nullptr && scope[0] != '\0') {
        const std::string drives = std::string(scope) + "/drives";
        if (s.root.starts_with(drives)) {
            std::fprintf(stderr,
                         "[tstore] inactive: %s is inside the capsule's guest drives\n",
                         s.root.c_str());
            return false;
        }
    }
    {
        std::error_code ec;
        const std::filesystem::path parent = std::filesystem::path(s.root).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    }
    if (!make_private_dir(s.root) || !load_or_create_key(s)) {
        std::fprintf(stderr, "[tstore] inactive: cannot own %s\n", s.root.c_str());
        return false;
    }
    exclude_store_from_spotlight(s.root);
    std::string env_names;
    compute_fingerprint(s, env_names);
    s.dir = s.root + "/" + s.fingerprint_hex;
    if (!make_private_dir(s.dir)) {
        std::fprintf(stderr, "[tstore] inactive: cannot own %s\n", s.dir.c_str());
        return false;
    }
    s.live_fd = ::open((s.dir + "/live.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (s.live_fd < 0 || ::flock(s.live_fd, LOCK_SH) != 0) {
        std::fprintf(stderr, "[tstore] inactive: cannot lock %s/live.lock\n", s.dir.c_str());
        return false;
    }
    s.build_tag = VITREO_JIT_SOURCE_IDENTITY;
    write_build_tag(s.dir, s.build_tag);
    // The image translations of a multi-process browser, over all its process
    // types, are ~1.7M records: 2.1 GB in format 9, ~30% less since format 10.
    // Under a cap smaller than that set each activation evicts records the
    // previous run used, and they are compiled again. This cap leaves the set
    // room to grow.
    u64 cap_mb = 4096;
    if (const char* v = switches::core_jit::translation_store_max_mb.read_now();
        v != nullptr && *v) {
        char* end = nullptr;
        const unsigned long long n = std::strtoull(v, &end, 10);
        if (end != v && *end == '\0' && n > 0) cap_mb = n;
    }
    s.cap_bytes = cap_mb << 20;
    if (const char* v = switches::core_jit::translation_store_verify.read_now();
        v != nullptr && *v) {
        if (std::strcmp(v, "all") == 0) {
            s.verify_every = 1;
        } else {
            char* end = nullptr;
            const unsigned long n = std::strtoul(v, &end, 10);
            if (end != v && *end == '\0' && n >= 1 && n <= (1u << 20)) {
                s.verify_every = static_cast<u32>(n);
            } else {
                std::fprintf(stderr,
                             "[tstore] VITREO_TRANSLATION_STORE_VERIFY=%s IGNORED: expected "
                             "all or 1..1048576\n",
                             v);
            }
        }
    }
    s.compact_min = static_cast<u32>(
        switches::core_jit::translation_store_compact_min.read_now().value);
    s.index_wait_ms = static_cast<u32>(
        switches::core_jit::translation_store_index_wait_ms.read_now().value);
    check_poison(s);
    check_space(s);
    VITREO_LOG(
                 "[tstore] active pid=%d dir=%s cap=%lluMB verify=1/%u host_base=0x%llx "
                 "env=[%s]\n",
                 static_cast<int>(::getpid()), s.dir.c_str(),
                 static_cast<unsigned long long>(cap_mb), s.verify_every,
                 static_cast<unsigned long long>(img.base), env_names.c_str());
    s.stop.store(false, std::memory_order_relaxed);
    s.worker = std::thread(worker_main, &s);
    tstats::set_shutdown_hook([] { TranslationStore::flush(); });
    {
        const auto t0 = std::chrono::steady_clock::now();
        std::unique_lock<std::mutex> lock(s.index_mutex);
        const bool ready = s.index_cv.wait_for(
            lock, std::chrono::milliseconds(s.index_wait_ms),
            [&] { return s.index_done.load(std::memory_order_acquire); });
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        // Late is worth seeing; on time is status.
        if (!ready || ::vitreo::diagnostics::log_enabled()) {
            std::fprintf(stderr, "[tstore] index %s after %lld us (budget %u ms)\n",
                         ready ? "ready" : "NOT ready", static_cast<long long>(us),
                         s.index_wait_ms);
        }
    }
    return true;
}

/// Re-encode every relocation from the image at @p producer_base to the same
/// image at @p target_base (this process's slide, or a compacted segment's).
bool relocate(StoredEmission& e, u64 producer_base, u64 target_base) noexcept {
    const HostImage& img = host_image();
    for (StoredHostReloc& r : e.relocs) {
        if (r.words == 0 || r.words > 4 || r.reg > 30 ||
            static_cast<usize>(r.word) + r.words > e.words.size()) {
            return false;
        }
        u32 tmp[4];
        if (encode_mov_imm64(r.reg, r.value, tmp) != r.words ||
            std::memcmp(tmp, e.words.data() + r.word, r.words * sizeof(u32)) != 0) {
            return false;
        }
        if (r.value < producer_base || r.value - producer_base >= img.hi - img.base) {
            return false;
        }
        const u64 moved = target_base + (r.value - producer_base);
        if (encode_mov_imm64(r.reg, moved, tmp) != r.words) return false;
        std::memcpy(e.words.data() + r.word, tmp, r.words * sizeof(u32));
        r.value = moved;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Cross-build helper relocation (VITREO_TRANSLATION_STORE_XBUILD, default on)
// ---------------------------------------------------------------------------
// Without relocation a record whose words bake host helper addresses
// (emit_host_addr_imm64) can be adopted only by the build that wrote it, and
// every relink, even one that touches no JIT source and keeps this directory,
// compiles those blocks again (~9% of the records of a browser engine's
// renderer). This directory is keyed on the JIT source identity, so another
// build that opens it compiled every helper from the same sources with the
// same flags: the helper with the same exported name is the same code. Each
// producer build appends, once per helper, `<image offset> <symbol> <MAC>` to
// syms-<build>.map; a consumer of another build maps each baked address
// through that line to its own dlsym() of the name. A helper that is not
// exactly an exported symbol (dladdr start != address, or the name does not
// resolve back to it) is never entered, so its records stay same-build only.
// Lines carry a SipHash-2-4 MAC under the capsule key; an unauthenticated line
// is ignored.
// Shadow verification compares a relocated adoption with a fresh compile
// word for word, the helper addresses included.

std::string sym_map_path(const State& s, u32 build) {
    char name[40];
    std::snprintf(name, sizeof name, "/syms-%08x.map", build);
    return s.dir + name;
}

u64 sym_line_mac(const u8 key[16], u32 build, u64 offset, std::string_view name) {
    std::string m = "tstore-sym/1:";
    m += std::to_string(build);
    m += ':';
    m += std::to_string(offset);
    m += ':';
    m += name;
    return siphash24_impl(key, reinterpret_cast<const u8*>(m.data()), m.size());
}

/// The exported name of exactly @p addr in this process, or empty.
std::string exact_export_name(u64 addr) {
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void*>(addr), &info) == 0 || info.dli_sname == nullptr ||
        reinterpret_cast<u64>(info.dli_saddr) != addr) {
        return {};
    }
    if (dlsym(RTLD_DEFAULT, info.dli_sname) != reinterpret_cast<void*>(addr)) return {};
    return info.dli_sname;
}

bool xbuild_enabled() noexcept {
    return switches::core_jit::translation_store_xbuild.enabled();
}

/// Producer: enter every helper @p e bakes in this build's symbol map.
void note_helper_symbols(State& s, const StoredEmission& e) {
    if (e.relocs.empty() || !xbuild_enabled()) return;
    const HostImage& img = host_image();
    for (const StoredHostReloc& r : e.relocs) {
        {
            std::lock_guard<std::mutex> lock(s.sym_mutex);
            if (!s.sym_noted.insert(r.value).second) continue;
        }
        if (r.value < img.base || r.value >= img.hi) continue;
        const std::string name = exact_export_name(r.value);
        if (name.empty() || name.find_first_of(" \n") != std::string::npos) continue;
        const u64 offset = r.value - img.base;
        const u32 build = host_build_tag32();
        char head[64];
        std::snprintf(head, sizeof head, "%llx ", static_cast<unsigned long long>(offset));
        char tail[32];
        std::snprintf(tail, sizeof tail, " %016llx\n",
                      static_cast<unsigned long long>(sym_line_mac(s.mac_key, build, offset, name)));
        const std::string line = std::string(head) + name + tail;
        const int fd = ::open(sym_map_path(s, build).c_str(),
                              O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) continue;
        (void)write_exact(fd, reinterpret_cast<const u8*>(line.data()), line.size());
        ::close(fd);
    }
}

/// Parse producer @p build's symbol map into @p f (caller holds sym_mutex).
/// Duplicate lines (racing producers) are harmless: same offset, same name.
void load_foreign_syms(State& s, u32 build, State::ForeignSyms& f) {
    const int fd = ::open(sym_map_path(s, build).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    struct stat sb{};
    if (::fstat(fd, &sb) != 0 || sb.st_uid != ::getuid() || sb.st_size == f.parsed_size ||
        sb.st_size > (16 << 20)) {
        ::close(fd);
        return;
    }
    std::string text(static_cast<usize>(sb.st_size), '\0');
    const bool ok = read_exact(fd, reinterpret_cast<u8*>(text.data()), text.size());
    ::close(fd);
    if (!ok) return;
    f.parsed_size = sb.st_size;
    const HostImage& img = host_image();
    usize pos = 0;
    while (pos < text.size()) {
        const usize eol = text.find('\n', pos);
        if (eol == std::string::npos) break;  // a torn last line
        const std::string_view line(text.data() + pos, eol - pos);
        pos = eol + 1;
        const usize a = line.find(' ');
        const usize b = line.rfind(' ');
        if (a == std::string_view::npos || b <= a) continue;
        const std::string off_text(line.substr(0, a));
        const std::string name(line.substr(a + 1, b - a - 1));
        const std::string mac_text(line.substr(b + 1));
        char* end = nullptr;
        const u64 offset = std::strtoull(off_text.c_str(), &end, 16);
        if (end == off_text.c_str() || *end != '\0') continue;
        const u64 mac = std::strtoull(mac_text.c_str(), &end, 16);
        if (end == mac_text.c_str() || *end != '\0') continue;
        if (mac != sym_line_mac(s.mac_key, build, offset, name)) continue;
        if (f.to_own.contains(offset)) continue;
        void* own = dlsym(RTLD_DEFAULT, name.c_str());
        const u64 own_addr = reinterpret_cast<u64>(own);
        if (own == nullptr || own_addr < img.lo || own_addr >= img.hi) continue;
        if (exact_export_name(own_addr) != name) continue;
        f.to_own.emplace(offset, own_addr);
    }
}

/// Rewrite @p e's helper addresses, baked by producer build @p build loaded
/// at @p producer_base, to this build's copies of the same symbols.
bool relocate_across_builds(State& s, StoredEmission& e, u32 build, u64 producer_base) {
    if (!xbuild_enabled()) return false;
    const HostImage& img = host_image();
    std::lock_guard<std::mutex> lock(s.sym_mutex);
    State::ForeignSyms& f = s.foreign_syms[build];
    for (StoredHostReloc& r : e.relocs) {
        if (r.words == 0 || r.words > 4 || r.reg > 30 ||
            static_cast<usize>(r.word) + r.words > e.words.size()) {
            return false;
        }
        u32 tmp[4];
        if (encode_mov_imm64(r.reg, r.value, tmp) != r.words ||
            std::memcmp(tmp, e.words.data() + r.word, r.words * sizeof(u32)) != 0) {
            return false;
        }
        if (r.value < producer_base || r.value - producer_base >= img.hi - img.base) {
            return false;
        }
        const u64 offset = r.value - producer_base;
        auto it = f.to_own.find(offset);
        if (it == f.to_own.end()) {
            load_foreign_syms(s, build, f);
            it = f.to_own.find(offset);
            if (it == f.to_own.end()) return false;
        }
        if (encode_mov_imm64(r.reg, it->second, tmp) != r.words) return false;
        std::memcpy(e.words.data() + r.word, tmp, r.words * sizeof(u32));
        r.value = it->second;
    }
    return true;
}

/// A MOVZ/MOVN X run starting at @p i: its register, value and length.
bool mov_run_at(const std::vector<u32>& w, usize i, u8& reg, u64& value, usize& len) noexcept {
    const u32 first = w[i];
    const bool movz = (first & 0xFF800000u) == 0xD2800000u;
    const bool movn = (first & 0xFF800000u) == 0x92800000u;
    if (!movz && !movn) return false;
    reg = static_cast<u8>(first & 31u);
    const u32 shift = ((first >> 21) & 3u) * 16u;
    const u64 imm = static_cast<u64>((first >> 5) & 0xFFFFu) << shift;
    value = movz ? imm : ~imm;
    usize j = i + 1;
    while (j < w.size() && (w[j] & 0xFF800000u) == 0xF2800000u && (w[j] & 31u) == reg) {
        const u32 s = ((w[j] >> 21) & 3u) * 16u;
        value = (value & ~(u64{0xFFFF} << s)) |
                (static_cast<u64>((w[j] >> 5) & 0xFFFFu) << s);
        ++j;
    }
    len = j - i;
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// StoredEmission
// ---------------------------------------------------------------------------

void StoredEmission::clear() noexcept {
    words.clear();
    insn_arm_pos.clear();
    insn_arm_end.clear();
    insn_rips.clear();
    insn_flag_recovery.clear();
    insn_rsp_undo.clear();
    stencil_flag_recovery.clear();
    lean_ranges.clear();
    cold_lazy.clear();
    links.clear();
    relocs.clear();
    process_stubs = 0;
    mem_helpers.clear();
    parts.clear();
    hot_end_pos = link_entry_pos = call_entry_pos = insn_pos_count = 0;
    raise_entry_plain_pos = 0;
    raise_entry_restore_pos.fill(0);
    pin_arm.fill(0);
    pin_layout = 0;
    native_insns = 0;
    terminal_opcode = 0;
    stack_entry_load_proof = false;
    instruction_count = 0;
    ends_with_branch = false;
}

namespace {

// Every struct serialized field by field: a new field fails these asserts
// until it is added to put/get and to the equality below.
static_assert(sizeof(JitFlagRecovery) == 32, "serialize the new JitFlagRecovery field");
static_assert(sizeof(StencilFlagRecovery) == 64, "serialize the new StencilFlagRecovery field");
static_assert(sizeof(JitCompileMemo::DirectLinkMeta) == 16, "serialize the new DirectLinkMeta field");
static_assert(sizeof(StoredEmission::LeanRange) == 24);
static_assert(sizeof(StoredEmission::ColdLazy) == 48);
static_assert(sizeof(StoredMemHelper) == 8, "serialize the new StoredMemHelper field");

bool flag_recovery_equal(const JitFlagRecovery& a, const JitFlagRecovery& b) noexcept {
    return a.flag_op == b.flag_op && a.src_reg == b.src_reg && a.dst_reg == b.dst_reg &&
           a.width == b.width && a.mode == b.mode && a.src_imm == b.src_imm &&
           a.dst_imm == b.dst_imm && a.rsp_undo == b.rsp_undo &&
           a.xmm_in_v == b.xmm_in_v;
}

bool stencil_recovery_equal(const StencilFlagRecovery& a, const StencilFlagRecovery& b) noexcept {
    return a.flag_op == b.flag_op && a.recompute_dst == b.recompute_dst &&
           a.src_is_imm == b.src_is_imm && a.src_reg == b.src_reg && a.src_imm == b.src_imm &&
           a.dst_is_imm == b.dst_is_imm && a.dst_reg == b.dst_reg && a.dst_imm == b.dst_imm &&
           a.def_rip == b.def_rip && a.first_rip == b.first_rip && a.last_rip == b.last_rip &&
           a.width == b.width && a.merge_cf == b.merge_cf &&
           a.loop_carried == b.loop_carried && a.carry_op == b.carry_op &&
           a.carry_width == b.carry_width && a.carry_dst == b.carry_dst &&
           a.carry_recompute == b.carry_recompute;
}

// Payload integers are LEB128 (signed ones zigzag-mapped first): almost
// every field is a small position, register or count, and fixed-width fields
// were half of every record (format 10). Code words stay raw u32s.
struct Writer {
    std::vector<u8>& out;
    void put_varint(u64 v) {
        while (v >= 0x80) {
            out.push_back(static_cast<u8>(v | 0x80));
            v >>= 7;
        }
        out.push_back(static_cast<u8>(v));
    }
    template <typename T>
    void put(T v) {
        static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>);
        if constexpr (std::is_signed_v<T>) {
            const i64 x = static_cast<i64>(v);
            put_varint((static_cast<u64>(x) << 1) ^ static_cast<u64>(x >> 63));
        } else {
            put_varint(static_cast<u64>(v));
        }
    }
    void put_bool(bool v) { out.push_back(v ? 1 : 0); }
    void put_words(const std::vector<u32>& words) {
        const usize at = out.size();
        out.resize(at + words.size() * sizeof(u32));
        if (!words.empty()) std::memcpy(out.data() + at, words.data(), words.size() * sizeof(u32));
    }
};

void put_recovery(Writer& w, const JitFlagRecovery& f) {
    w.put(f.flag_op);
    w.put(f.src_reg);
    w.put(f.dst_reg);
    w.put(f.width);
    w.put(f.mode);
    w.put(f.src_imm);
    w.put(f.dst_imm);
    w.put(f.rsp_undo);
    w.put(f.xmm_in_v);
}

// Generate the common recovery record from the same schema we write.
// Only an exact byte match can skip the individual varint checks.
const std::vector<u8>& empty_recovery() {
    static const auto bytes = [] {
        std::vector<u8> result;
        Writer writer{result};
        put_recovery(writer, JitFlagRecovery{});
        return result;
    }();
    return bytes;
}

struct Reader {
    const u8* p;
    const u8* end;
    bool ok{true};
    u64 get_varint() {
        u64 v = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            if (p == end) break;
            const u8 b = *p++;
            if (shift == 63 && b > 1) break;  // more than 64 bits
            v |= static_cast<u64>(b & 0x7F) << shift;
            if ((b & 0x80) == 0) return v;
        }
        ok = false;
        return 0;
    }
    template <typename T>
    T get() {
        static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>);
        const u64 raw = get_varint();
        if constexpr (std::is_signed_v<T>) {
            const i64 x = static_cast<i64>(raw >> 1) ^ -static_cast<i64>(raw & 1);
            if (x < static_cast<i64>(std::numeric_limits<T>::min()) ||
                x > static_cast<i64>(std::numeric_limits<T>::max())) {
                ok = false;
                return T{};
            }
            return static_cast<T>(x);
        } else {
            if (raw > static_cast<u64>(std::numeric_limits<T>::max())) {
                ok = false;
                return T{};
            }
            return static_cast<T>(raw);
        }
    }
    bool get_bool() {
        if (p == end) {
            ok = false;
            return false;
        }
        const u8 v = *p++;
        if (v > 1) ok = false;
        return v != 0;
    }
    void get_words(std::vector<u32>& words, usize n) {
        if (static_cast<usize>(end - p) / sizeof(u32) < n) {
            ok = false;
            words.clear();
            return;
        }
        words.resize(n);
        if (n != 0) std::memcpy(words.data(), p, n * sizeof(u32));
        p += n * sizeof(u32);
    }
    u32 count(usize max) {
        const u32 n = get<u32>();
        if (n > max) ok = false;
        return ok ? n : 0;
    }
};

constexpr usize kMaxWords = 1u << 16;
constexpr usize kMaxInsnSites = 4096;
constexpr usize kMaxSmall = 1u << 14;
constexpr usize kMaxParts = 64;
/// In a part's size word: a digest follows, not the bytes.
constexpr u32 kPartDigest = 1u << 31;

}  // namespace

void encode_stored_emission(const StoredEmission& e, std::vector<u8>& out) {
    Writer w{out};
    w.put<u32>(static_cast<u32>(e.words.size()));
    w.put_words(e.words);
    w.put(e.hot_end_pos);
    w.put(e.link_entry_pos);
    w.put(e.call_entry_pos);
    w.put(e.insn_pos_count);
    for (u32 i = 0; i < e.insn_pos_count; ++i) {
        w.put(e.insn_arm_pos[i]);
        w.put(e.insn_arm_end[i]);
        // Each RIP as its distance from the previous one (wrapping).
        w.put<u64>(e.insn_rips[i] - (i == 0 ? 0 : e.insn_rips[i - 1]));
        const JitFlagRecovery& f = e.insn_flag_recovery[i];
        put_recovery(w, f);
        w.put(e.insn_rsp_undo[i]);
    }
    w.put<u32>(static_cast<u32>(e.stencil_flag_recovery.size()));
    for (const StencilFlagRecovery& p : e.stencil_flag_recovery) {
        w.put(p.flag_op);
        w.put_bool(p.recompute_dst);
        w.put_bool(p.src_is_imm);
        w.put(p.src_reg);
        w.put(p.src_imm);
        w.put_bool(p.dst_is_imm);
        w.put(p.dst_reg);
        w.put(p.dst_imm);
        w.put(p.def_rip);
        w.put(p.first_rip);
        w.put(p.last_rip);
        w.put(p.width);
        w.put_bool(p.merge_cf);
        w.put_bool(p.loop_carried);
        w.put(p.carry_op);
        w.put(p.carry_width);
        w.put(p.carry_dst);
        w.put_bool(p.carry_recompute);
    }
    w.put<u32>(static_cast<u32>(e.lean_ranges.size()));
    for (const auto& r : e.lean_ranges) {
        w.put(r.begin);
        w.put(r.end);
        w.put(r.owner);
    }
    w.put<u32>(static_cast<u32>(e.cold_lazy.size()));
    for (const auto& c : e.cold_lazy) {
        w.put(c.slot_pos);
        w.put(c.return_pos);
        w.put(c.mixed_pos);
        w.put(c.guard_pos);
        w.put(c.raise_kind);
        w.put(c.packed);
        w.put(c.config);
    }
    w.put(e.raise_entry_plain_pos);
    for (u64 v : e.raise_entry_restore_pos) w.put(v);
    w.put<u32>(static_cast<u32>(e.links.size()));
    for (const auto& l : e.links) {
        w.put(l.patch_offset);
        w.put(l.gen_offset);
        w.put(l.target);
    }
    for (u8 v : e.pin_arm) w.put(v);
    w.put(e.pin_layout);
    w.put(e.native_insns);
    w.put(e.terminal_opcode);
    w.put_bool(e.stack_entry_load_proof);
    w.put(e.instruction_count);
    w.put_bool(e.ends_with_branch);
    w.put<u32>(static_cast<u32>(e.relocs.size()));
    for (const auto& r : e.relocs) {
        w.put(r.word);
        w.put(r.words);
        w.put(r.reg);
        w.put(r.value);
    }
    w.put(e.process_stubs);
    w.put<u32>(static_cast<u32>(e.mem_helpers.size()));
    for (const auto& m : e.mem_helpers) {
        w.put(m.helper_off);
        w.put(m.width);
        w.put(m.is_store);
    }
    // Last, and absent from most records.
    if (e.parts.empty()) return;
    w.put<u32>(static_cast<u32>(e.parts.size()));
    for (const auto& part : e.parts) {
        w.put(part.start);
        w.put(part.first_word);
        w.put(part.stub);
        w.put<u32>(part.size | (part.digest ? kPartDigest : 0u));
        out.insert(out.end(), part.bytes.begin(), part.bytes.end());
    }
}

bool decode_stored_emission(const u8* data, usize size, StoredEmission& e) {
    e.clear();
    Reader r{data, data + size};
    const u32 nwords = r.count(kMaxWords);
    if (r.ok) r.get_words(e.words, nwords);
    e.hot_end_pos = r.get<u32>();
    e.link_entry_pos = r.get<u32>();
    e.call_entry_pos = r.get<u32>();
    e.insn_pos_count = r.count(kMaxInsnSites);
    const u32 n = e.insn_pos_count;
    e.insn_arm_pos.resize(n);
    e.insn_arm_end.resize(n);
    e.insn_rips.resize(n);
    e.insn_flag_recovery.resize(n);
    e.insn_rsp_undo.resize(n);
    const auto& empty = empty_recovery();
    for (u32 i = 0; i < n && r.ok; ++i) {
        e.insn_arm_pos[i] = r.get<u32>();
        e.insn_arm_end[i] = r.get<u32>();
        e.insn_rips[i] = r.get<u64>() + (i == 0 ? 0 : e.insn_rips[i - 1]);
        JitFlagRecovery& f = e.insn_flag_recovery[i];
        if (static_cast<usize>(r.end - r.p) >= empty.size() &&
            std::memcmp(r.p, empty.data(), empty.size()) == 0) {
            r.p += empty.size();  // clear and resize already default-constructed f
        } else {
            f.flag_op = r.get<u8>();
            f.src_reg = r.get<u8>();
            f.dst_reg = r.get<u8>();
            f.width = r.get<u8>();
            f.mode = r.get<u8>();
            f.src_imm = r.get<u64>();
            f.dst_imm = r.get<u64>();
            f.rsp_undo = r.get<i8>();
            f.xmm_in_v = r.get<u16>();
        }
        e.insn_rsp_undo[i] = r.get<i8>();
    }
    const u32 nplans = r.count(kMaxSmall);
    e.stencil_flag_recovery.resize(nplans);
    for (u32 i = 0; i < nplans && r.ok; ++i) {
        StencilFlagRecovery& p = e.stencil_flag_recovery[i];
        p.flag_op = r.get<u8>();
        p.recompute_dst = r.get_bool();
        p.src_is_imm = r.get_bool();
        p.src_reg = r.get<u8>();
        p.src_imm = r.get<u64>();
        p.dst_is_imm = r.get_bool();
        p.dst_reg = r.get<u8>();
        p.dst_imm = r.get<u64>();
        p.def_rip = r.get<u64>();
        p.first_rip = r.get<u64>();
        p.last_rip = r.get<u64>();
        p.width = r.get<u8>();
        p.merge_cf = r.get_bool();
        p.loop_carried = r.get_bool();
        p.carry_op = r.get<u8>();
        p.carry_width = r.get<u8>();
        p.carry_dst = r.get<u8>();
        p.carry_recompute = r.get_bool();
    }
    const u32 nlean = r.count(kMaxSmall);
    e.lean_ranges.resize(nlean);
    for (u32 i = 0; i < nlean && r.ok; ++i) {
        e.lean_ranges[i].begin = r.get<u64>();
        e.lean_ranges[i].end = r.get<u64>();
        e.lean_ranges[i].owner = r.get<u32>();
    }
    const u32 nlazy = r.count(kMaxSmall);
    e.cold_lazy.resize(nlazy);
    for (u32 i = 0; i < nlazy && r.ok; ++i) {
        auto& c = e.cold_lazy[i];
        c.slot_pos = r.get<u64>();
        c.return_pos = r.get<u64>();
        c.mixed_pos = r.get<u64>();
        c.guard_pos = r.get<u64>();
        c.raise_kind = r.get<u8>();
        c.packed = r.get<u32>();
        c.config = r.get<u32>();
    }
    e.raise_entry_plain_pos = r.get<u64>();
    for (u64& v : e.raise_entry_restore_pos) v = r.get<u64>();
    const u32 nlinks = r.count(kMaxSmall);
    e.links.resize(nlinks);
    for (u32 i = 0; i < nlinks && r.ok; ++i) {
        e.links[i].patch_offset = r.get<u32>();
        e.links[i].gen_offset = r.get<u32>();
        e.links[i].target = r.get<u64>();
    }
    for (u8& v : e.pin_arm) v = r.get<u8>();
    e.pin_layout = r.get<u64>();
    e.native_insns = r.get<u32>();
    e.terminal_opcode = r.get<u16>();
    e.stack_entry_load_proof = r.get_bool();
    e.instruction_count = r.get<u32>();
    e.ends_with_branch = r.get_bool();
    const u32 nrelocs = r.count(kMaxSmall);
    e.relocs.resize(nrelocs);
    for (u32 i = 0; i < nrelocs && r.ok; ++i) {
        e.relocs[i].word = r.get<u32>();
        e.relocs[i].words = r.get<u8>();
        e.relocs[i].reg = r.get<u8>();
        e.relocs[i].value = r.get<u64>();
    }
    e.process_stubs = r.get<u32>();
    const u32 nhelpers = r.count(kMaxSmall);
    e.mem_helpers.resize(nhelpers);
    for (u32 i = 0; i < nhelpers && r.ok; ++i) {
        e.mem_helpers[i].helper_off = r.get<u32>();
        e.mem_helpers[i].width = r.get<u8>();
        e.mem_helpers[i].is_store = r.get<u8>();
    }
    if (r.ok && r.p != r.end) {
        const u32 nparts = r.count(kMaxParts);
        if (nparts == 0) return false;
        e.parts.resize(nparts);
        for (u32 i = 0; i < nparts && r.ok; ++i) {
            StoredPart& part = e.parts[i];
            part.start = r.get<u64>();
            part.first_word = r.get<u32>();
            part.stub = r.get<u32>();
            const u32 size = r.get<u32>();
            part.size = size & ~kPartDigest;
            part.digest = (size & kPartDigest) != 0;
            const usize held = part.digest ? sizeof(GuestCodeDigest) : usize{part.size};
            if (!r.ok || part.size == 0 || static_cast<usize>(r.end - r.p) < held) return false;
            part.bytes.assign(r.p, r.p + held);
            r.p += held;
        }
    }
    return r.ok && r.p == r.end;
}

GuestCodeDigest guest_code_digest(const u8* bytes, usize size) noexcept {
    static_assert(sizeof(GuestCodeDigest) == CC_SHA256_DIGEST_LENGTH);
    GuestCodeDigest out;
    CC_SHA256(bytes, static_cast<CC_LONG>(size), out.data());
    return out;
}

bool stored_parts_match(const StoredEmission& a, const StoredEmission& b) noexcept {
    return std::equal(a.parts.begin(), a.parts.end(), b.parts.begin(), b.parts.end(),
                      [](const StoredPart& x, const StoredPart& y) {
                          return x.start == y.start && x.size == y.size &&
                                 x.digest == y.digest && x.bytes == y.bytes;
                      });
}

const char* stored_emission_difference(const StoredEmission& a, const StoredEmission& b) noexcept {
    if (a.words != b.words) return "words";
    if (a.hot_end_pos != b.hot_end_pos) return "hot_end_pos";
    if (a.link_entry_pos != b.link_entry_pos) return "link_entry_pos";
    if (a.call_entry_pos != b.call_entry_pos) return "call_entry_pos";
    if (a.insn_pos_count != b.insn_pos_count) return "insn_pos_count";
    if (a.insn_arm_pos != b.insn_arm_pos) return "insn_arm_pos";
    if (a.insn_arm_end != b.insn_arm_end) return "insn_arm_end";
    if (a.insn_rips != b.insn_rips) return "insn_rips";
    if (a.insn_rsp_undo != b.insn_rsp_undo) return "insn_rsp_undo";
    if (a.lean_ranges != b.lean_ranges) return "lean_ranges";
    if (a.cold_lazy != b.cold_lazy) return "cold_lazy";
    if (a.raise_entry_plain_pos != b.raise_entry_plain_pos) return "raise_entry_plain_pos";
    if (a.raise_entry_restore_pos != b.raise_entry_restore_pos) return "raise_entry_restore_pos";
    if (a.pin_arm != b.pin_arm) return "pin_arm";
    if (a.pin_layout != b.pin_layout) return "pin_layout";
    if (a.native_insns != b.native_insns) return "native_insns";
    if (a.terminal_opcode != b.terminal_opcode) return "terminal_opcode";
    if (a.stack_entry_load_proof != b.stack_entry_load_proof) return "stack_entry_load_proof";
    if (a.instruction_count != b.instruction_count) return "instruction_count";
    if (a.ends_with_branch != b.ends_with_branch) return "ends_with_branch";
    if (a.relocs != b.relocs) return "relocs";
    if (a.process_stubs != b.process_stubs) return "process_stubs";
    if (a.mem_helpers != b.mem_helpers) return "mem_helpers";
    if (a.parts != b.parts) return "parts";
    if (a.insn_flag_recovery.size() != b.insn_flag_recovery.size()) return "insn_flag_recovery";
    if (a.stencil_flag_recovery.size() != b.stencil_flag_recovery.size()) return "stencil_flag_recovery";
    if (a.links.size() != b.links.size()) return "links";
    for (usize i = 0; i < a.insn_flag_recovery.size(); ++i) {
        if (!flag_recovery_equal(a.insn_flag_recovery[i], b.insn_flag_recovery[i])) {
            return "insn_flag_recovery";
        }
    }
    for (usize i = 0; i < a.stencil_flag_recovery.size(); ++i) {
        if (!stencil_recovery_equal(a.stencil_flag_recovery[i], b.stencil_flag_recovery[i])) {
            return "stencil_flag_recovery";
        }
    }
    for (usize i = 0; i < a.links.size(); ++i) {
        if (a.links[i].patch_offset != b.links[i].patch_offset ||
            a.links[i].gen_offset != b.links[i].gen_offset ||
            a.links[i].target != b.links[i].target) {
            return "links";
        }
    }
    return nullptr;
}

bool stored_emission_well_formed(const StoredEmission& e) noexcept {
    constexpr u64 npos = ~u64{0};
    const usize n = e.words.size();
    const u64 bytes = static_cast<u64>(n) * sizeof(u32);
    if (n == 0 || e.hot_end_pos > n || e.link_entry_pos >= n) return false;
    if (e.call_entry_pos != ~u32{0} && e.call_entry_pos >= n) return false;
    if (e.insn_pos_count > 192 || e.insn_arm_pos.size() != e.insn_pos_count ||
        e.insn_arm_end.size() != e.insn_pos_count || e.insn_rips.size() != e.insn_pos_count ||
        e.insn_flag_recovery.size() != e.insn_pos_count ||
        e.insn_rsp_undo.size() != e.insn_pos_count) {
        return false;
    }
    for (u32 i = 0; i < e.insn_pos_count; ++i) {
        if (e.insn_arm_pos[i] > n || e.insn_arm_end[i] > n) return false;
    }
    for (const auto& r : e.lean_ranges) {
        if (r.begin > n || r.end > n || r.owner >= e.insn_pos_count) return false;
    }
    for (const auto& c : e.cold_lazy) {
        // The record occupies the four words after the slot.
        if (c.slot_pos + 5 > n || c.return_pos >= n || c.guard_pos >= n ||
            (c.mixed_pos != npos && c.mixed_pos >= n)) {
            return false;
        }
        const u64 raise = c.raise_kind == 0xFF ? e.raise_entry_plain_pos
                          : c.raise_kind < 5   ? e.raise_entry_restore_pos[c.raise_kind]
                                               : npos;
        if (raise == npos || raise >= n) return false;
    }
    for (const auto& l : e.links) {
        if (l.patch_offset % 4 != 0 || l.gen_offset % 4 != 0 || l.patch_offset >= bytes ||
            l.gen_offset >= bytes) {
            return false;
        }
    }
    for (const auto& r : e.relocs) {
        if (r.words == 0 || r.words > 4 || static_cast<u64>(r.word) + r.words > n) return false;
    }
    if ((e.process_stubs & ~stored_stub::kAll) != 0) return false;
    for (const auto& m : e.mem_helpers) {
        if ((m.width != 1 && m.width != 2 && m.width != 4 && m.width != 8) || m.is_store > 1) {
            return false;
        }
    }
    for (const auto& part : e.parts) {
        if (part.first_word >= n || part.stub >= n || part.size == 0 ||
            (part.size & kPartDigest) != 0 ||
            part.bytes.size() != (part.digest ? sizeof(GuestCodeDigest) : usize{part.size})) {
            return false;
        }
    }
    return true;
}

u32 encode_mov_imm64(u8 reg, u64 v, u32 out[4]) noexcept {
    // Arm ARM C6.2: MOVZ (sf=1) 0xD2800000, MOVN (sf=1) 0x92800000, MOVK
    // (sf=1) 0xF2800000; hw in bits 22:21, imm16 in bits 20:5, Rd in 4:0.
    const auto movz = [](u8 rd, u16 imm, u32 shift) {
        return 0xD2800000u | ((shift / 16) << 21) | (static_cast<u32>(imm) << 5) | rd;
    };
    const auto movn = [](u8 rd, u16 imm, u32 shift) {
        return 0x92800000u | ((shift / 16) << 21) | (static_cast<u32>(imm) << 5) | rd;
    };
    const auto movk = [](u8 rd, u16 imm, u32 shift) {
        return 0xF2800000u | ((shift / 16) << 21) | (static_cast<u32>(imm) << 5) | rd;
    };
    unsigned zero_lanes = 0, ones_lanes = 0;
    for (u32 shift = 0; shift < 64; shift += 16) {
        const u16 lane = static_cast<u16>(v >> shift);
        zero_lanes += lane == 0;
        ones_lanes += lane == 0xffff;
    }
    const bool inverted = ones_lanes > zero_lanes;
    const u16 fill = inverted ? u16{0xffff} : u16{0};
    u32 count = 0;
    for (u32 shift = 0; shift < 64; shift += 16) {
        const u16 lane = static_cast<u16>(v >> shift);
        if (lane == fill) continue;
        if (count != 0) {
            out[count++] = movk(reg, lane, shift);
        } else {
            out[count++] = inverted ? movn(reg, static_cast<u16>(~lane), shift)
                                    : movz(reg, lane, shift);
        }
    }
    if (count == 0) out[count++] = inverted ? movn(reg, 0, 0) : movz(reg, 0, 0);
    return count;
}

// ---------------------------------------------------------------------------
// Compaction
// ---------------------------------------------------------------------------

namespace {

struct CompactSource {
    std::string path;
    int fd{-1};
    const u8* base{nullptr};
    usize size{0};
    i64 mtime{0};
};

/// Write @p body (records) as a new segment of this process's host base:
/// a locked temporary, fsync, then rename into the segment namespace so a
/// reader never sees a partial segment.
bool write_compacted_segment(State& s, const std::vector<u8>& body) {
    char name[96];
    std::snprintf(name, sizeof name, "/compact-%d-%08x.tmp", static_cast<int>(::getpid()),
                  arc4random());
    const std::string tmp = s.dir + name;
    const int fd =
        ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool ok = ::flock(fd, LOCK_EX | LOCK_NB) == 0;
    SegmentHeader sh{};
    std::memcpy(sh.magic, kSegmentMagic, 8);
    sh.version = kFormatVersion;
    sh.header_len = sizeof(SegmentHeader);
    std::memcpy(sh.fingerprint, s.fingerprint, 16);
    sh.producer_host_base = host_image().base;
    sh.created_ms = realtime_ms();
    sh.pid = static_cast<u32>(::getpid());
    sh.producer_build = host_build_tag32();
    sh.mac = siphash24_impl(s.mac_key, reinterpret_cast<const u8*>(&sh),
                            offsetof(SegmentHeader, mac));
    ok = ok && write_exact(fd, &sh, sizeof sh) && write_exact(fd, body.data(), body.size()) &&
         ::fsync(fd) == 0;
    std::snprintf(name, sizeof name, "/seg-%llu-%d-%08x.tss",
                  static_cast<unsigned long long>(realtime_ms()), static_cast<int>(::getpid()),
                  arc4random());
    const std::string final_path = s.dir + name;
    ok = ok && ::rename(tmp.c_str(), final_path.c_str()) == 0;
    if (!ok) ::unlink(tmp.c_str());
    ::close(fd);
    if (ok) {
        // A crash before this leaves a segment without a sidecar: scanned.
        int idx = create_sidecar(final_path, sh.mac);
        append_sidecar(idx, body, sizeof(SegmentHeader));
        if (idx >= 0) ::close(idx);
    }
    return ok;
}

}  // namespace

namespace {

/// Merge the dead segments smaller than kCompactFullBytes into as few
/// segments as possible, one copy of each (key, guest bytes): every record
/// re-authenticated and re-checked as lookup would, relocated to this
/// process's host base (a segment has one producer base), and re-MACed.
/// Runs under gc.lock; a source is only read and unlinked while this process
/// holds its flock, which a live writer never releases.
void compact_segments(State& s) {
    std::string own;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        own = s.seg_path;
    }
    std::vector<CompactSource> sources;
    for (DirEntryInfo& e : list_dir(s.dir)) {
        if (e.is_dir || !is_segment_name(e.name) || e.path == own ||
            e.size >= kCompactFullBytes || e.size < sizeof(SegmentHeader)) {
            continue;
        }
        const int fd = ::open(e.path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) continue;
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            ::close(fd);
            continue;
        }
        sources.push_back(CompactSource{std::move(e.path), fd, nullptr, 0, e.mtime});
    }
    const auto release = [&] {
        for (CompactSource& src : sources) {
            if (src.base != nullptr) ::munmap(const_cast<u8*>(src.base), src.size);
            ::close(src.fd);
        }
    };
    if (sources.size() < s.compact_min) {
        release();
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::sort(sources.begin(), sources.end(),
              [](const CompactSource& a, const CompactSource& b) { return a.mtime < b.mtime; });
    const HostImage& img = host_image();
    std::unordered_map<u64, std::vector<const u8*>> kept;  // tag -> source records
    std::vector<u8> body;
    std::vector<u8> payload;
    StoredEmission e;
    u64 records = 0, duplicates = 0, dropped = 0, outputs = 0;
    bool ok = true;
    std::vector<const CompactSource*> merged;
    for (CompactSource& src : sources) {
        struct stat sb{};
        if (::fstat(src.fd, &sb) != 0 || sb.st_size < static_cast<off_t>(sizeof(SegmentHeader))) {
            continue;
        }
        src.size = static_cast<usize>(sb.st_size);
        void* map = ::mmap(::vitreo::platform::host_bulk_mapping_hint(), src.size, PROT_READ,
                           MAP_SHARED, src.fd, 0);
        if (map == MAP_FAILED) continue;
        src.base = static_cast<const u8*>(map);
        SegmentHeader sh;
        std::memcpy(&sh, src.base, sizeof sh);
        if (std::memcmp(sh.magic, kSegmentMagic, 8) != 0 || sh.version != kFormatVersion ||
            sh.header_len != sizeof(SegmentHeader) ||
            std::memcmp(sh.fingerprint, s.fingerprint, 16) != 0 ||
            sh.mac != siphash24_impl(s.mac_key, src.base, offsetof(SegmentHeader, mac))) {
            continue;  // not ours to rewrite: left in place
        }
        merged.push_back(&src);
        usize off = sizeof(SegmentHeader);
        while (off + sizeof(RecordHeader) <= src.size) {
            const u8* rec = src.base + off;
            RecordHeader h;
            std::memcpy(&h, rec, sizeof h);
            const usize need =
                sizeof(RecordHeader) + pad8(h.key.code_size()) + pad8(h.payload_len);
            if (h.magic != kRecordMagic || h.total_len != need || h.total_len > kMaxRecordBytes ||
                off + h.total_len > src.size || h.header_check != record_header_check(h) ||
                h.tag != key_tag(h.key)) {
                break;  // torn tail
            }
            off += h.total_len;
            ++records;
            const u8* bytes = rec + sizeof(RecordHeader);
            if (h.mac != siphash24_impl(s.mac_key, rec + 16, h.total_len - 16)) {
                ++dropped;
                continue;
            }
            std::vector<const u8*>& same_tag = kept[h.tag];
            const bool dup = std::any_of(same_tag.begin(), same_tag.end(), [&](const u8* k) {
                RecordHeader kh;
                std::memcpy(&kh, k, sizeof kh);
                return std::memcmp(&kh.key, &h.key, sizeof h.key) == 0 &&
                       std::memcmp(k + sizeof(RecordHeader), bytes, h.key.code_size()) == 0;
            });
            if (dup) {
                ++duplicates;
                continue;
            }
            if (!decode_stored_emission(bytes + pad8(h.key.code_size()), h.payload_len, e) ||
                !stored_emission_well_formed(e) ||
                (!e.relocs.empty() && sh.producer_build != host_build_tag32()) ||
                !relocate(e, sh.producer_host_base, img.base)) {
                ++dropped;
                continue;
            }
            same_tag.push_back(rec);
            payload.clear();
            encode_stored_emission(e, payload);
            append_record(s.mac_key, h.key, bytes, payload, body);
            // A full output is never merged again.
            if (body.size() + sizeof(SegmentHeader) >= kCompactFullBytes) {
                ok = ok && write_compacted_segment(s, body);
                ++outputs;
                body.clear();
            }
        }
    }
    if (ok && !body.empty()) {
        ok = write_compacted_segment(s, body);
        ++outputs;
    }
    // Only after every output is in place: a crash before this leaves
    // duplicates, which the next compaction removes, never a lost record.
    if (ok) {
        for (const CompactSource* src : merged) unlink_segment(src->path);
    }
    release();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    VITREO_LOG(
                 "[tstore] compacted %zu segments into %llu: records=%llu duplicates=%llu "
                 "dropped=%llu%s ms=%lld\n",
                 merged.size(), static_cast<unsigned long long>(outputs),
                 static_cast<unsigned long long>(records),
                 static_cast<unsigned long long>(duplicates),
                 static_cast<unsigned long long>(dropped), ok ? "" : " (FAILED, sources kept)",
                 static_cast<long long>(ms));
}

}  // namespace

// ---------------------------------------------------------------------------
// TranslationStore
// ---------------------------------------------------------------------------

bool TranslationStore::active() noexcept {
    int a = g_active.load(std::memory_order_acquire);
    if (a >= 0) return a == 1;
    std::lock_guard<std::mutex> lock(g_activation_mutex);
    a = g_active.load(std::memory_order_acquire);
    if (a < 0) {
        a = activate() ? 1 : 0;
        g_active.store(a, std::memory_order_release);
    }
    return a == 1;
}

bool TranslationStore::producing() noexcept {
    if (!active()) return false;
    State& s = *g_state;
    if (s.producer_off.load(std::memory_order_relaxed) ||
        s.poisoned.load(std::memory_order_relaxed)) {
        return false;
    }
    return true;
}

bool TranslationStore::lookup(const StoredKey& key, const u8* guest_code,
                              StoredEmission& out, bool& verify, bool force_verify) {
    verify = false;
    State& s = *g_state;
    tstats::note(tstats::Event::Lookup);
    if (s.poisoned.load(std::memory_order_acquire)) return false;
    const Index* index = s.index.load(std::memory_order_acquire);
    if (index == nullptr) {
        tstats::note(tstats::Event::MissIndexNotReady);
        return false;
    }
    const bool hit = index->for_tag(key_tag(key), [&](const Segment& seg, const u8* rec) {
        if (!record_in_bounds(rec, seg.base, seg.size)) {
            tstats::note(tstats::Event::RejectMac);
            return false;
        }
        RecordHeader h;
        std::memcpy(&h, rec, sizeof h);
        if (std::memcmp(&h.key, &key, sizeof key) != 0) return false;
        if (h.mac != siphash24_impl(s.mac_key, rec + 16, h.total_len - 16)) {
            tstats::note(tstats::Event::RejectMac);
            return false;
        }
        const u8* bytes = rec + sizeof(RecordHeader);
        if (std::memcmp(bytes, guest_code, key.code_size()) != 0) {
            tstats::note(tstats::Event::RejectBytes);
            return false;
        }
        const u8* payload = bytes + pad8(key.code_size());
        if (!decode_stored_emission(payload, h.payload_len, out)) {
            tstats::note(tstats::Event::RejectDecode);
            return false;
        }
        if (!stored_emission_well_formed(out)) {
            tstats::note(tstats::Event::RejectShape);
            return false;
        }
        // Host addresses are only meaningful to the build that baked them;
        // another build of the same JIT sources maps them by symbol name.
        const bool foreign =
            !out.relocs.empty() && seg.producer_build != host_build_tag32();
        if (foreign ? !relocate_across_builds(s, out, seg.producer_build,
                                              seg.producer_base)
                    : !relocate(out, seg.producer_base, host_image().base)) {
            tstats::note(tstats::Event::RejectReloc);
            return false;
        }
        if (foreign) tstats::note(tstats::Event::XbuildReloc);
        // Eviction reads the segment mtime. Only the first hit needs to
        // update it, so subsequent hits can share a read of the flag.
        if (!seg.touched.load(std::memory_order_relaxed) &&
            !seg.touched.exchange(true, std::memory_order_relaxed)) {
            (void)::futimes(seg.fd, nullptr);
        }
        const u64 n = s.hits.fetch_add(1, std::memory_order_relaxed);
        verify = force_verify || (n % s.verify_every) == s.verify_every - 1;
        tstats::note(tstats::Event::Hit);
        if ((key.flags & StoredKey::Unpacked) != 0) tstats::note(tstats::Event::HitUnpacked);
        return true;
    });
    if (hit) return true;
    tstats::note(tstats::Event::MissNoRecord);
    return false;
}

void TranslationStore::offer(const StoredKey& key, const u8* guest_code,
                             const StoredEmission& e) {
    if (!producing()) return;
    State& s = *g_state;
    const HostImage& img = host_image();
    for (const StoredHostReloc& r : e.relocs) {
        u32 tmp[4];
        if (r.words == 0 || r.words > 4 || static_cast<usize>(r.word) + r.words > e.words.size() ||
            r.value < img.lo || r.value >= img.hi ||
            encode_mov_imm64(r.reg, r.value, tmp) != r.words ||
            std::memcmp(tmp, e.words.data() + r.word, r.words * sizeof(u32)) != 0) {
            tstats::note(tstats::Event::SkipUnrelocatable);
            return;
        }
    }
    // Backstop for a future emitter that bakes a host address without
    // recording it: no MOV run outside the recorded ones may assemble an
    // address inside the host image.
    usize next_reloc = 0;
    for (usize i = 0; i < e.words.size();) {
        u8 reg = 0;
        u64 value = 0;
        usize len = 0;
        if (!mov_run_at(e.words, i, reg, value, len)) {
            ++i;
            continue;
        }
        while (next_reloc < e.relocs.size() && e.relocs[next_reloc].word < i) ++next_reloc;
        const bool recorded = next_reloc < e.relocs.size() && e.relocs[next_reloc].word == i;
        if (!recorded && value >= img.lo && value < img.hi) {
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                Dl_info info{};
                const bool named = dladdr(reinterpret_cast<const void*>(value), &info) != 0 &&
                                   info.dli_sname != nullptr;
                std::fprintf(stderr,
                             "[tstore] not storing block 0x%llx: word %zu bakes host address "
                             "0x%llx (%s) without a relocation\n",
                             static_cast<unsigned long long>(key.start_addr), i,
                             static_cast<unsigned long long>(value),
                             named ? info.dli_sname : "?");
            }
            tstats::note(tstats::Event::SkipUnrecordedHostAddr);
            return;
        }
        i += len;
    }

    note_helper_symbols(s, e);

    std::vector<u8> payload;
    payload.reserve(e.words.size() * 4 + 1024);
    encode_stored_emission(e, payload);
    const usize total = sizeof(RecordHeader) + pad8(key.code_size()) + pad8(payload.size());
    if (total > kMaxRecordBytes) return;

    // The duplicate check and the record's MAC run before the lock: the
    // index is immutable once published, and every compiling thread offers.
    // A lookup that ran before the index was ready, or before another
    // process's records were in it, missed a record the store may hold.
    const Index* index = s.index.load(std::memory_order_acquire);
    if (index != nullptr && find_valid_record(s, *index, key, guest_code,
                                             /*require_build_compatibility=*/true) != nullptr) {
        tstats::note(tstats::Event::SkipDuplicate);
        return;
    }
    std::vector<u8> rec;
    rec.reserve(total);
    append_record(s.mac_key, key, guest_code, payload, rec);
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        const u64 own = s.written + s.buffer.size() + s.unchecked_bytes + total;
        if (s.low_space.load(std::memory_order_relaxed) ||
            (s.existing_bytes + own > s.cap_bytes && own > s.cap_bytes / kOwnShare)) {
            tstats::note(tstats::Event::SkipFull);
            return;
        }
        if (index != nullptr) {
            s.buffer.insert(s.buffer.end(), rec.begin(), rec.end());
        } else {
            s.unchecked_bytes += rec.size();
            s.unchecked.push_back(std::move(rec));
        }
    }
    tstats::note(tstats::Event::Produced);
    if ((key.flags & StoredKey::Unpacked) != 0) tstats::note(tstats::Event::ProducedUnpacked);
    tstats::note(tstats::Event::ProducedBytes, total);
    tstats::note(tstats::Event::ProducedRelocs, e.relocs.size());
}

void TranslationStore::note_verification(const StoredKey& key, bool match) {
    if (match) {
        tstats::note(tstats::Event::VerifyMatch);
        return;
    }
    tstats::note(tstats::Event::VerifyMismatch);
    State& s = *g_state;
    s.poisoned.store(true, std::memory_order_release);
    std::fprintf(stderr,
                 "[tstore] SHADOW VERIFICATION MISMATCH block=0x%llx size=%u is64=%d: a stored "
                 "translation differs from a fresh one. Poisoning %s; the fresh code runs.\n",
                 static_cast<unsigned long long>(key.start_addr), key.guest_size,
                 (key.flags & StoredKey::Is64) != 0 ? 1 : 0, s.dir.c_str());
    const int fd = ::open((s.dir + "/poison").c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) {
        char line[160];
        const int n = std::snprintf(line, sizeof line, "block=0x%llx size=%u pid=%d\n",
                                    static_cast<unsigned long long>(key.start_addr),
                                    key.guest_size, static_cast<int>(::getpid()));
        (void)write_exact(fd, line, static_cast<usize>(n));
        ::close(fd);
    }
}

bool TranslationStore::contains(const StoredKey& key, const u8* guest_code) noexcept {
    if (g_active.load(std::memory_order_acquire) != 1) return false;
    const State& s = *g_state;
    if (s.poisoned.load(std::memory_order_acquire)) return false;
    const Index* index = s.index.load(std::memory_order_acquire);
    return index != nullptr && find_valid_record(s, *index, key, guest_code) != nullptr;
}

usize TranslationStore::shapes_at(u64 start_addr, bool is_64bit, StoredShape* out,
                                  usize max) noexcept {
    if (max == 0 || g_active.load(std::memory_order_acquire) != 1) return 0;
    const State& s = *g_state;
    if (s.poisoned.load(std::memory_order_acquire)) return 0;
    const Index* index = s.index.load(std::memory_order_acquire);
    if (index == nullptr) return 0;
    const u32 mode = is_64bit ? kShapeIs64 : 0u;
    usize n = 0;
    const auto take = [&](const tstore::IndexShape& s) {
        if ((s.shape & kShapeIs64) != mode) return false;
        const StoredShape shape{s.guest_size,
                                s.shape & ~(kShapeIs64 | kShapeComplete | kShapeUnpacked),
                                (s.shape & kShapeUnpacked) != 0};
        // A newer record repeats a shape the shared tables already served.
        const bool repeated = std::any_of(out, out + n, [&](const StoredShape& o) {
            return o.guest_size == shape.guest_size && o.shape == shape.shape &&
                   o.unpacked == shape.unpacked;
        });
        if (!repeated) out[n++] = shape;
        return n == max;
    };
    if (index->shared && index->shared->view().for_shapes_at(start_addr, take)) return n;
    index->fresh.view().for_shapes_at(start_addr, take);
    return n;
}

void TranslationStore::set_build_tag_for_test(u32 tag) noexcept {
    g_build_tag_for_test.store(tag, std::memory_order_relaxed);
}

usize TranslationStore::addresses_in(u64 lo, u64 hi, bool is_64bit, std::vector<u64>& out) {
    out.clear();
    if (g_active.load(std::memory_order_acquire) != 1) return 0;
    const State& s = *g_state;
    if (s.poisoned.load(std::memory_order_acquire)) return 0;
    const Index* index = s.index.load(std::memory_order_acquire);
    if (index == nullptr) return 0;
    const u32 mode = is_64bit ? kShapeIs64 : 0u;
    const auto collect = [&](const tstore::IndexView& view) {
        for (const tstore::IndexShape& slot : view.shapes) {
            if (slot.shape == 0 || (slot.shape & kShapeIs64) != mode ||
                (slot.shape & kShapeUnpacked) != 0) {
                continue;
            }
            if (slot.addr >= lo && slot.addr < hi) out.push_back(slot.addr);
        }
    };
    if (index->shared) collect(index->shared->view());
    collect(index->fresh.view());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out.size();
}

const u8* TranslationStore::mac_key_for_images() noexcept {
    return g_active.load(std::memory_order_acquire) == 1 ? g_state->mac_key : nullptr;
}

bool TranslationStore::seen(u64 start_addr) noexcept {
    State& s = *g_state;
    std::shared_lock lock(s.seen_mutex);
    return s.seen.count(start_addr) != 0;
}

void TranslationStore::mark_seen(u64 start_addr) noexcept {
    State& s = *g_state;
    std::unique_lock lock(s.seen_mutex);
    s.seen.insert(start_addr);
}

u64 TranslationStore::config_hash(const JitConfig& c) noexcept {
    // hot_arena / hot_align choose where a block is placed, never what it
    // emits (an image places its own code), so they are not hashed.
    static_assert(sizeof(JitConfig) == 224,
                  "JitConfig changed: hash the new field in config_hash()");
    std::vector<u8> m;
    Writer w{m};
    w.put_bool(c.no_jitcache);
    w.put_bool(c.linear_jit);
    w.put_bool(c.linear32_check_map);
    w.put(c.linear32_check_index_bits);
    w.put_bool(c.linear64);
    w.put(c.linear64_address_bits);
    // Emitted link tails compute the L1 slot address themselves.
    w.put(static_cast<u8>(BlockCache::l1_index_bits()));
    w.put(static_cast<u8>(BlockCache::l1_index_fold()));
    w.put(static_cast<u8>(BlockCache::l1_index_shift()));
    w.put_bool(c.native_ud2_enabled);
    w.put_bool(c.forward_join_state_enabled);
    w.put_bool(c.native_callret_enabled);
    // VITREO_JIT_SHADOW_RET / _SHADOW_CALL_IND: appended only when on, so a
    // configuration without them keeps its existing hash (and stores).
    if (c.shadow_ret_enabled) w.put(static_cast<u8>(0x5A));
    if (c.shadow_call_ind_enabled) w.put(static_cast<u8>(0x5B));
    if (c.shadow_rspidx_enabled) w.put(static_cast<u8>(0x5C));
    if (c.call_cont_inline_enabled) w.put(static_cast<u8>(0x5D));
    if (c.call_cont_inline_ind_enabled) w.put(static_cast<u8>(0x5E));
    if (c.native_callret_arena_enabled) w.put(static_cast<u8>(0x5F));
    w.put_bool(c.split_cold);
    w.put_bool(c.defer_tier0_split);
    w.put_bool(c.linear64_perm_guard);
    w.put_bool(c.linear64_vec128);
    w.put(static_cast<u8>(c.tso_mode));
    w.put_bool(c.tso_use_ldapr);
    w.put_bool(c.tso_fault_patch);
    w.put_bool(c.tso_crossing_fault);
    w.put_bool(c.linear64_range_by_fault);
    w.put_bool(c.linear64_jit_view);
    w.put_bool(c.linear32_jit_view);
    w.put_bool(c.xmm_cache);
    w.put_bool(c.xmm_dse);
    w.put_bool(c.native_cvtsi2sd);
    w.put_bool(c.tso_vector_nt);
    w.put_bool(c.tso_vector_stack);
    w.put_bool(c.tso_scalar_stack);
    w.put_bool(c.probe_poison_vregs);
    w.put_bool(c.tso_vector);
    w.put_bool(c.strict_tso);
    w.put_bool(c.tso_store_tail_fence);
    w.put<u32>(static_cast<u32>(c.jit_skip.size()));
    for (GuestAddr a : c.jit_skip) w.put<u64>(a);
    w.put<u64>(c.jit_skip_above);
    w.put<u64>(c.jit_skip_below);
    for (usize i = 0; i < JitConfig::kMaxJitSkipRanges; ++i) {
        w.put<u64>(c.jit_skip_range_from[i]);
        w.put<u64>(c.jit_skip_range_to[i]);
    }
    w.put(c.jit_skip_range_count);
    w.put_bool(c.linear64_hw_protect);
    return fnv1a64_bytes(m.data(), m.size());
}

std::string TranslationStore::directory() {
    return active() ? g_state->dir : std::string{};
}

void TranslationStore::flush() {
    if (g_active.load(std::memory_order_acquire) != 1) return;
    State& s = *g_state;
    std::lock_guard<std::mutex> io(s.io_mutex);
    std::lock_guard<std::mutex> lock(s.mutex);
    flush_locked(s, true);
}

void TranslationStore::reset_for_test() {
    std::lock_guard<std::mutex> activation(g_activation_mutex);
    State& s = *g_state;
    if (g_active.load(std::memory_order_acquire) == 1) {
        s.stop.store(true, std::memory_order_release);
        if (s.worker.joinable()) s.worker.join();
        std::lock_guard<std::mutex> io(s.io_mutex);
        std::lock_guard<std::mutex> lock(s.mutex);
        flush_locked(s, true);
    }
    if (s.seg_fd >= 0) ::close(s.seg_fd);
    if (s.idx_fd >= 0) ::close(s.idx_fd);
    if (s.live_fd >= 0) ::close(s.live_fd);
    // Readers may still hold record pointers in tests that misbehave; the old
    // mappings and index are intentionally leaked.
    auto* fresh = new State();
    g_state = fresh;
    g_active.store(-1, std::memory_order_release);
}

void TranslationStore::wait_index_for_test() {
    if (!active()) return;
    while (!g_state->index_done.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void TranslationStore::wait_gc_for_test() {
    if (!active()) return;
    while (!g_state->gc_done.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

usize TranslationStore::indexed_records_for_test() {
    if (!active()) return 0;
    const Index* index = g_state->index.load(std::memory_order_acquire);
    return index != nullptr ? index->records : 0;
}

void TranslationStore::set_shared_index_min_for_test(u32 records) noexcept {
    g_shared_index_min.store(records != 0 ? records : kSharedIndexMin, std::memory_order_relaxed);
}

void TranslationStore::set_free_bytes_for_test(u64 bytes) noexcept {
    g_free_bytes_for_test.store(bytes, std::memory_order_relaxed);
}

void TranslationStore::set_index_delay_for_test(u32 ms) noexcept {
    g_index_delay_ms_for_test.store(ms, std::memory_order_relaxed);
}

void TranslationStore::host_image_range(u64& lo, u64& hi) noexcept {
    lo = host_image().lo;
    hi = host_image().hi;
}

u64 TranslationStore::siphash24(const u8 key[16], const void* data, usize size) noexcept {
    return siphash24_impl(key, static_cast<const u8*>(data), size);
}

}  // namespace vitreo::cpu::jit
