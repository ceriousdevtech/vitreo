/// @file ntfs_store.cpp
/// @brief Persistent FRN table, cluster allocator and USN journal behind a
///        capsule NTFS volume (see ntfs_store.hpp).

#include "capsule/vfs/ntfs_store.hpp"
#include "capsule/vfs/filesystem.hpp"
#include "platform/host_volume_space.hpp"

#include <vitreo/coarse_filetime.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <random>
#include <sys/event.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace vitreo::capsule::ntfs {

namespace {

constexpr u64 kTableMagic = 0x3142545346544E56ull;    // "VNTFSTB1"
constexpr u64 kJournalMagic = 0x314E5255534E5456ull;  // "VTNSURN1"
constexpr u32 kVersion = 1;
constexpr usize kHeaderBytes = 4096;
constexpr usize kExtentCapacity = 65536;
constexpr usize kExtentBytes = kExtentCapacity * 16;
constexpr usize kEntriesOffset = kHeaderBytes + kExtentBytes;
constexpr u64 kEntryBytes = 96;
constexpr u64 kMaxRecords = 1ull << 26;
constexpr u64 kReuseLog = 128;               // record reuses the header names
constexpr u64 kDefaultMaxSize = 0x2000000;   // C: on winoracle: 32 MB
constexpr u64 kDefaultDelta = 0x800000;      // 8 MB
constexpr u64 kCreateZeroMaxSize = 0x100000; // CREATE(0,0): 1 MB
constexpr u64 kCreateZeroDelta = 0x40000;    // 256 KB
constexpr i64 kUsnPage = 4096;               // USN_PAGE_SIZE

constexpr u8 kInUse = 1;
constexpr u8 kDirectory = 2;
constexpr u8 kStateValid = 4;

u64 round_up(u64 v, u64 a) { return (v + a - 1) / a * a; }

std::mutex g_registry_mutex;
std::map<std::string, std::weak_ptr<NtfsStore>> g_registry;

}  // namespace

struct NtfsStore::Header {
    u64 magic;
    u32 version;
    u32 entry_bytes;
    u64 root_ino;
    u64 serial_high;
    u64 high_water;          // one past the highest record ever used
    u64 reuse_gen;
    u64 free_head;           // first free record + 1 (0: none)
    u64 owned_clusters;
    u64 extent_count;
    u64 names_end;
    u64 created_ft;
    Layout layout;
    // The record each recent reuse generation reused, so that an index one
    // or a few generations behind can follow without reading every record.
    // A slot whose generation does not match (a table written before this
    // log existed, or an index too far behind) means a full rebuild.
    struct Reuse { u64 gen; u64 record; };
    Reuse reuses[kReuseLog];
};

struct NtfsStore::Entry {
    u64 ino;
    u16 seq;
    u8 flags;
    u8 reserved0;
    u32 pending;
    u64 parent;
    u64 name_off;
    u32 name_len;            // bytes
    u32 reserved1;
    i64 ctime_ns;
    u64 size;
    i64 last_usn;
    u64 lcn;
    u64 clusters;
    u64 next_free;
    u64 reserved2;
};

struct NtfsStore::JournalHeader {
    u64 magic;
    u32 version;
    u32 active;
    u64 id;
    i64 first;
    i64 next;
    i64 lowest;
    u64 max_size;
    u64 delta;
    u64 ring_lcn;
    u64 ring_clusters;
};

/// Serializes mutations across threads (mutex) and processes (flock).
struct NtfsStore::Lock {
    explicit Lock(NtfsStore& s) : store(s), guard(s.m_lock_mutex) {
        while (::flock(s.m_table_fd, LOCK_EX) != 0 && errno == EINTR) {}
    }
    ~Lock() { ::flock(store.m_table_fd, LOCK_UN); }
    NtfsStore& store;
    std::lock_guard<std::mutex> guard;
};

NtfsStore::Header* NtfsStore::header() const noexcept {
    return reinterpret_cast<Header*>(m_view.load(std::memory_order_acquire)->base);
}

NtfsStore::Entry* NtfsStore::entry(u64 record) const noexcept {
    const MapView* v = m_view.load(std::memory_order_acquire);
    const usize off = kEntriesOffset + record * kEntryBytes;
    if (off + kEntryBytes > v->size) return nullptr;
    return reinterpret_cast<Entry*>(v->base + off);
}

std::shared_ptr<NtfsStore> NtfsStore::open(const std::string& meta_dir,
                                           const std::string& host_root) {
    std::shared_ptr<NtfsStore> store(new NtfsStore());
    if (!store->init(meta_dir, host_root)) return nullptr;
    return store;
}

NtfsStore::~NtfsStore() {
    if (m_first_index.joinable()) m_first_index.join();
    wake_waiters();
    for (MapView* v : m_views) { ::munmap(v->base, v->size); delete v; }
    if (m_table_fd >= 0) ::close(m_table_fd);
    if (m_names_fd >= 0) ::close(m_names_fd);
    if (m_journal_fd >= 0) ::close(m_journal_fd);
}

static Layout compute_layout(u64 total_clusters) {
    Layout l;
    l.total_clusters = total_clusters;
    const u64 bitmap_bytes = round_up((total_clusters + 7) / 8, 8);
    l.bitmap_lcn = 36;
    l.bitmap_clusters = round_up(bitmap_bytes, kClusterBytes) / kClusterBytes;
    // $LogFile is 64 MB on big volumes (ntfs_volume_probe_bigvol_*).
    l.logfile_lcn = l.bitmap_lcn + l.bitmap_clusters;
    l.logfile_clusters = std::min<u64>(16384, std::max<u64>(256, total_clusters / 256));
    l.secure_lcn = l.logfile_lcn + l.logfile_clusters;
    l.secure_clusters = 72;
    l.mftbitmap_lcn = l.secure_lcn + l.secure_clusters;
    l.mftbitmap_clusters = 512;
    l.data_start = l.mftbitmap_lcn + l.mftbitmap_clusters;
    // Big volumes put $MFT at LCN 786432 (bigvol probes); smaller ones a
    // third of the way in.
    l.mft_lcn = total_clusters >= 4 * 786432ull ? 786432ull
                                                : std::max(l.data_start, total_clusters / 3);
    const u64 zone = std::max<u64>(64, std::min<u64>(total_clusters / 8, 1ull << 22));
    l.mft_zone_end = std::min(total_clusters, l.mft_lcn + zone);
    return l;
}

bool NtfsStore::init(const std::string& meta_dir, const std::string& host_root) {
    m_dir = meta_dir;
    m_root = host_root;
    struct stat rst{};
    if (::stat(host_root.c_str(), &rst) != 0) return false;
    m_root_dev = static_cast<u64>(rst.st_dev);
    m_root_ino = static_cast<u64>(rst.st_ino);
    std::string cmd = meta_dir;
    // mkdir -p
    for (usize i = 1; i <= cmd.size(); ++i) {
        if (i == cmd.size() || cmd[i] == '/') {
            std::string part = cmd.substr(0, i);
            (void)::mkdir(part.c_str(), 0755);
        }
    }
    m_table_fd = ::open((meta_dir + "/records.bin").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    m_names_fd = ::open((meta_dir + "/names.bin").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    m_journal_fd = ::open((meta_dir + "/usn.jrnl").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (m_table_fd < 0 || m_names_fd < 0 || m_journal_fd < 0) return false;

    Lock lock(*this);
    struct stat tst{};
    ::fstat(m_table_fd, &tst);
    const bool fresh = tst.st_size < static_cast<off_t>(kEntriesOffset);
    if (!ensure_mapped(kFirstUserRecord + 4096)) return false;
    Header* h = header();
    if (fresh || h->magic != kTableMagic || h->version != kVersion ||
        h->root_ino != m_root_ino) {
        std::memset(header(), 0, kEntriesOffset);
        h->magic = kTableMagic;
        h->version = kVersion;
        h->entry_bytes = kEntryBytes;
        h->root_ino = m_root_ino;
        std::random_device rd;
        h->serial_high = (static_cast<u64>(rd()) & 0xFFFFFFFFu) | 0x1u;
        platform::HostVolumeSpace space{};
        u64 total = 1ull << 26;  // 256 GB when the host cannot say
        if (platform::host_volume_space(host_root.c_str(), space) && space.total_bytes) {
            total = space.total_bytes / kClusterBytes;
        }
        h->layout = compute_layout(total);
        h->high_water = kFirstUserRecord;
        h->created_ft = filetime_now_tick();
        std::memset(reinterpret_cast<u8*>(header()) + kEntriesOffset, 0, kFirstUserRecord * kEntryBytes);
        // The root directory: record 5, sequence 5 (layout probe).
        Entry* root = entry(kRootRecord);
        root->ino = m_root_ino;
        root->seq = 5;
        root->flags = kInUse | kDirectory;
        root->parent = kRootRecord;
        // Free cluster extents: everything outside the fixed area and zone.
        auto* ext = reinterpret_cast<u64*>(reinterpret_cast<u8*>(header()) + kHeaderBytes);
        h->extent_count = 0;
        const Layout& l = h->layout;
        if (l.mft_lcn > l.data_start) {
            ext[0] = l.data_start; ext[1] = l.mft_lcn - l.data_start; h->extent_count = 1;
        }
        if (l.total_clusters > l.mft_zone_end) {
            ext[2 * h->extent_count] = l.mft_zone_end;
            ext[2 * h->extent_count + 1] = l.total_clusters - l.mft_zone_end;
            h->extent_count++;
        }
        ::ftruncate(m_names_fd, 0);
        h->names_end = 0;
        // A fresh volume has an active journal, as a Windows system volume
        // does (C: on winoracle: 32 MB maximum, 8 MB delta).
        JournalHeader jh{};
        jh.magic = kJournalMagic;
        jh.version = kVersion;
        jh.active = 1;
        jh.id = filetime_now_tick();
        jh.max_size = kDefaultMaxSize;
        jh.delta = kDefaultDelta;
        ::ftruncate(m_journal_fd, 0);
        (void)ensure_ring_locked(jh);
        write_journal_header(jh);
    }
    // Reading every record takes milliseconds on a grown volume, and most
    // of a process's startup does not need it: build it beside the caller,
    // outside the lock every process of the capsule opens the store with.
    // A lookup that comes first builds it itself, or waits for this.
    m_first_index = std::thread([this] { index_new_entries(); });
    return true;
}

bool NtfsStore::ensure_mapped(u64 records) {
    const usize need = kEntriesOffset + records * kEntryBytes;
    const MapView* cur = m_view.load(std::memory_order_acquire);
    if (cur->base && need <= cur->size) return true;
    std::lock_guard<std::mutex> g(m_map_mutex);
    cur = m_view.load(std::memory_order_acquire);
    if (cur->base && need <= cur->size) return true;
    usize size = cur->size ? cur->size : (16u << 20);
    while (size < need) size *= 2;
    struct stat st{};
    ::fstat(m_table_fd, &st);
    if (static_cast<usize>(st.st_size) < size &&
        ::ftruncate(m_table_fd, static_cast<off_t>(size)) != 0) {
        return false;
    }
    void* p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, m_table_fd, 0);
    if (p == MAP_FAILED) return false;
    // Older views stay mapped: callers may still hold pointers into them,
    // and every view of the shared file sees the same bytes.
    auto* v = new MapView{static_cast<u8*>(p), size};
    m_views.push_back(v);
    m_view.store(v, std::memory_order_release);
    return true;
}

void NtfsStore::index_new_entries() {
    static_assert(sizeof(Header) <= kHeaderBytes);
    const u64 hw = __atomic_load_n(&header()->high_water, __ATOMIC_ACQUIRE);
    if (hw > kMaxRecords) return;
    if (!ensure_mapped(hw)) return;
    std::lock_guard<std::mutex> g(m_index_mutex);
    Header* h = header();
    const auto add = [&](u64 r) {
        const Entry* e = entry(r);
        if (e && (e->flags & kInUse) && e->ino) m_ino_to_record[e->ino] = r;
    };
    const u64 gen = __atomic_load_n(&h->reuse_gen, __ATOMIC_ACQUIRE);
    if (gen != m_indexed_reuse_gen) {
        // An entry that names a since-reused record is harmless: every
        // lookup checks the record's own inode. Only the reused records'
        // new inodes are missing.
        bool followed = gen > m_indexed_reuse_gen && gen - m_indexed_reuse_gen <= kReuseLog;
        for (u64 g = m_indexed_reuse_gen + 1; followed && g <= gen; ++g) {
            const Header::Reuse& slot = h->reuses[g % kReuseLog];
            const u64 record = __atomic_load_n(&slot.record, __ATOMIC_ACQUIRE);
            // The writer fills the record before the generation, so a
            // matching generation read afterwards vouches for the record.
            followed = __atomic_load_n(&slot.gen, __ATOMIC_ACQUIRE) == g && record < hw;
            if (followed) add(record);
        }
        if (!followed) {
            m_ino_to_record.clear();
            m_indexed_upto = 0;
        }
        m_indexed_reuse_gen = gen;
    }
    if (m_indexed_upto == 0) m_ino_to_record.reserve(hw);
    for (u64 r = m_indexed_upto; r < hw; ++r) add(r);
    m_indexed_upto = std::max(m_indexed_upto, hw);
}

u64 NtfsStore::serial64() const noexcept {
    return (header()->serial_high << 32) | (m_root_dev & 0xFFFFFFFFull);
}

Layout NtfsStore::layout() const noexcept { return header()->layout; }

u64 NtfsStore::created_time() const noexcept { return header()->created_ft; }

u64 NtfsStore::mft_records() {
    return round_up(std::max<u64>(header()->high_water, 64), 64);
}

u64 NtfsStore::used_clusters() {
    const Layout& l = header()->layout;
    const JournalInfo j = journal();
    return l.data_start + mft_records() * kRecordBytes / kClusterBytes +
           header()->owned_clusters + j.ring_clusters;
}

std::optional<u64> NtfsStore::lookup_frn(u64 dev, u64 ino) {
    if (dev != m_root_dev) return ino;
    for (int pass = 0; pass < 2; ++pass) {
        {
            std::lock_guard<std::mutex> g(m_index_mutex);
            auto it = m_ino_to_record.find(ino);
            if (it != m_ino_to_record.end()) {
                const Entry* e = entry(it->second);
                if (e && e->ino == ino && (e->flags & kInUse)) {
                    return make_frn(it->second, e->seq);
                }
            }
        }
        if (pass == 0) index_new_entries();
    }
    return std::nullopt;
}

u64 NtfsStore::allocate_record_locked(u64 ino, bool directory) {
    Header* h = header();
    u64 rec = 0;
    u16 seq = 1;
    if (h->free_head != 0) {
        rec = h->free_head - 1;
        Entry* e = entry(rec);
        h->free_head = e->next_free;
        seq = static_cast<u16>(e->seq + 1);
        if (seq == 0) seq = 1;
    } else {
        if (h->high_water >= kMaxRecords) return 0;
        rec = h->high_water;
        if (!ensure_mapped(rec + 1)) return 0;
        h = header();
    }
    Entry* e = entry(rec);
    std::memset(e, 0, sizeof(Entry));
    e->ino = ino;
    e->seq = seq;
    e->flags = static_cast<u8>(kInUse | (directory ? kDirectory : 0));
    // Announce the record only once it is complete: another process indexes
    // it without the lock, and one it saw half written it would never read
    // again, so it would later give the same file a second record.
    if (rec < h->high_water) {
        const u64 gen = h->reuse_gen + 1;
        Header::Reuse& slot = h->reuses[gen % kReuseLog];
        __atomic_store_n(&slot.gen, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&slot.record, rec, __ATOMIC_SEQ_CST);
        __atomic_store_n(&slot.gen, gen, __ATOMIC_SEQ_CST);
        __atomic_store_n(&h->reuse_gen, gen, __ATOMIC_SEQ_CST);
    } else {
        __atomic_store_n(&h->high_water, rec + 1, __ATOMIC_SEQ_CST);
    }
    {
        std::lock_guard<std::mutex> g(m_index_mutex);
        m_ino_to_record[ino] = rec;
    }
    return rec;
}

std::optional<u64> NtfsStore::frn_for(u64 dev, u64 ino, bool directory) {
    if (dev != m_root_dev) return ino;
    if (ino == m_root_ino) return make_frn(kRootRecord, 5);
    if (auto f = lookup_frn(dev, ino)) return f;
    Lock lock(*this);
    index_new_entries();
    {
        std::lock_guard<std::mutex> g(m_index_mutex);
        auto it = m_ino_to_record.find(ino);
        if (it != m_ino_to_record.end()) {
            const Entry* e = entry(it->second);
            if (e && e->ino == ino && (e->flags & kInUse)) return make_frn(it->second, e->seq);
        }
    }
    const u64 rec = allocate_record_locked(ino, directory);
    if (rec == 0) return std::nullopt;
    return make_frn(rec, entry(rec)->seq);
}

std::optional<u64> NtfsStore::record_of_frn(u64 frn) {
    const u64 rec = frn & kRecordMask;
    if (rec >= header()->high_water) return std::nullopt;
    const Entry* e = entry(rec);
    if (!e || !(e->flags & kInUse) || e->seq != static_cast<u16>(frn >> 48)) return std::nullopt;
    return rec;
}

std::u16string NtfsStore::read_name_locked(const Entry& e) {
    std::u16string out(e.name_len / 2, u'\0');
    if (e.name_len) {
        (void)::pread(m_names_fd, out.data(), e.name_len, static_cast<off_t>(e.name_off));
    }
    return out;
}

void NtfsStore::write_name_locked(Entry& e, std::u16string_view name) {
    const std::u16string current = read_name_locked(e);
    if (current == name && e.name_len == name.size() * 2) return;
    Header* h = header();
    const u64 off = h->names_end;
    const usize bytes = name.size() * 2;
    if (bytes && ::pwrite(m_names_fd, name.data(), bytes, static_cast<off_t>(off)) !=
                     static_cast<ssize_t>(bytes)) {
        return;
    }
    h->names_end = off + bytes;
    e.name_off = off;
    e.name_len = static_cast<u32>(bytes);
}

std::optional<RecordState> NtfsStore::record(u64 record_no) {
    if (record_no >= header()->high_water) {
        index_new_entries();
        if (record_no >= header()->high_water) return std::nullopt;
    }
    ensure_mapped(header()->high_water);
    const Entry* e = entry(record_no);
    if (!e) return std::nullopt;
    RecordState s;
    s.record = record_no;
    s.seq = e->seq;
    s.in_use = (e->flags & kInUse) != 0;
    s.directory = (e->flags & kDirectory) != 0;
    s.state_valid = (e->flags & kStateValid) != 0;
    s.ino = e->ino;
    s.parent = e->parent;
    s.ctime_ns = e->ctime_ns;
    s.size = e->size;
    s.last_usn = e->last_usn;
    s.pending = e->pending;
    s.lcn = e->lcn;
    s.clusters = e->clusters;
    s.name = read_name_locked(*e);
    return s;
}

u64 NtfsStore::record_high_water() { return header()->high_water; }

void NtfsStore::set_state(u64 record, u64 parent, std::u16string_view name,
                          i64 ctime_ns, u64 size, bool directory) {
    Lock lock(*this);
    Entry* e = entry(record);
    if (!e || !(e->flags & kInUse)) return;
    e->parent = parent;
    write_name_locked(*e, name);
    e->ctime_ns = ctime_ns;
    e->size = size;
    e->flags = static_cast<u8>((e->flags & ~kDirectory) | kStateValid | (directory ? kDirectory : 0));
}

void NtfsStore::free_record(u64 record) {
    if (record < kFirstUserRecord) return;
    Lock lock(*this);
    Entry* e = entry(record);
    if (!e || !(e->flags & kInUse)) return;
    if (e->clusters) {
        free_extent_locked(e->lcn, e->clusters);
        header()->owned_clusters -= e->clusters;
    }
    {
        std::lock_guard<std::mutex> g(m_index_mutex);
        auto it = m_ino_to_record.find(e->ino);
        if (it != m_ino_to_record.end() && it->second == record) m_ino_to_record.erase(it);
    }
    const u16 seq = e->seq;
    std::memset(e, 0, sizeof(Entry));
    e->seq = seq;
    e->next_free = header()->free_head;
    header()->free_head = record + 1;
}

bool NtfsStore::alloc_extent_locked(u64 clusters, u64& lcn) {
    Header* h = header();
    auto* ext = reinterpret_cast<u64*>(reinterpret_cast<u8*>(header()) + kHeaderBytes);
    for (u64 i = 0; i < h->extent_count; ++i) {
        if (ext[2 * i + 1] >= clusters) {
            lcn = ext[2 * i];
            ext[2 * i] += clusters;
            ext[2 * i + 1] -= clusters;
            if (ext[2 * i + 1] == 0) {
                std::memmove(ext + 2 * i, ext + 2 * i + 2, (h->extent_count - i - 1) * 16);
                h->extent_count--;
            }
            return true;
        }
    }
    return false;
}

void NtfsStore::free_extent_locked(u64 lcn, u64 clusters) {
    Header* h = header();
    auto* ext = reinterpret_cast<u64*>(reinterpret_cast<u8*>(header()) + kHeaderBytes);
    u64 i = 0;
    while (i < h->extent_count && ext[2 * i] < lcn) ++i;
    // Merge with the previous and/or next extent.
    const bool prev = i > 0 && ext[2 * (i - 1)] + ext[2 * (i - 1) + 1] == lcn;
    const bool next = i < h->extent_count && lcn + clusters == ext[2 * i];
    if (prev && next) {
        ext[2 * (i - 1) + 1] += clusters + ext[2 * i + 1];
        std::memmove(ext + 2 * i, ext + 2 * i + 2, (h->extent_count - i - 1) * 16);
        h->extent_count--;
    } else if (prev) {
        ext[2 * (i - 1) + 1] += clusters;
    } else if (next) {
        ext[2 * i] = lcn;
        ext[2 * i + 1] += clusters;
    } else if (h->extent_count < kExtentCapacity) {
        std::memmove(ext + 2 * i + 2, ext + 2 * i, (h->extent_count - i) * 16);
        ext[2 * i] = lcn;
        ext[2 * i + 1] = clusters;
        h->extent_count++;
    }
    // A full extent table drops the run: those clusters stay unowned and
    // read as free in $Bitmap until the store is rebuilt.
}

bool NtfsStore::ensure_clusters(u64 record, u64 clusters) {
    Lock lock(*this);
    Entry* e = entry(record);
    if (!e || !(e->flags & kInUse)) return false;
    if (clusters == e->clusters) return true;
    if (clusters < e->clusters) {
        // Truncation returns the tail.
        free_extent_locked(e->lcn + clusters, e->clusters - clusters);
        header()->owned_clusters -= e->clusters - clusters;
        e->clusters = clusters;
        if (clusters == 0) e->lcn = 0;
        return true;
    }
    u64 lcn = 0;
    if (!alloc_extent_locked(clusters, lcn)) return false;
    if (e->clusters) {
        free_extent_locked(e->lcn, e->clusters);
        header()->owned_clusters -= e->clusters;
    }
    e->lcn = lcn;
    e->clusters = clusters;
    header()->owned_clusters += clusters;
    return true;
}

std::vector<std::pair<u64, u64>> NtfsStore::owned_runs() {
    std::vector<std::pair<u64, u64>> runs;
    ensure_mapped(header()->high_water);
    const u64 hw = header()->high_water;
    for (u64 i = 0; i < hw; ++i) {
        const Entry* e = entry(i);
        if (e && (e->flags & kInUse) && e->clusters) runs.emplace_back(e->lcn, e->clusters);
    }
    std::sort(runs.begin(), runs.end());
    return runs;
}

u64 NtfsStore::owned_clusters() { return header()->owned_clusters; }

// ---------------------------------------------------------------------------
// Journal
// ---------------------------------------------------------------------------

void NtfsStore::read_journal_header(JournalHeader& h) {
    std::memset(&h, 0, sizeof h);
    (void)::pread(m_journal_fd, &h, sizeof h, 0);
    if (h.magic != kJournalMagic) std::memset(&h, 0, sizeof h);
}

void NtfsStore::write_journal_header(const JournalHeader& h) {
    (void)::pwrite(m_journal_fd, &h, sizeof h, 0);
}

bool NtfsStore::ensure_ring_locked(JournalHeader& h) {
    const u64 need = round_up(h.max_size + h.delta, kClusterBytes) / kClusterBytes + 1;
    if (h.ring_clusters >= need) return true;
    u64 lcn = 0;
    if (!alloc_extent_locked(need, lcn)) return false;
    if (h.ring_clusters) free_extent_locked(h.ring_lcn, h.ring_clusters);
    h.ring_lcn = lcn;
    h.ring_clusters = need;
    return true;
}

JournalInfo NtfsStore::journal() {
    JournalHeader h;
    read_journal_header(h);
    JournalInfo j;
    j.active = h.active != 0;
    j.id = h.id;
    j.first = h.first;
    j.next = h.next;
    j.lowest = h.lowest;
    j.max_size = h.max_size;
    j.delta = h.delta;
    j.ring_lcn = h.ring_lcn;
    j.ring_clusters = h.ring_clusters;
    return j;
}

u32 NtfsStore::create_journal(u64 max_size, u64 delta) {
    Lock lock(*this);
    JournalHeader h;
    read_journal_header(h);
    if (h.active) return 0;  // existing journal: kept as is (usn probe)
    const i64 next = h.magic == kJournalMagic ? h.next : 0;
    h.magic = kJournalMagic;
    h.version = kVersion;
    h.active = 1;
    h.id = filetime_now_tick();
    if (max_size == 0) max_size = kCreateZeroMaxSize;
    if (delta == 0) delta = kCreateZeroDelta;
    h.max_size = round_up(max_size, kClusterBytes);
    h.delta = round_up(delta, kClusterBytes);
    h.first = h.lowest = h.next = round_up(static_cast<u64>(next), kUsnPage);
    if (!ensure_ring_locked(h)) return 112;  // ERROR_DISK_FULL
    write_journal_header(h);
    return 0;
}

u32 NtfsStore::delete_journal(u64 id, u32 flags) {
    constexpr u32 kDeleteFlag = 1, kNotifyFlag = 2;
    if ((flags & ~(kDeleteFlag | kNotifyFlag)) != 0) return 87;
    Lock lock(*this);
    JournalHeader h;
    read_journal_header(h);
    if (!h.active) return 1179;  // ERROR_JOURNAL_NOT_ACTIVE
    if (id != h.id) return 87;
    if (!(flags & kDeleteFlag)) return 0;  // notify only: nothing pending
    if (h.next > h.first) {
        struct fpunchhole hole{};
        hole.fp_offset = static_cast<off_t>(kHeaderBytes + h.first);
        hole.fp_length = static_cast<off_t>(round_up(static_cast<u64>(h.next - h.first), kUsnPage));
        (void)::fcntl(m_journal_fd, F_PUNCHHOLE, &hole);
    }
    h.active = 0;
    if (h.ring_clusters) free_extent_locked(h.ring_lcn, h.ring_clusters);
    h.ring_clusters = 0;
    h.ring_lcn = 0;
    write_journal_header(h);
    wake_waiters();
    return 0;
}

void NtfsStore::purge_locked(JournalHeader& h) {
    if (h.max_size == 0) return;
    i64 first = h.first;
    while (static_cast<u64>(h.next - first) > h.max_size + h.delta) {
        first += static_cast<i64>(h.delta);
    }
    if (first == h.first) return;
    struct fpunchhole hole{};
    hole.fp_offset = static_cast<off_t>(kHeaderBytes + h.first);
    hole.fp_length = static_cast<off_t>(first - h.first);
    (void)::fcntl(m_journal_fd, F_PUNCHHOLE, &hole);
    h.first = first;
}

i64 NtfsStore::append_locked(const ChangeTarget& t, u32 reason) {
    JournalHeader h;
    read_journal_header(h);
    if (!h.active) return 0;
    const u32 name_bytes = static_cast<u32>(std::min<usize>(t.name.size(), 255) * 2);
    const u32 len = static_cast<u32>(round_up(60 + name_bytes, 8));
    i64 usn = h.next;
    if ((usn % kUsnPage) + len > kUsnPage) usn = static_cast<i64>(round_up(static_cast<u64>(usn), kUsnPage));
    if (usn + len > kMaxUsn) return 0;
    u8 rec[640] = {};
    const u64 ts = filetime_now_tick();
    const u16 major = 2, minor = 0, name_off = 60;
    const u32 zero = 0;
    std::memcpy(rec + 0, &len, 4);
    std::memcpy(rec + 4, &major, 2);
    std::memcpy(rec + 6, &minor, 2);
    std::memcpy(rec + 8, &t.frn, 8);
    std::memcpy(rec + 16, &t.parent_frn, 8);
    std::memcpy(rec + 24, &usn, 8);
    std::memcpy(rec + 32, &ts, 8);
    std::memcpy(rec + 40, &reason, 4);
    std::memcpy(rec + 44, &zero, 4);   // SourceInfo
    std::memcpy(rec + 48, &zero, 4);   // SecurityId (0 in journal records)
    std::memcpy(rec + 52, &t.attributes, 4);
    const u16 nl = static_cast<u16>(name_bytes);
    std::memcpy(rec + 56, &nl, 2);
    std::memcpy(rec + 58, &name_off, 2);
    std::memcpy(rec + 60, t.name.data(), name_bytes);
    if (::pwrite(m_journal_fd, rec, len, static_cast<off_t>(kHeaderBytes + usn)) !=
        static_cast<ssize_t>(len)) {
        return 0;
    }
    h.next = usn + len;
    purge_locked(h);
    write_journal_header(h);
    if (auto rec_no = record_of_frn(t.frn)) {
        if (Entry* e = entry(*rec_no)) e->last_usn = usn;
    }
    return usn;
}

i64 NtfsStore::read_journal(i64 usn, std::span<u8> out) {
    JournalHeader h;
    read_journal_header(h);
    std::memset(out.data(), 0, out.size());
    const i64 lo = std::max(usn, h.first);
    const i64 hi = std::min<i64>(usn + static_cast<i64>(out.size()), h.next);
    if (hi > lo) {
        (void)::pread(m_journal_fd, out.data() + (lo - usn), static_cast<usize>(hi - lo),
                      static_cast<off_t>(kHeaderBytes + lo));
    }
    return h.next;
}

bool NtfsStore::wait_for_growth(i64 next, i64 timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms);
    const u64 wake = m_wake_generation.load();
    const int kq = ::kqueue();
    if (kq >= 0) {
        struct kevent ev;
        EV_SET(&ev, m_journal_fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_EXTEND, 0, nullptr);
        (void)::kevent(kq, &ev, 1, nullptr, 0, nullptr);
    }
    bool grew = false;
    for (;;) {
        JournalHeader h;
        read_journal_header(h);
        if (!h.active || h.next > next) { grew = h.active && h.next > next; break; }
        if (m_wake_generation.load() != wake) break;
        i64 slice_ms = 250;
        if (timeout_ms >= 0) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) break;
            slice_ms = std::min<i64>(slice_ms, left);
        }
        if (kq >= 0) {
            struct kevent out;
            struct timespec ts{slice_ms / 1000, (slice_ms % 1000) * 1000000};
            (void)::kevent(kq, nullptr, 0, &out, 1, &ts);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(slice_ms));
        }
    }
    if (kq >= 0) ::close(kq);
    return grew;
}

void NtfsStore::wake_waiters() { m_wake_generation.fetch_add(1); }

// ---------------------------------------------------------------------------
// Change recording
// ---------------------------------------------------------------------------

void NtfsStore::note(const ChangeTarget& target, u32 reason, bool close_now) {
    Lock lock(*this);
    const auto rec = record_of_frn(target.frn);
    if (!rec) return;
    Entry* e = entry(*rec);
    const u32 before = e->pending;
    const u32 after = before | (reason & ~usn_reason::Close);
    if (after != before) {
        e->pending = after;
        append_locked(target, after);
    }
    if (close_now && m_open_counts[*rec] == 0 && e->pending) {
        append_locked(target, e->pending | usn_reason::Close);
        e->pending = 0;
    }
}

void NtfsStore::note_rename_old(const ChangeTarget& old_target) {
    Lock lock(*this);
    const auto rec = record_of_frn(old_target.frn);
    if (!rec) return;
    append_locked(old_target, entry(*rec)->pending | usn_reason::RenameOldName);
}

void NtfsStore::note_close_reason(const ChangeTarget& target, u32 reason) {
    Lock lock(*this);
    const auto rec = record_of_frn(target.frn);
    if (!rec) return;
    Entry* e = entry(*rec);
    append_locked(target, e->pending | reason | usn_reason::Close);
    e->pending = 0;
}

void NtfsStore::opened(u64 frn) {
    if (auto rec = record_of_frn(frn)) {
        std::lock_guard<std::mutex> g(m_lock_mutex);
        m_open_counts[*rec]++;
    }
}

void NtfsStore::closed(const ChangeTarget& target) {
    const auto rec = record_of_frn(target.frn);
    if (!rec) return;
    Lock lock(*this);
    auto it = m_open_counts.find(*rec);
    if (it != m_open_counts.end()) {
        if (it->second > 0) it->second--;
        if (it->second != 0) return;
        m_open_counts.erase(it);
    }
    Entry* e = entry(*rec);
    if (e->pending) {
        append_locked(target, e->pending | usn_reason::Close);
        e->pending = 0;
    }
}

void NtfsStore::remember_state(u64 frn, u64 parent_frn, std::u16string_view name,
                               i64 ctime_ns, u64 size, bool directory) {
    const auto rec = record_of_frn(frn);
    if (!rec) return;
    set_state(*rec, parent_frn & kRecordMask, name, ctime_ns, size, directory);
}

i64 NtfsStore::last_usn(u64 record) {
    const Entry* e = entry(record);
    return e ? e->last_usn : 0;
}

std::u16string utf16_name(std::string_view in) {
    std::u16string out;
    out.reserve(in.size());
    for (usize i = 0; i < in.size();) {
        const u8 c = static_cast<u8>(in[i]);
        u32 cp = 0xFFFD;
        usize n = 1;
        if (c < 0x80) { cp = c; }
        else if ((c >> 5) == 6 && i + 1 < in.size()) { cp = ((c & 0x1Fu) << 6) | (static_cast<u8>(in[i + 1]) & 0x3Fu); n = 2; }
        else if ((c >> 4) == 14 && i + 2 < in.size()) {
            cp = ((c & 0x0Fu) << 12) | ((static_cast<u8>(in[i + 1]) & 0x3Fu) << 6) | (static_cast<u8>(in[i + 2]) & 0x3Fu); n = 3; }
        else if ((c >> 3) == 30 && i + 3 < in.size()) {
            cp = ((c & 0x07u) << 18) | ((static_cast<u8>(in[i + 1]) & 0x3Fu) << 12) | ((static_cast<u8>(in[i + 2]) & 0x3Fu) << 6) | (static_cast<u8>(in[i + 3]) & 0x3Fu); n = 4; }
        i += n;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

std::shared_ptr<NtfsStore> store_for_root(const std::string& host_root) {
    std::lock_guard<std::mutex> g(g_registry_mutex);
    auto it = g_registry.find(host_root);
    return it == g_registry.end() ? nullptr : it->second.lock();
}

void register_store(const std::shared_ptr<NtfsStore>& store) {
    if (!store) return;
    std::lock_guard<std::mutex> g(g_registry_mutex);
    g_registry[store->host_root()] = store;
}

}  // namespace vitreo::capsule::ntfs
