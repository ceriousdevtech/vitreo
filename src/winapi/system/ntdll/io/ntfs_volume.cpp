/// @file ntfs_volume.cpp
/// @brief Generated read-only NTFS image of a capsule volume (ntfs_volume.hpp).

#include "winapi/system/ntdll/io/ntfs_volume.hpp"

#include "capsule/vfs/host_filesystem.hpp"
#include "winapi/kernel32/filesystem/short_name_83.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/advapi32/security/security_internal.hpp"

#include <vitreo/case_fold.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <CoreServices/CoreServices.h>
#include <dirent.h>
#include <climits>
#include <sys/file.h>
#include <fcntl.h>
#include <chrono>
#include <set>
#include <thread>
#include <sys/stat.h>
#include <unistd.h>

namespace vitreo::winapi::ntfs_view {

namespace store = capsule::ntfs;
using capsule::ntfs::kClusterBytes;
using capsule::ntfs::kRecordBytes;
using capsule::ntfs::kRecordMask;
using capsule::ntfs::make_frn;

namespace {

// Attribute type codes ($AttrDef, measured).
constexpr u32 kStdInfo = 0x10, kFileName = 0x30, kSecDesc = 0x50, kVolName = 0x60,
              kVolInfo = 0x70, kData = 0x80, kIndexRoot = 0x90, kIndexAlloc = 0xA0,
              kBitmapAttr = 0xB0, kReparse = 0xC0;
constexpr u32 kEnd = 0xFFFFFFFF;
constexpr u32 kIndexBlock = 4096;
constexpr u32 kDefaultSecurityId = 0x100;  // first $SDS id (layout probe)
constexpr u32 kFileAttributeDirectory = 0x10;
constexpr u32 kFileNameIndexPresent = 0x10000000;
constexpr u64 kSdsBlock = 262144;          // $SDS mirror distance (layout probe)

void put16(std::vector<u8>& b, usize o, u16 v) { std::memcpy(b.data() + o, &v, 2); }
void put32(std::vector<u8>& b, usize o, u32 v) { std::memcpy(b.data() + o, &v, 4); }
void put64(std::vector<u8>& b, usize o, u64 v) { std::memcpy(b.data() + o, &v, 8); }
usize align8(usize v) { return (v + 7) & ~usize{7}; }
u64 ceil_div(u64 a, u64 b) { return (a + b - 1) / b; }

std::u16string w16(const char* ascii) {
    std::u16string s;
    while (*ascii) s.push_back(static_cast<char16_t>(*ascii++));
    return s;
}

struct Run { i64 lcn; u64 len; };  // lcn < 0: sparse

std::vector<u8> encode_runs(const std::vector<Run>& runs) {
    std::vector<u8> out;
    i64 prev = 0;
    for (const Run& r : runs) {
        u8 lb[8]; int ln = 0;
        u64 len = r.len;
        do { lb[ln++] = static_cast<u8>(len & 0xFF); len >>= 8; } while (len);
        u8 ob[8]; int on = 0;
        if (r.lcn >= 0) {
            i64 d = r.lcn - prev;
            for (;;) {
                ob[on++] = static_cast<u8>(d & 0xFF);
                const i64 rest = d >> 8;
                const bool sign = (ob[on - 1] & 0x80) != 0;
                if ((rest == 0 && !sign) || (rest == -1 && sign)) break;
                d = rest;
            }
            prev = r.lcn;
        }
        out.push_back(static_cast<u8>((on << 4) | ln));
        out.insert(out.end(), lb, lb + ln);
        out.insert(out.end(), ob, ob + on);
    }
    out.push_back(0);
    return out;
}

struct Attr {
    u32 type = 0;
    std::u16string name;
    bool nonres = false;
    u8 indexed = 0;
    std::vector<u8> value;       // resident
    u64 alloc = 0, size = 0, init = 0;
    std::vector<Run> runs;       // non-resident
    u64 vcns = 0;                // clusters described by runs
};

std::vector<u8> encode_attr(const Attr& a, u16 id) {
    const usize nlen = a.name.size() * 2;
    std::vector<u8> b;
    if (!a.nonres) {
        const usize voff = nlen ? align8(24 + nlen) : 24;
        b.assign(align8(voff + a.value.size()), 0);
        put32(b, 16, static_cast<u32>(a.value.size()));
        put16(b, 20, static_cast<u16>(voff));
        b[22] = a.indexed;
        if (nlen) std::memcpy(b.data() + 24, a.name.data(), nlen);
        std::memcpy(b.data() + voff, a.value.data(), a.value.size());
        put16(b, 10, 24);
    } else {
        const std::vector<u8> mp = encode_runs(a.runs);
        const usize moff = nlen ? align8(64 + nlen) : 64;
        b.assign(align8(moff + mp.size()), 0);
        put64(b, 16, 0);
        put64(b, 24, a.vcns ? a.vcns - 1 : static_cast<u64>(-1));
        put16(b, 32, static_cast<u16>(moff));
        put64(b, 40, a.alloc);
        put64(b, 48, a.size);
        put64(b, 56, a.init);
        if (nlen) std::memcpy(b.data() + 64, a.name.data(), nlen);
        std::memcpy(b.data() + moff, mp.data(), mp.size());
        put16(b, 10, 64);
    }
    put32(b, 0, a.type);
    put32(b, 4, static_cast<u32>(b.size()));
    b[8] = a.nonres ? 1 : 0;
    b[9] = static_cast<u8>(a.name.size());
    put16(b, 12, 0);
    put16(b, 14, id);
    return b;
}

/// FILE record from attributes; empty when they do not fit in 1024 bytes.
std::vector<u8> encode_record(u64 record, u16 seq, u16 flags, u16 links,
                              const std::vector<Attr>& attrs) {
    std::vector<u8> r(kRecordBytes, 0);
    std::memcpy(r.data(), "FILE", 4);
    put16(r, 4, 48);   // update sequence array offset
    put16(r, 6, 3);    // 1 + 1024/512 entries
    put16(r, 16, seq);
    put16(r, 18, links);
    put16(r, 20, 56);
    put16(r, 22, flags);
    put32(r, 28, kRecordBytes);
    put32(r, 44, static_cast<u32>(record));
    put16(r, 48, 1);   // update sequence number
    usize off = 56;
    u16 id = 0;
    for (const Attr& a : attrs) {
        const std::vector<u8> e = encode_attr(a, id++);
        if (off + e.size() + 8 > kRecordBytes) return {};
        std::memcpy(r.data() + off, e.data(), e.size());
        off += e.size();
    }
    put32(r, off, kEnd);
    put32(r, 24, static_cast<u32>(off + 8));
    put16(r, 40, id);
    return r;
}

std::vector<u8> std_info(const capsule::FileInfo& fi, u32 attrs, u32 sec, i64 usn) {
    std::vector<u8> v(72, 0);
    put64(v, 0, fi.creation_time);
    put64(v, 8, fi.last_write_time);
    put64(v, 16, fi.change_time);
    put64(v, 24, fi.last_access_time);
    put32(v, 32, attrs);
    put32(v, 52, sec);
    put64(v, 64, static_cast<u64>(usn));
    return v;
}

std::vector<u8> file_name_value(u64 parent_frn, const capsule::FileInfo& fi, u64 alloc,
                                u64 size, u32 flags, u32 reparse, const std::u16string& name,
                                u8 ns) {
    std::vector<u8> v(66 + name.size() * 2, 0);
    put64(v, 0, parent_frn);
    put64(v, 8, fi.creation_time);
    put64(v, 16, fi.last_write_time);
    put64(v, 24, fi.change_time);
    put64(v, 32, fi.last_access_time);
    put64(v, 40, alloc);
    put64(v, 48, size);
    put32(v, 56, flags);
    put32(v, 60, reparse);
    v[64] = static_cast<u8>(name.size());
    v[65] = ns;
    std::memcpy(v.data() + 66, name.data(), name.size() * 2);
    return v;
}

/// COLLATION_FILE_NAME: upcased code units, then the exact units.
bool name_less(const std::u16string& a, const std::u16string& b) {
    const usize n = std::min(a.size(), b.size());
    for (usize i = 0; i < n; ++i) {
        const char16_t ua = vitreo::rtl_upcase(a[i]), ub = vitreo::rtl_upcase(b[i]);
        if (ua != ub) return ua < ub;
    }
    if (a.size() != b.size()) return a.size() < b.size();
    return a < b;
}

std::vector<u8> index_entry(u64 frn, const std::vector<u8>& key, bool last, i64 sub) {
    const usize base = key.empty() ? 16 : align8(16 + key.size());
    std::vector<u8> e(base + (sub >= 0 ? 8 : 0), 0);
    put64(e, 0, key.empty() ? 0 : frn);
    put16(e, 8, static_cast<u16>(e.size()));
    put16(e, 10, static_cast<u16>(key.size()));
    put16(e, 12, static_cast<u16>((sub >= 0 ? 1 : 0) | (last ? 2 : 0)));
    std::memcpy(e.data() + 16, key.data(), key.size());
    if (sub >= 0) put64(e, e.size() - 8, static_cast<u64>(sub));
    return e;
}

std::u16string ascii_upper16(const std::u16string& s) {
    std::u16string o = s;
    for (auto& c : o) c = vitreo::rtl_upcase(c);
    return o;
}

std::mutex g_volumes_mutex;
std::map<capsule::HostFileSystem*, std::weak_ptr<NtfsVolume>> g_volumes;

}  // namespace

/// B-tree of one directory's $I30 index: the root's entries and the
/// INDX blocks by VCN.
struct NtfsVolume::IndexTree {
    std::vector<u8> root_entries;       // entries for INDEX_ROOT, end included
    bool root_has_children = false;
    std::vector<std::vector<u8>> blocks;  // logical (unprotected) INDX blocks
};

std::shared_ptr<NtfsVolume> NtfsVolume::for_filesystem(capsule::HostFileSystem* fs) {
    if (!fs || !fs->ntfs_store()) return nullptr;
    std::lock_guard<std::mutex> g(g_volumes_mutex);
    auto& slot = g_volumes[fs];
    // A filesystem freed and reallocated at the same address is another
    // volume: reuse only an image of this filesystem's store.
    if (auto v = slot.lock(); v && v->m_store == fs->ntfs_store()) return v;
    auto v = std::make_shared<NtfsVolume>(fs, fs->ntfs_store());
    slot = v;
    v->start_watcher(v);
    return v;
}

NtfsVolume::NtfsVolume(capsule::HostFileSystem* fs,
                       std::shared_ptr<capsule::ntfs::NtfsStore> st)
    : m_fs(fs->make_scan_view()), m_store(std::move(st)) {
    m_layout = m_store->layout();
    m_meta_dir = m_store->meta_dir();
    m_meta_marker = m_meta_dir + "/scanned";
    char real[PATH_MAX];
    m_real_root = ::realpath(m_store->host_root().c_str(), real) ? real : m_store->host_root();
    m_upcase.resize(131072);
    for (u32 c = 0; c < 65536; ++c) {
        const char16_t u = vitreo::rtl_upcase(static_cast<char16_t>(c));
        std::memcpy(m_upcase.data() + 2 * c, &u, 2);
    }
    m_sds = sds();
}

NtfsVolume::~NtfsVolume() {
    if (m_stream) {
        auto stream = static_cast<FSEventStreamRef>(m_stream);
        FSEventStreamStop(stream);
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        dispatch_release(static_cast<dispatch_queue_t>(m_queue));
    }
    if (m_watch_lock_fd >= 0) ::close(m_watch_lock_fd);
}

u64 NtfsVolume::mft_records() { return m_store->mft_records(); }

u64 NtfsVolume::free_clusters() {
    capsule::VolumeInfo vi;
    if (m_fs->volume_info(vi) && vi.bytes_per_sector) return vi.free_bytes / kClusterBytes;
    return 0;
}

// ---------------------------------------------------------------------------
// Model
// ---------------------------------------------------------------------------

std::string NtfsVolume::host_path_locked(u64 record) {
    std::vector<const std::u16string*> parts;
    u64 r = record;
    for (int depth = 0; r != store::kRootRecord && depth < 512; ++depth) {
        auto it = m_nodes.find(r);
        if (it == m_nodes.end() || it->second.names.empty()) return {};
        const Name* pick = &it->second.names.front();
        for (const Name& n : it->second.names) if (n.ns != 2) { pick = &n; break; }
        parts.push_back(&pick->name);
        r = pick->parent;
    }
    std::string path = m_store->host_root();
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        path += '/';
        path += utf16_to_utf8(reinterpret_cast<const u16*>((*it)->data()), static_cast<int>((*it)->size()));
    }
    return path;
}

void NtfsVolume::add_child_locked(u64 parent, u64 child) {
    auto it = m_nodes.find(parent);
    if (it == m_nodes.end()) return;
    auto& c = it->second.children;
    if (std::find(c.begin(), c.end(), child) == c.end()) c.push_back(child);
}

void NtfsVolume::drop_child_locked(u64 parent, u64 child) {
    auto it = m_nodes.find(parent);
    if (it == m_nodes.end()) return;
    auto& c = it->second.children;
    c.erase(std::remove(c.begin(), c.end(), child), c.end());
}

/// Names a host entry has on NTFS: one name when no short name is needed,
/// else the Win32 name and its DOS alias (C: "Program Files" + PROGRA~1).
static void names_for(const std::string& utf8, u64 parent, std::vector<std::pair<std::u16string, u8>>& out) {
    const std::u16string name = store::utf16_name(utf8);
    const std::vector<u16> dos = short_name_83::generate(utf8);
    if (dos.empty()) {
        out.emplace_back(name, ascii_upper16(name) == name ? u8{3} : u8{0});
    } else {
        out.emplace_back(std::u16string(dos.begin(), dos.end()), u8{2});
        out.emplace_back(name, u8{1});
    }
    (void)parent;
}

void NtfsVolume::refresh_node_locked(u64 record, const std::string& host_path, u64 parent,
                                     const std::u16string& name) {
    auto fi = m_fs->lstat_host(host_path);
    if (fi.is_err() || (fi.value().file_id & kRecordMask) != record) {
        remove_name_locked(record, parent, name);
        return;
    }
    Node& n = m_nodes[record];
    n.record = record;
    n.seq = static_cast<u16>(fi.value().file_id >> 48);
    n.info = fi.value();
    n.directory = has_attribute(n.info.attributes, capsule::FileAttributes::Directory) &&
                  !has_attribute(n.info.attributes, capsule::FileAttributes::ReparsePoint);
    bool have = false;
    for (const Name& nm : n.names) if (nm.parent == parent && nm.name == name) have = true;
    if (!have) {
        std::vector<std::pair<std::u16string, u8>> ns;
        const usize slash = host_path.find_last_of('/');
        names_for(host_path.substr(slash + 1), parent, ns);
        for (auto& [nm, space] : ns) n.names.push_back(Name{parent, nm, space});
        add_child_locked(parent, record);
    }
    plan_locked(n);
}

void NtfsVolume::remove_name_locked(u64 record, u64 parent, const std::u16string& name) {
    auto it = m_nodes.find(record);
    if (it == m_nodes.end()) return;
    auto& names = it->second.names;
    // The Win32 name and its DOS alias go together.
    const usize before = names.size();
    names.erase(std::remove_if(names.begin(), names.end(), [&](const Name& n) {
        return n.parent == parent && n.ns != 2 && n.name == name;
    }), names.end());
    if (names.size() != before) {
        bool other_in_parent = false;
        for (const Name& n : names) if (n.parent == parent && n.ns != 2) other_in_parent = true;
        if (!other_in_parent) {
            names.erase(std::remove_if(names.begin(), names.end(), [&](const Name& n) {
                return n.parent == parent && n.ns == 2;
            }), names.end());
            drop_child_locked(parent, record);
        }
    }
    if (names.empty()) {
        if (it->second.clusters) (void)m_store->ensure_clusters(record, 0);
        m_nodes.erase(it);
    }
}

void NtfsVolume::scan_locked() {
    m_nodes.clear();
    const std::string& root = m_store->host_root();
    Node& rootn = m_nodes[store::kRootRecord];
    rootn.record = store::kRootRecord;
    rootn.seq = 5;
    rootn.directory = true;
    if (auto fi = m_fs->lstat_host(root); fi.is_ok()) rootn.info = fi.value();
    std::vector<std::pair<u64, std::string>> stack{{store::kRootRecord, root}};
    while (!stack.empty()) {
        auto [dir_rec, dir_path] = stack.back();
        stack.pop_back();
        DIR* d = ::opendir(dir_path.c_str());
        if (!d) continue;
        while (dirent* e = ::readdir(d)) {
            if (!std::strcmp(e->d_name, ".") || !std::strcmp(e->d_name, "..")) continue;
            const std::string child = dir_path + "/" + e->d_name;
            auto fi = m_fs->lstat_host(child);
            if (fi.is_err() || fi.value().host_dev != m_store->root_dev()) continue;
            const u64 rec = fi.value().file_id & kRecordMask;
            if (rec < store::kFirstUserRecord) continue;
            const bool fresh = m_nodes.find(rec) == m_nodes.end();
            Node& n = m_nodes[rec];
            n.record = rec;
            n.seq = static_cast<u16>(fi.value().file_id >> 48);
            n.info = fi.value();
            n.directory = has_attribute(n.info.attributes, capsule::FileAttributes::Directory) &&
                          !has_attribute(n.info.attributes, capsule::FileAttributes::ReparsePoint);
            std::vector<std::pair<std::u16string, u8>> ns;
            names_for(e->d_name, dir_rec, ns);
            for (auto& [nm, space] : ns) n.names.push_back(Name{dir_rec, nm, space});
            m_nodes[dir_rec].children.push_back(rec);
            if (fresh && n.directory) stack.emplace_back(rec, child);
        }
        ::closedir(d);
    }

    // Diff against the state the store last journaled: changes made while
    // no process watched (host edits, other tools) become USN records. A
    // record the store has never journaled is a file that predates the
    // first scan, unless a scan already completed once.
    const bool after_first_scan = ::access((m_meta_marker).c_str(), F_OK) == 0;
    std::set<u64> seen;
    for (auto& [rec, n] : m_nodes) {
        if (rec < store::kFirstUserRecord) continue;
        seen.insert(rec);
        if (n.names.empty()) continue;
        const Name* win = &n.names.back();
        for (const Name& nm : n.names) if (nm.ns != 2) { win = &nm; break; }
        diff_one_locked(rec, n.seq, n.info, n.directory, win->parent, win->name, after_first_scan);
    }
    const u64 hw = m_store->record_high_water();
    for (u64 rec = store::kFirstUserRecord; rec < hw; ++rec) {
        if (seen.count(rec)) continue;
        auto st = m_store->record(rec);
        if (!st || !st->in_use) continue;
        char vol[64];
        std::snprintf(vol, sizeof vol, "/.vol/%llu/%llu", static_cast<unsigned long long>(m_store->root_dev()),
                      static_cast<unsigned long long>(st->ino));
        struct stat vst{};
        if (::lstat(vol, &vst) == 0) continue;  // alive outside the tree (another name)
        if (st->state_valid) {
            const auto pst = m_store->record(st->parent);
            store::ChangeTarget t{make_frn(rec, st->seq), make_frn(st->parent, pst ? pst->seq : 0), st->name,
                                  st->directory ? kFileAttributeDirectory : 0x20u};
            m_store->note_close_reason(t, store::usn_reason::FileDelete);
        }
        m_store->free_record(rec);
    }
    for (auto& [rec, n] : m_nodes) if (!n.directory) plan_locked(n);
    for (auto& [rec, n] : m_nodes) if (n.directory) plan_locked(n);
    m_scanned = true;
    if (!after_first_scan) {
        if (FILE* f = std::fopen(m_meta_marker.c_str(), "w")) std::fclose(f);
    }
}

void NtfsVolume::diff_one_locked(u64 rec, u16 seq, const capsule::FileInfo& info, bool directory,
                                 u64 parent, const std::u16string& name, bool report_new) {
    auto st = m_store->record(rec);
    if (!st) return;
    const auto pst = m_store->record(parent);
    store::ChangeTarget t{make_frn(rec, seq), make_frn(parent, pst ? pst->seq : 0), name,
                          static_cast<u32>(info.attributes)};
    const i64 ct = static_cast<i64>(info.change_time);
    if (st->pending != 0) return;  // a guest handle is still accumulating reasons
    if (!st->state_valid) {
        if (report_new) {
            m_store->note(t, store::usn_reason::FileCreate, false);
            if (!directory && info.size) m_store->note(t, store::usn_reason::DataExtend, false);
            m_store->note(t, 0, true);
        }
    } else if (st->parent != parent || st->name != name) {
        const auto opst = m_store->record(st->parent);
        store::ChangeTarget old{t.frn, make_frn(st->parent, opst ? opst->seq : 0), st->name, t.attributes};
        m_store->note_rename_old(old);
        m_store->note(t, store::usn_reason::RenameNewName, true);
    } else if (st->ctime_ns != ct) {
        u32 reason = store::usn_reason::BasicInfoChange;
        if (!directory && info.size > st->size) reason = store::usn_reason::DataExtend;
        else if (!directory && info.size < st->size) reason = store::usn_reason::DataTruncation;
        else if (!directory && info.last_write_time > static_cast<u64>(st->ctime_ns)) reason = store::usn_reason::DataOverwrite;
        m_store->note(t, reason, true);
    } else {
        return;
    }
    m_store->set_state(rec, parent, name, ct, info.size, directory);
}

// ---------------------------------------------------------------------------
// Host changes while the volume is in use: FSEvents, one watcher per capsule.
// ---------------------------------------------------------------------------

namespace {
struct WatchContext {
    std::weak_ptr<NtfsVolume> volume;
};
void watch_callback(ConstFSEventStreamRef, void* info, size_t count, void* paths,
                    const FSEventStreamEventFlags flags[], const FSEventStreamEventId[]) {
    auto* ctx = static_cast<WatchContext*>(info);
    auto vol = ctx->volume.lock();
    if (!vol) return;
    auto** list = static_cast<char**>(paths);
    std::vector<std::string> changed;
    bool rescan = false;
    for (size_t i = 0; i < count; ++i) {
        if (flags[i] & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
                        kFSEventStreamEventFlagKernelDropped)) rescan = true;
        changed.emplace_back(list[i]);
    }
    vol->on_host_changes(changed, rescan);
}
}  // namespace

void NtfsVolume::start_watcher(const std::shared_ptr<NtfsVolume>& self) {
    std::lock_guard<std::mutex> g(m_mutex);
    if (m_stream) return;
    if (m_watch_lock_fd < 0) {
        m_watch_lock_fd = ::open((m_meta_dir + "/watcher.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    }
    // One process per capsule journals host changes; the others take over
    // when it exits (the lock dies with it).
    if (m_watch_lock_fd < 0 || ::flock(m_watch_lock_fd, LOCK_EX | LOCK_NB) != 0) return;
    char real[PATH_MAX];
    m_real_root = ::realpath(m_store->host_root().c_str(), real) ? real : m_store->host_root();
    auto* ctx = new WatchContext{self};
    FSEventStreamContext sc{0, ctx, nullptr, [](const void* p) { delete static_cast<const WatchContext*>(p); }, nullptr};
    CFStringRef path = CFStringCreateWithCString(nullptr, m_real_root.c_str(), kCFStringEncodingUTF8);
    CFArrayRef arr = CFArrayCreate(nullptr, reinterpret_cast<const void**>(&path), 1, &kCFTypeArrayCallBacks);
    FSEventStreamRef stream = FSEventStreamCreate(nullptr, &watch_callback, &sc, arr, kFSEventStreamEventIdSinceNow,
                                                  0.2, kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer);
    CFRelease(arr);
    CFRelease(path);
    if (!stream) return;
    dispatch_queue_t q = dispatch_queue_create("vitreo.ntfs.usn", DISPATCH_QUEUE_SERIAL);
    FSEventStreamSetDispatchQueue(stream, q);
    if (!FSEventStreamStart(stream)) {
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        dispatch_release(q);
        return;
    }
    m_stream = stream;
    m_queue = q;
}

std::optional<u64> NtfsVolume::find_record_locked(const std::string& host_path) {
    if (host_path.size() < m_real_root.size()) return std::nullopt;
    std::string rel = host_path.substr(m_real_root.size());
    u64 cur = store::kRootRecord;
    usize pos = 0;
    while (pos < rel.size()) {
        if (rel[pos] == '/') { ++pos; continue; }
        const usize next = rel.find('/', pos);
        const std::u16string comp = store::utf16_name(rel.substr(pos, next == std::string::npos ? std::string::npos : next - pos));
        auto it = m_nodes.find(cur);
        if (it == m_nodes.end()) return std::nullopt;
        bool found = false;
        for (u64 ch : it->second.children) {
            auto c = m_nodes.find(ch);
            if (c == m_nodes.end()) continue;
            for (const Name& nm : c->second.names) {
                if (nm.parent == cur && nm.ns != 2 && nm.name == comp) { cur = ch; found = true; break; }
            }
            if (found) break;
        }
        if (!found) return std::nullopt;
        if (next == std::string::npos) break;
        pos = next;
    }
    return cur;
}

void NtfsVolume::reconcile_path_locked(const std::string& host_path) {
    if (host_path.size() <= m_real_root.size() || host_path.compare(0, m_real_root.size(), m_real_root) != 0 ||
        host_path[m_real_root.size()] != '/') return;
    const std::string path = m_store->host_root() + host_path.substr(m_real_root.size());
    auto fi = m_fs->lstat_host(path);
    if (fi.is_ok() && fi.value().host_dev == m_store->root_dev()) {
        const usize slash = path.find_last_of('/');
        auto parent = m_fs->lstat_host(path.substr(0, slash));
        if (parent.is_err()) return;
        const std::string leaf = path.substr(slash + 1);
        std::vector<std::pair<std::u16string, u8>> ns;
        names_for(leaf, 0, ns);
        const std::u16string& win = ns.back().first;
        const bool dir = has_attribute(fi.value().attributes, capsule::FileAttributes::Directory) &&
                         !has_attribute(fi.value().attributes, capsule::FileAttributes::ReparsePoint);
        diff_one_locked(fi.value().file_id & kRecordMask, static_cast<u16>(fi.value().file_id >> 48), fi.value(),
                        dir, parent.value().file_id & kRecordMask, win, true);
        return;
    }
    // Gone from the host: the model knows which record that name was.
    auto rec = find_record_locked(host_path);
    if (!rec || *rec < store::kFirstUserRecord) return;
    auto st = m_store->record(*rec);
    if (!st || !st->in_use || !st->state_valid || st->pending) return;
    char vol[64];
    std::snprintf(vol, sizeof vol, "/.vol/%llu/%llu", static_cast<unsigned long long>(m_store->root_dev()),
                  static_cast<unsigned long long>(st->ino));
    struct stat vst{};
    if (::lstat(vol, &vst) == 0) return;  // moved: its new name has its own event
    const auto pst = m_store->record(st->parent);
    store::ChangeTarget t{make_frn(*rec, st->seq), make_frn(st->parent, pst ? pst->seq : 0), st->name,
                          st->directory ? kFileAttributeDirectory : 0x20u};
    m_store->note_close_reason(t, store::usn_reason::FileDelete);
    m_store->free_record(*rec);
}

void NtfsVolume::on_host_changes(const std::vector<std::string>& paths, bool rescan) {
    // A guest operation journals its own change right after making it;
    // FSEvents can report the host side of it first. Let those hooks finish
    // so the diff sees the state they recorded.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    sync();
    std::lock_guard<std::mutex> g(m_mutex);
    for (const std::string& p : paths) {
        reconcile_path_locked(p);
        if (rescan) {
            const std::string host = m_store->host_root() + (p.size() > m_real_root.size() ? p.substr(m_real_root.size()) : "");
            if (DIR* d = ::opendir(host.c_str())) {
                while (dirent* e = ::readdir(d)) {
                    if (!std::strcmp(e->d_name, ".") || !std::strcmp(e->d_name, "..")) continue;
                    reconcile_path_locked(p + "/" + e->d_name);
                }
                ::closedir(d);
            }
        }
    }
}

void NtfsVolume::replay_locked(i64 from, i64 to) {
    std::vector<u8> buf(65536);
    i64 pos = from;
    while (pos < to) {
        const i64 next = m_store->read_journal(pos, buf);
        (void)next;
        usize off = 0;
        const usize avail = static_cast<usize>(std::min<i64>(to - pos, static_cast<i64>(buf.size())));
        while (off + 60 <= avail) {
            u32 len = 0;
            std::memcpy(&len, buf.data() + off, 4);
            if (len == 0) {  // page padding
                off = (off / 4096 + 1) * 4096;
                continue;
            }
            if (off + len > avail || len < 60) break;
            u64 frn = 0, parent = 0;
            u32 reason = 0;
            u16 nl = 0;
            std::memcpy(&frn, buf.data() + off + 8, 8);
            std::memcpy(&parent, buf.data() + off + 16, 8);
            std::memcpy(&reason, buf.data() + off + 40, 4);
            std::memcpy(&nl, buf.data() + off + 56, 2);
            std::u16string name(nl / 2, u'\0');
            std::memcpy(name.data(), buf.data() + off + 60, nl);
            const u64 rec = frn & kRecordMask, prec = parent & kRecordMask;
            const std::string ppath = host_path_locked(prec);
            const std::string path = ppath.empty() ? std::string() :
                ppath + "/" + utf16_to_utf8(reinterpret_cast<const u16*>(name.data()), static_cast<int>(name.size()));
            if (reason & (store::usn_reason::FileDelete | store::usn_reason::RenameOldName)) {
                remove_name_locked(rec, prec, name);
            } else if (!path.empty()) {
                refresh_node_locked(rec, path, prec, name);
                // Directory sizes are not part of a FILE_NAME, but a directory
                // that was not known yet needs its children.
                auto it = m_nodes.find(rec);
                if (it != m_nodes.end() && it->second.directory && it->second.children.empty() &&
                    (reason & (store::usn_reason::RenameNewName | store::usn_reason::FileCreate))) {
                    if (DIR* d = ::opendir(path.c_str())) {
                        while (dirent* e = ::readdir(d)) {
                            if (!std::strcmp(e->d_name, ".") || !std::strcmp(e->d_name, "..")) continue;
                            auto fi = m_fs->lstat_host(path + "/" + e->d_name);
                            if (fi.is_err()) continue;
                            refresh_node_locked(fi.value().file_id & kRecordMask, path + "/" + e->d_name, rec,
                                                store::utf16_name(e->d_name));
                        }
                        ::closedir(d);
                    }
                }
            }
            off += len;
        }
        pos += static_cast<i64>(std::max<usize>(off, 8));
        if (off == 0) break;
    }
}

void NtfsVolume::sync() {
    std::lock_guard<std::mutex> g(m_mutex);
    const store::JournalInfo j = m_store->journal();
    if (!m_scanned) {
        scan_locked();
        m_synced_usn = m_store->journal().next;
        m_trees.clear();
        rebuild_runs_locked();
        ++m_generation;
        return;
    }
    if (j.next > m_synced_usn) {
        replay_locked(std::max(m_synced_usn, j.first), j.next);
        m_synced_usn = j.next;
        for (auto& [rec, n] : m_nodes) if (n.directory) plan_locked(n);
        m_trees.clear();
        rebuild_runs_locked();
        ++m_generation;
    }
}

// ---------------------------------------------------------------------------
// Records
// ---------------------------------------------------------------------------

std::vector<u8> NtfsVolume::index_entries_locked(u64 dir_record, std::vector<std::vector<u8>>& out) {
    struct Item { const std::u16string* name; std::vector<u8> key; u64 frn; };
    std::vector<Item> items;
    auto dit = m_nodes.find(dir_record);
    if (dit == m_nodes.end()) return {};
    const u64 dir_frn = make_frn(dir_record, dit->second.seq);
    auto add_node = [&](const Node& c) {
        for (const Name& nm : c.names) {
            if (nm.parent != dir_record) continue;
            const u64 alloc = c.directory || c.resident ? (c.resident && !c.directory ? align8(c.info.size) : 0)
                                                         : c.clusters * kClusterBytes;
            u32 flags = static_cast<u32>(c.info.attributes);
            if (c.directory) flags = (flags & ~kFileAttributeDirectory) | kFileNameIndexPresent;
            items.push_back(Item{&nm.name, file_name_value(dir_frn, c.info, alloc, c.directory ? 0 : c.info.size,
                                                           flags, 0, nm.name, nm.ns),
                                 make_frn(c.record, c.seq)});
        }
    };
    for (u64 ch : dit->second.children) {
        auto it = m_nodes.find(ch);
        if (it != m_nodes.end()) add_node(it->second);
    }
    if (dir_record == store::kRootRecord) {
        // System files 0-11 and "." are entries of the root index.
        static const char* kNames[] = {"$MFT", "$MFTMirr", "$LogFile", "$Volume", "$AttrDef", ".",
                                       "$Bitmap", "$Boot", "$BadClus", "$Secure", "$UpCase", "$Extend"};
        for (u64 r = 0; r < 12; ++r) {
            capsule::FileInfo fi = dit->second.info;
            const bool dir = r == 5 || r == 11;
            items.push_back(Item{nullptr, file_name_value(dir_frn, fi, 0, 0, dir ? 0x10000006u : 0x6u, 0,
                                                          w16(kNames[r]), 3),
                                 make_frn(r, static_cast<u16>(r))});
        }
    }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        const u8 la = a.key[64], lb = b.key[64];
        std::u16string na(la, u'\0'), nb(lb, u'\0');
        std::memcpy(na.data(), a.key.data() + 66, la * 2u);
        std::memcpy(nb.data(), b.key.data() + 66, lb * 2u);
        return name_less(na, nb);
    });
    out.clear();
    for (auto& it : items) out.push_back(index_entry(it.frn, it.key, false, -1));
    return {};
}

const NtfsVolume::IndexTree& NtfsVolume::index_tree_locked(u64 dir_record) {
    auto cached = m_trees.find(dir_record);
    if (cached != m_trees.end()) return *cached->second;
    auto tree = std::make_shared<IndexTree>();
    std::vector<std::vector<u8>> entries;
    index_entries_locked(dir_record, entries);
    usize total = 16;
    for (auto& e : entries) total += e.size();
    // Room for the index in the record: what remains after the header,
    // $STANDARD_INFORMATION, the names, $INDEX_ALLOCATION, $BITMAP, the
    // INDEX_ROOT attribute header and the end marker.
    usize names = 0;
    if (auto nit = m_nodes.find(dir_record); nit != m_nodes.end()) {
        for (const Name& nm : nit->second.names) names += align8(24 + 66 + nm.name.size() * 2);
    }
    if (dir_record == store::kRootRecord) names = 96;
    const usize fixed = 56 + 96 + names + 80 + 40 + 32 + 32 + 8;
    const usize kRootBudget = fixed < kRecordBytes ? kRecordBytes - fixed + 32 : 64;
    if (total + 32 <= kRootBudget) {
        for (auto& e : entries) tree->root_entries.insert(tree->root_entries.end(), e.begin(), e.end());
        const auto end = index_entry(0, {}, true, -1);
        tree->root_entries.insert(tree->root_entries.end(), end.begin(), end.end());
        m_trees[dir_record] = tree;
        return *tree;
    }
    // Bottom-up B-tree: leaves packed full, the entry after a full node
    // moves up as the separator whose subnode is that node.
    struct Item { std::vector<u8> entry; i64 left; };
    std::vector<Item> level;
    for (auto& e : entries) level.push_back(Item{std::move(e), -1});
    i64 rightmost = -1;
    constexpr usize kCapacity = kIndexBlock - 64;  // node header at 24, entries at 64
    for (;;) {
        std::vector<Item> up;
        usize start_blocks = tree->blocks.size();
        std::vector<Item> cur;
        usize cur_size = 0;
        i64 new_rightmost = -1;
        auto emit = [&](i64 end_sub) {
            std::vector<u8> blk(kIndexBlock, 0);
            std::memcpy(blk.data(), "INDX", 4);
            put16(blk, 4, 40);
            put16(blk, 6, 9);
            put64(blk, 16, tree->blocks.size());
            usize off = 64;
            bool children = false;
            for (auto& it : cur) {
                std::vector<u8> e = it.entry;
                if (it.left >= 0) {
                    e.resize(e.size() + 8);
                    put16(e, 8, static_cast<u16>(e.size()));
                    put16(e, 12, static_cast<u16>(1));
                    put64(e, e.size() - 8, static_cast<u64>(it.left));
                    children = true;
                }
                std::memcpy(blk.data() + off, e.data(), e.size());
                off += e.size();
            }
            const auto end = index_entry(0, {}, true, end_sub);
            if (end_sub >= 0) children = true;
            std::memcpy(blk.data() + off, end.data(), end.size());
            off += end.size();
            put32(blk, 24, 40);
            put32(blk, 28, static_cast<u32>(off - 24));
            put32(blk, 32, kIndexBlock - 24);
            blk[36] = children ? 1 : 0;
            put16(blk, 40, 1);
            tree->blocks.push_back(std::move(blk));
            return static_cast<i64>(tree->blocks.size() - 1);
        };
        for (usize i = 0; i < level.size(); ++i) {
            Item& it = level[i];
            const usize sz = it.entry.size() + (it.left >= 0 ? 8 : 0);
            if (!cur.empty() && cur_size + sz + 24 > kCapacity && i + 1 < level.size()) {
                const i64 blk = emit(it.left);
                up.push_back(Item{it.entry, blk});
                cur.clear();
                cur_size = 0;
                continue;
            }
            cur.push_back(it);
            cur_size += sz;
        }
        new_rightmost = emit(rightmost);
        (void)start_blocks;
        rightmost = new_rightmost;
        usize up_total = 24;
        for (auto& u : up) up_total += u.entry.size() + 8;
        if (up_total + 32 <= kRootBudget) {
            for (auto& u : up) {
                std::vector<u8> e = u.entry;
                e.resize(e.size() + 8);
                put16(e, 8, static_cast<u16>(e.size()));
                put16(e, 12, 1);
                put64(e, e.size() - 8, static_cast<u64>(u.left));
                tree->root_entries.insert(tree->root_entries.end(), e.begin(), e.end());
            }
            const auto end = index_entry(0, {}, true, rightmost);
            tree->root_entries.insert(tree->root_entries.end(), end.begin(), end.end());
            tree->root_has_children = true;
            break;
        }
        level = std::move(up);
    }
    m_trees[dir_record] = tree;
    return *tree;
}

void NtfsVolume::plan_locked(Node& n) {
    u64 want = 0;
    if (n.directory) {
        m_trees.erase(n.record);
        const IndexTree& t = index_tree_locked(n.record);
        want = t.blocks.size();
        n.resident = true;
    } else if (has_attribute(n.info.attributes, capsule::FileAttributes::ReparsePoint)) {
        n.resident = true;
    } else {
        // Resident when the record still fits (layout probe: 100 bytes
        // resident, 5000 not).
        usize names = 0;
        for (const Name& nm : n.names) names += align8(24 + 66 + nm.name.size() * 2);
        const usize resident_size = 56 + 96 + names + align8(24 + n.info.size) + 8;
        n.resident = n.info.size == 0 || resident_size <= kRecordBytes;
        want = n.resident ? 0 : ceil_div(n.info.size, kClusterBytes);
    }
    if (want != n.clusters || (want && !n.lcn)) {
        if (m_store->ensure_clusters(n.record, want)) {
            auto st = m_store->record(n.record);
            n.clusters = st ? st->clusters : 0;
            n.lcn = st ? st->lcn : 0;
        }
    } else if (want) {
        auto st = m_store->record(n.record);
        if (st) { n.lcn = st->lcn; n.clusters = st->clusters; }
    }
}

void NtfsVolume::rebuild_runs_locked() {
    m_runs.clear();
    for (auto& [rec, n] : m_nodes) {
        if (n.clusters) m_runs[n.lcn] = {n.clusters, rec};
    }
}

std::vector<u8> NtfsVolume::build_record_locked(u64 record) {
    if (record < store::kFirstUserRecord && record != store::kRootRecord) {
        return build_system_record_locked(record);
    }
    auto it = m_nodes.find(record);
    if (it == m_nodes.end()) return {};
    Node& n = it->second;
    std::vector<Attr> attrs;
    u32 attr_word = static_cast<u32>(n.info.attributes);
    if (record == store::kRootRecord) attr_word = 0x16;  // root: hidden|system|directory
    const u32 si_attrs = n.directory ? (attr_word & ~kFileAttributeDirectory) : attr_word;
    {
        Attr a; a.type = kStdInfo;
        a.value = std_info(n.info, si_attrs & ~kFileAttributeDirectory, kDefaultSecurityId,
                           m_store->last_usn(record));
        attrs.push_back(std::move(a));
    }
    const u64 alloc = n.directory ? 0 : (n.resident ? align8(n.info.size) : n.clusters * kClusterBytes);
    const u64 size = n.directory ? 0 : n.info.size;
    u32 fn_flags = attr_word;
    if (n.directory) fn_flags = (fn_flags & ~kFileAttributeDirectory) | kFileNameIndexPresent;
    u16 links = 0;
    if (record == store::kRootRecord) {
        Attr a; a.type = kFileName; a.indexed = 1;
        a.value = file_name_value(make_frn(5, 5), n.info, 0, 0, 0x10000006u, 0, w16("."), 3);
        attrs.push_back(std::move(a));
        links = 1;
    } else {
        for (const Name& nm : n.names) {
            const auto pst = m_nodes.find(nm.parent);
            const u16 pseq = pst != m_nodes.end() ? pst->second.seq : 0;
            Attr a; a.type = kFileName; a.indexed = 1;
            a.value = file_name_value(make_frn(nm.parent, pseq), n.info, alloc, size, fn_flags, 0, nm.name, nm.ns);
            attrs.push_back(std::move(a));
            ++links;
        }
    }
    if (n.directory) {
        const IndexTree& t = index_tree_locked(record);
        Attr root; root.type = kIndexRoot; root.name = w16("$I30");
        root.value.assign(32, 0);
        put32(root.value, 0, kFileName);
        put32(root.value, 4, 1);              // COLLATION_FILE_NAME
        put32(root.value, 8, kIndexBlock);
        root.value[12] = 1;                   // clusters per index block
        put32(root.value, 16, 16);
        put32(root.value, 20, static_cast<u32>(16 + t.root_entries.size()));
        put32(root.value, 24, static_cast<u32>(16 + t.root_entries.size()));
        root.value[28] = t.root_has_children ? 1 : 0;
        root.value.insert(root.value.end(), t.root_entries.begin(), t.root_entries.end());
        attrs.push_back(std::move(root));
        if (!t.blocks.empty() && n.clusters >= t.blocks.size()) {
            Attr ia; ia.type = kIndexAlloc; ia.name = w16("$I30"); ia.nonres = true;
            ia.alloc = ia.size = ia.init = t.blocks.size() * kIndexBlock;
            ia.runs = {Run{static_cast<i64>(n.lcn), t.blocks.size()}};
            ia.vcns = t.blocks.size();
            attrs.push_back(std::move(ia));
            Attr bm; bm.type = kBitmapAttr; bm.name = w16("$I30");
            bm.value.assign(align8(ceil_div(t.blocks.size(), 8)), 0);
            for (usize b = 0; b < t.blocks.size(); ++b) bm.value[b / 8] |= static_cast<u8>(1u << (b % 8));
            attrs.push_back(std::move(bm));
        }
    } else if (has_attribute(n.info.attributes, capsule::FileAttributes::ReparsePoint)) {
        // A host symbolic link: an empty $DATA; the reparse data itself is a
        // gap.
        Attr d; d.type = kData;
        attrs.push_back(std::move(d));
    } else {
        Attr d; d.type = kData;
        if (n.resident) {
            d.value.resize(n.info.size);
            if (n.info.size) {
                const std::string path = host_path_locked(record);
                const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
                if (fd >= 0) {
                    (void)::pread(fd, d.value.data(), d.value.size(), 0);
                    ::close(fd);
                }
            }
        } else {
            d.nonres = true;
            d.alloc = n.clusters * kClusterBytes;
            d.size = d.init = n.info.size;
            d.runs = {Run{static_cast<i64>(n.lcn), n.clusters}};
            d.vcns = n.clusters;
        }
        attrs.push_back(std::move(d));
    }
    const u16 flags = static_cast<u16>(1 | (n.directory ? 2 : 0));
    std::vector<u8> r = encode_record(record, n.seq, flags, links, attrs);
    if (r.empty()) {
        // Too many names for one record: an $ATTRIBUTE_LIST with extension
        // records is not generated. Keep the first name only.
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntfs!MFT: file record needing an $ATTRIBUTE_LIST\n");
        });
        std::vector<Attr> trimmed;
        bool name_kept = false;
        for (auto& a : attrs) {
            if (a.type == kFileName) { if (name_kept) continue; name_kept = true; }
            trimmed.push_back(a);
        }
        r = encode_record(record, n.seq, flags, 1, trimmed);
    }
    return r;
}

std::vector<u8> NtfsVolume::build_system_record_locked(u64 record) {
    const capsule::FileInfo& root_info = m_nodes[store::kRootRecord].info;
    capsule::FileInfo fi = root_info;
    const store::Layout& L = m_layout;
    auto named = [&](const char* name, u64 parent, u64 alloc, u64 size, u32 flags) {
        Attr a; a.type = kFileName; a.indexed = 1;
        const u16 pseq = parent == store::kRootRecord ? 5 : static_cast<u16>(parent);
        a.value = file_name_value(make_frn(parent, pseq), fi, alloc, size, flags, 0, w16(name), parent == store::kExtendRecord ? 0 : 3);
        return a;
    };
    auto si = [&](u32 attrs) {
        Attr a; a.type = kStdInfo;
        a.value = std_info(fi, attrs, kDefaultSecurityId, 0);
        return a;
    };
    auto data_run = [&](u64 lcn, u64 clusters, u64 size, const char* name = nullptr) {
        Attr a; a.type = kData; a.nonres = true;
        if (name) a.name = w16(name);
        a.alloc = clusters * kClusterBytes; a.size = a.init = size;
        a.runs = {Run{static_cast<i64>(lcn), clusters}};
        a.vcns = clusters;
        return a;
    };
    std::vector<Attr> attrs;
    u16 seq = static_cast<u16>(record);
    u16 flags = 1;
    u16 links = 1;
    const u64 mft_bytes = mft_records() * kRecordBytes;
    switch (record) {
    case 0: {
        attrs = {si(6), named("$MFT", 5, mft_bytes, mft_bytes, 6), data_run(L.mft_lcn, mft_bytes / kClusterBytes, mft_bytes)};
        Attr bm; bm.type = kBitmapAttr; bm.nonres = true;
        bm.size = bm.init = align8(ceil_div(mft_records(), 8));
        bm.alloc = L.mftbitmap_clusters * kClusterBytes;
        bm.runs = {Run{static_cast<i64>(L.mftbitmap_lcn), L.mftbitmap_clusters}};
        bm.vcns = L.mftbitmap_clusters;
        attrs.push_back(bm);
        seq = 1;
        break;
    }
    case 1: attrs = {si(6), named("$MFTMirr", 5, 4096, 4096, 6), data_run(L.mftmirr_lcn, 1, 4096)}; seq = 1; break;
    case 2: attrs = {si(6), named("$LogFile", 5, L.logfile_clusters * kClusterBytes, L.logfile_clusters * kClusterBytes, 6),
                     data_run(L.logfile_lcn, L.logfile_clusters, L.logfile_clusters * kClusterBytes)}; break;
    case 3: {
        attrs = {si(6), named("$Volume", 5, 0, 0, 6)};
        Attr vn; vn.type = kVolName;
        capsule::VolumeInfo vi;
        if (m_fs->volume_info(vi)) {
            const std::u16string label = store::utf16_name(vi.label);
            vn.value.resize(label.size() * 2);
            std::memcpy(vn.value.data(), label.data(), vn.value.size());
        }
        attrs.push_back(vn);
        Attr info; info.type = kVolInfo; info.value.assign(12, 0);
        info.value[8] = 3; info.value[9] = 1;   // NTFS 3.1
        attrs.push_back(info);
        Attr d; d.type = kData; attrs.push_back(d);
        break;
    }
    case 4: attrs = {si(6), named("$AttrDef", 5, 4096, 2560, 6), data_run(L.attrdef_lcn, 1, 2560)}; break;
    case 6: {
        const u64 bytes = align8(ceil_div(L.total_clusters, 8));
        attrs = {si(6), named("$Bitmap", 5, L.bitmap_clusters * kClusterBytes, bytes, 6),
                 data_run(L.bitmap_lcn, L.bitmap_clusters, bytes)};
        break;
    }
    case 7: attrs = {si(6), named("$Boot", 5, 8192, 8192, 6), data_run(0, 2, 8192)}; break;
    case 8: {
        attrs = {si(6), named("$BadClus", 5, 0, 0, 6)};
        Attr d; d.type = kData; attrs.push_back(d);
        Attr bad; bad.type = kData; bad.nonres = true; bad.name = w16("$Bad");
        bad.alloc = bad.size = L.total_clusters * kClusterBytes; bad.init = 0;
        bad.runs = {Run{-1, L.total_clusters}}; bad.vcns = L.total_clusters;
        attrs.push_back(bad);
        break;
    }
    case 9: {
        attrs = {si(0x20000006), named("$Secure", 5, 0, 0, 0x20000006)};
        attrs.push_back(data_run(L.secure_lcn, L.secure_clusters, m_sds.size(), "$SDS"));
        // $SDH (hash, id) and $SII (id) views of the single descriptor.
        u32 hash = 0, sdlen = 0;
        std::memcpy(&hash, m_sds.data(), 4);
        std::memcpy(&sdlen, m_sds.data() + 16, 4);
        auto view_root = [&](const char* name, u32 collation, std::vector<u8> key) {
            Attr r; r.type = kIndexRoot; r.name = w16(name);
            r.value.assign(32, 0);
            put32(r.value, 4, collation);
            put32(r.value, 8, kIndexBlock);
            r.value[12] = 1;
            std::vector<u8> e(align8(16 + key.size() + 20), 0);
            put16(e, 0, static_cast<u16>(16 + key.size()));  // data offset
            put16(e, 2, 20);                                    // data length
            put16(e, 8, static_cast<u16>(e.size()));
            put16(e, 10, static_cast<u16>(key.size()));
            std::memcpy(e.data() + 16, key.data(), key.size());
            std::memcpy(e.data() + 16 + key.size(), m_sds.data(), 20);
            const auto end = index_entry(0, {}, true, -1);
            put32(r.value, 16, 16);
            put32(r.value, 20, static_cast<u32>(16 + e.size() + end.size()));
            put32(r.value, 24, static_cast<u32>(16 + e.size() + end.size()));
            r.value.insert(r.value.end(), e.begin(), e.end());
            r.value.insert(r.value.end(), end.begin(), end.end());
            return r;
        };
        std::vector<u8> sdh_key(8, 0); put32(sdh_key, 0, hash); put32(sdh_key, 4, kDefaultSecurityId);
        std::vector<u8> sii_key(4, 0); put32(sii_key, 0, kDefaultSecurityId);
        attrs.push_back(view_root("$SDH", 18, sdh_key));   // COLLATION_NTOFS_SECURITY_HASH
        attrs.push_back(view_root("$SII", 16, sii_key));   // COLLATION_NTOFS_ULONG
        flags = 0x9;
        (void)sdlen;
        break;
    }
    case 10: attrs = {si(6), named("$UpCase", 5, 131072, 131072, 6), data_run(L.upcase_lcn, 32, 131072)}; break;
    case 11: {
        attrs = {si(0x6), named("$Extend", 5, 0, 0, 0x10000006)};
        struct Child { const char* name; u64 rec; };
        const Child kids[] = {{"$ObjId", store::kObjIdRecord}, {"$Quota", store::kQuotaRecord},
                              {"$Reparse", store::kReparseRecord}, {"$UsnJrnl", store::kUsnJrnlRecord}};
        Attr r; r.type = kIndexRoot; r.name = w16("$I30");
        r.value.assign(32, 0);
        put32(r.value, 0, kFileName); put32(r.value, 4, 1); put32(r.value, 8, kIndexBlock); r.value[12] = 1;
        std::vector<u8> entries;
        for (const Child& k : kids) {
            const u32 f = k.rec == store::kUsnJrnlRecord ? 0x26u : 0x20000006u;
            const auto key = file_name_value(make_frn(11, 11), fi, 0, 0, f, 0, w16(k.name), 0);
            const auto e = index_entry(make_frn(k.rec, 1), key, false, -1);
            entries.insert(entries.end(), e.begin(), e.end());
        }
        const auto end = index_entry(0, {}, true, -1);
        entries.insert(entries.end(), end.begin(), end.end());
        put32(r.value, 16, 16);
        put32(r.value, 20, static_cast<u32>(16 + entries.size()));
        put32(r.value, 24, static_cast<u32>(16 + entries.size()));
        r.value.insert(r.value.end(), entries.begin(), entries.end());
        attrs.push_back(r);
        flags = 3;
        break;
    }
    case 12: case 13: case 14: case 15: {
        // In use, nameless reserved records (layout probe).
        Attr d; d.type = kData;
        attrs = {si(6), d};
        links = 0;
        break;
    }
    case store::kQuotaRecord: case store::kObjIdRecord: case store::kReparseRecord: {
        const char* name = record == store::kQuotaRecord ? "$Quota" : record == store::kObjIdRecord ? "$ObjId" : "$Reparse";
        attrs = {si(0x20000006), named(name, 11, 0, 0, 0x20000006)};
        auto empty_view = [&](const char* vname, u32 collation) {
            Attr r; r.type = kIndexRoot; r.name = w16(vname);
            r.value.assign(32, 0);
            put32(r.value, 4, collation); put32(r.value, 8, kIndexBlock); r.value[12] = 1;
            const auto end = index_entry(0, {}, true, -1);
            put32(r.value, 16, 16);
            put32(r.value, 20, static_cast<u32>(16 + end.size()));
            put32(r.value, 24, static_cast<u32>(16 + end.size()));
            r.value.insert(r.value.end(), end.begin(), end.end());
            return r;
        };
        if (record == store::kQuotaRecord) { attrs.push_back(empty_view("$O", 17)); attrs.push_back(empty_view("$Q", 16)); }
        else if (record == store::kObjIdRecord) attrs.push_back(empty_view("$O", 19));
        else attrs.push_back(empty_view("$R", 19));
        flags = 0xd;
        seq = 1;
        break;
    }
    case store::kUsnJrnlRecord: {
        const store::JournalInfo j = m_store->journal();
        if (!j.active) return {};
        attrs = {si(0x26), named("$UsnJrnl", 11, 0, 0, 0x26)};
        Attr jd; jd.type = kData; jd.nonres = true; jd.name = w16("$J");
        const u64 first_vcn = static_cast<u64>(j.first) / kClusterBytes;
        const u64 next_vcn = ceil_div(static_cast<u64>(j.next), kClusterBytes);
        if (first_vcn) jd.runs.push_back(Run{-1, first_vcn});
        // Live clusters map onto the ring: VCN v -> ring + v % ring_size.
        for (u64 v = first_vcn; v < next_vcn;) {
            const u64 slot = v % j.ring_clusters;
            const u64 n = std::min(next_vcn - v, j.ring_clusters - slot);
            jd.runs.push_back(Run{static_cast<i64>(j.ring_lcn + slot), n});
            v += n;
        }
        jd.vcns = next_vcn;
        jd.alloc = next_vcn * kClusterBytes;
        jd.size = jd.init = static_cast<u64>(j.next);
        attrs.push_back(jd);
        Attr mx; mx.type = kData; mx.name = w16("$Max"); mx.value.assign(32, 0);
        put64(mx.value, 0, j.max_size); put64(mx.value, 8, j.delta);
        put64(mx.value, 16, j.id); put64(mx.value, 24, static_cast<u64>(j.lowest));
        attrs.push_back(mx);
        flags = 5;
        seq = 1;
        break;
    }
    default:
        return {};
    }
    return encode_record(record, seq, flags, links, attrs);
}

void NtfsVolume::protect(std::vector<u8>& rec, u32 block) const {
    const u16 usa = static_cast<u16>(rec[4] | (rec[5] << 8));
    const u16 count = static_cast<u16>(rec[6] | (rec[7] << 8));
    const u16 usn = static_cast<u16>(rec[usa] | (rec[usa + 1] << 8));
    for (u32 i = 1; i < count && i * 512 <= block; ++i) {
        u8* tail = rec.data() + i * 512 - 2;
        rec[usa + 2 * i] = tail[0];
        rec[usa + 2 * i + 1] = tail[1];
        tail[0] = static_cast<u8>(usn);
        tail[1] = static_cast<u8>(usn >> 8);
    }
}

std::optional<std::vector<u8>> NtfsVolume::file_record(u64 record, u64& returned) {
    sync();
    std::lock_guard<std::mutex> g(m_mutex);
    if (record >= mft_records()) return std::nullopt;
    for (i64 r = static_cast<i64>(record); r >= 0; --r) {
        std::vector<u8> rec = build_record_locked(static_cast<u64>(r));
        if (!rec.empty()) {
            returned = static_cast<u64>(r);
            return rec;
        }
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Metafile contents
// ---------------------------------------------------------------------------

std::vector<u8> NtfsVolume::boot_sector() const {
    std::vector<u8> b(512, 0);
    b[0] = 0xEB; b[1] = 0x52; b[2] = 0x90;
    std::memcpy(b.data() + 3, "NTFS    ", 8);
    put16(b, 11, 512);
    b[13] = 8;                    // sectors per cluster
    b[21] = 0xF8;                 // fixed disk
    put16(b, 24, 63);
    put16(b, 26, 255);
    put32(b, 28, 2048);           // hidden sectors: the partition starts at 1 MiB
    put32(b, 36, 0x00800080);
    put64(b, 40, number_sectors());
    put64(b, 48, m_layout.mft_lcn);
    put64(b, 56, m_layout.mftmirr_lcn);
    b[64] = 0xF6;                 // 2^10 = 1024-byte records
    b[68] = 0x01;                 // one cluster per index block
    put64(b, 72, m_store->serial64());
    b[510] = 0x55; b[511] = 0xAA;
    return b;
}

std::vector<u8> NtfsVolume::attrdef() const {
    // ntfs_volume_probe metafiles: name, type, flags, minimum, maximum.
    struct Def { const char* name; u32 type; u32 flags; i64 min; i64 max; };
    static const Def kDefs[] = {
        {"$STANDARD_INFORMATION", 0x10, 0x40, 48, 72}, {"$ATTRIBUTE_LIST", 0x20, 0x80, 0, -1},
        {"$FILE_NAME", 0x30, 0x42, 68, 578}, {"$OBJECT_ID", 0x40, 0x40, 0, 256},
        {"$SECURITY_DESCRIPTOR", 0x50, 0x80, 0, -1}, {"$VOLUME_NAME", 0x60, 0x40, 2, 256},
        {"$VOLUME_INFORMATION", 0x70, 0x40, 12, 12}, {"$DATA", 0x80, 0x00, 0, -1},
        {"$INDEX_ROOT", 0x90, 0x40, 0, -1}, {"$INDEX_ALLOCATION", 0xA0, 0x80, 0, -1},
        {"$BITMAP", 0xB0, 0x80, 0, -1}, {"$REPARSE_POINT", 0xC0, 0x80, 0, 16384},
        {"$EA_INFORMATION", 0xD0, 0x40, 8, 8}, {"$EA", 0xE0, 0x00, 0, 65536},
        {"$LOGGED_UTILITY_STREAM", 0x100, 0x80, 0, 65536}};
    std::vector<u8> out(2560, 0);
    usize o = 0;
    for (const Def& d : kDefs) {
        for (usize i = 0; d.name[i]; ++i) put16(out, o + 2 * i, static_cast<u16>(d.name[i]));
        put32(out, o + 128, d.type);
        put32(out, o + 140, d.flags);
        put64(out, o + 144, static_cast<u64>(d.min));
        put64(out, o + 152, static_cast<u64>(d.max));
        o += 160;
    }
    return out;
}

std::vector<u8> NtfsVolume::sds() const {
    // One descriptor: the capsule's default for files without a stored one
    // (GetFileSecurity's make_default_null_dacl_sd), id 0x100.
    const std::vector<u8> sd = make_default_null_dacl_sd(true, true, true);
    u32 hash = 0;
    for (usize i = 0; i + 4 <= sd.size(); i += 4) {
        u32 w = 0;
        std::memcpy(&w, sd.data() + i, 4);
        hash = w + ((hash << 3) | (hash >> 29));
    }
    const u32 len = static_cast<u32>(20 + sd.size());
    std::vector<u8> entry(align8(len) + ((align8(len) % 16) ? 8 : 0), 0);
    put32(entry, 0, hash);
    put32(entry, 4, kDefaultSecurityId);
    put64(entry, 8, 0);
    put32(entry, 16, len);
    std::memcpy(entry.data() + 20, sd.data(), sd.size());
    std::vector<u8> out(kSdsBlock + entry.size(), 0);
    std::memcpy(out.data(), entry.data(), entry.size());
    // The mirror copy of each 256 KiB block (layout probe: mirror at 256K).
    std::memcpy(out.data() + kSdsBlock, entry.data(), entry.size());
    put64(out, kSdsBlock + 8, kSdsBlock);
    out.resize(kSdsBlock + len);
    return out;
}

std::vector<u8> NtfsVolume::mft_bitmap_locked() {
    std::vector<u8> bm(align8(ceil_div(mft_records(), 8)), 0);
    auto set = [&](u64 r) { bm[r / 8] |= static_cast<u8>(1u << (r % 8)); };
    for (u64 r = 0; r < 16; ++r) set(r);
    for (u64 r : {store::kQuotaRecord, store::kObjIdRecord, store::kReparseRecord}) set(r);
    if (m_store->journal().active) set(store::kUsnJrnlRecord);
    for (auto& [rec, n] : m_nodes) if (rec / 8 < bm.size()) set(rec);
    return bm;
}

std::vector<u8> NtfsVolume::bitmap(u64 start, u64 count) {
    sync();
    std::lock_guard<std::mutex> g(m_mutex);
    return bitmap_locked(start, count);
}

std::vector<u8> NtfsVolume::bitmap_locked(u64 start, u64 count) {
    std::vector<u8> out(ceil_div(count, 8), 0);
    auto set_range = [&](u64 lcn, u64 len) {
        const u64 lo = std::max(lcn, start), hi = std::min(lcn + len, start + count);
        for (u64 c = lo; c < hi; ++c) out[(c - start) / 8] |= static_cast<u8>(1u << ((c - start) % 8));
    };
    const store::Layout& L = m_layout;
    set_range(0, L.data_start);
    set_range(L.mft_lcn, mft_records() * kRecordBytes / kClusterBytes);
    const store::JournalInfo j = m_store->journal();
    if (j.ring_clusters) set_range(j.ring_lcn, j.ring_clusters);
    u64 owned = 0;
    std::vector<std::pair<u64, u64>> runs = m_store->owned_runs();
    for (auto& [lcn, len] : runs) { set_range(lcn, len); owned += len; }
    // Clusters the host has given to data outside this volume: the space
    // GetDiskFreeSpace does not report as free, taken from the top down.
    const u64 used = L.data_start + mft_records() * kRecordBytes / kClusterBytes + j.ring_clusters + owned;
    const u64 free = free_clusters();
    u64 filler = L.total_clusters > used + free ? L.total_clusters - used - free : 0;
    std::vector<std::pair<u64, u64>> taken(runs);
    taken.emplace_back(0, L.data_start);
    taken.emplace_back(L.mft_lcn, L.mft_zone_end - L.mft_lcn);
    if (j.ring_clusters) taken.emplace_back(j.ring_lcn, j.ring_clusters);
    std::sort(taken.begin(), taken.end());
    u64 top = L.total_clusters;
    for (auto it = taken.rbegin(); it != taken.rend() && filler; ++it) {
        const u64 end = it->first + it->second;
        if (end < top) {
            const u64 gap = std::min(filler, top - end);
            set_range(top - gap, gap);
            filler -= gap;
        }
        top = std::min(top, it->first);
    }
    return out;
}

std::optional<std::pair<u64, u64>> NtfsVolume::retrieval(u64 frn) {
    sync();
    std::lock_guard<std::mutex> g(m_mutex);
    const u64 rec = frn & kRecordMask;
    auto it = m_nodes.find(rec);
    if (it == m_nodes.end() || it->second.clusters == 0) {
        // System files with fixed runs.
        const store::Layout& L = m_layout;
        switch (rec) {
        case 0: return std::make_pair(L.mft_lcn, mft_records() * kRecordBytes / kClusterBytes);
        case 1: return std::make_pair(L.mftmirr_lcn, u64{1});
        case 2: return std::make_pair(L.logfile_lcn, L.logfile_clusters);
        case 4: return std::make_pair(L.attrdef_lcn, u64{1});
        case 6: return std::make_pair(L.bitmap_lcn, L.bitmap_clusters);
        case 7: return std::make_pair(u64{0}, u64{2});
        case 10: return std::make_pair(L.upcase_lcn, u64{32});
        default: return std::nullopt;
        }
    }
    return std::make_pair(it->second.lcn, it->second.clusters);
}

void NtfsVolume::read_cluster_locked(u64 lcn, u8* out) {
    std::memset(out, 0, kClusterBytes);
    const store::Layout& L = m_layout;
    auto copy_from = [&](const std::vector<u8>& src, u64 off) {
        if (off < src.size()) std::memcpy(out, src.data() + off, std::min<u64>(kClusterBytes, src.size() - off));
    };
    if (lcn < 2) {
        if (lcn == 0) { const auto b = boot_sector(); std::memcpy(out, b.data(), 512); }
        return;
    }
    if (lcn == L.mftmirr_lcn) {
        for (u64 r = 0; r < 4; ++r) {
            std::vector<u8> rec = build_record_locked(r);
            if (rec.empty()) continue;
            protect(rec, kRecordBytes);
            std::memcpy(out + r * kRecordBytes, rec.data(), kRecordBytes);
        }
        return;
    }
    if (lcn >= L.upcase_lcn && lcn < L.upcase_lcn + 32) { copy_from(m_upcase, (lcn - L.upcase_lcn) * kClusterBytes); return; }
    if (lcn == L.attrdef_lcn) { copy_from(attrdef(), 0); return; }
    if (lcn >= L.bitmap_lcn && lcn < L.bitmap_lcn + L.bitmap_clusters) {
        const u64 first = (lcn - L.bitmap_lcn) * kClusterBytes * 8;
        if (first < L.total_clusters) {
            const auto bits = bitmap_locked(first, std::min<u64>(kClusterBytes * 8, L.total_clusters - first));
            std::memcpy(out, bits.data(), bits.size());
        }
        return;
    }
    if (lcn >= L.secure_lcn && lcn < L.secure_lcn + L.secure_clusters) { copy_from(m_sds, (lcn - L.secure_lcn) * kClusterBytes); return; }
    if (lcn >= L.mftbitmap_lcn && lcn < L.mftbitmap_lcn + L.mftbitmap_clusters) {
        copy_from(mft_bitmap_locked(), (lcn - L.mftbitmap_lcn) * kClusterBytes);
        return;
    }
    if (lcn >= L.mft_lcn && lcn < L.mft_zone_end) {
        const u64 first = (lcn - L.mft_lcn) * (kClusterBytes / kRecordBytes);
        for (u64 i = 0; i < kClusterBytes / kRecordBytes; ++i) {
            const u64 r = first + i;
            if (r >= mft_records()) break;
            std::vector<u8> rec = build_record_locked(r);
            if (rec.empty()) {
                // An unused record.
                auto st = m_store->record(r);
                rec = encode_record(r, st ? st->seq : 0, 0, 0, {});
            }
            protect(rec, kRecordBytes);
            std::memcpy(out + i * kRecordBytes, rec.data(), kRecordBytes);
        }
        return;
    }
    const store::JournalInfo j = m_store->journal();
    if (j.ring_clusters && lcn >= j.ring_lcn && lcn < j.ring_lcn + j.ring_clusters) {
        const u64 slot = lcn - j.ring_lcn;
        const u64 first_vcn = static_cast<u64>(j.first) / kClusterBytes;
        const u64 next_vcn = ceil_div(static_cast<u64>(j.next), kClusterBytes);
        u64 v = first_vcn + ((slot + j.ring_clusters - first_vcn % j.ring_clusters) % j.ring_clusters);
        if (v < next_vcn) m_store->read_journal(static_cast<i64>(v * kClusterBytes), std::span<u8>(out, kClusterBytes));
        return;
    }
    // Logfile and unowned clusters stay zero; owned runs hold file data or
    // index blocks.
    auto it = m_runs.upper_bound(lcn);
    if (it == m_runs.begin()) return;
    --it;
    if (lcn >= it->first + it->second.first) return;
    const u64 vcn = lcn - it->first;
    auto node = m_nodes.find(it->second.second);
    if (node == m_nodes.end()) return;
    if (node->second.directory) {
        const IndexTree& t = index_tree_locked(node->first);
        if (vcn < t.blocks.size()) {
            std::vector<u8> blk = t.blocks[vcn];
            protect(blk, kIndexBlock);
            std::memcpy(out, blk.data(), kClusterBytes);
        }
        return;
    }
    const std::string path = host_path_locked(node->first);
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)::pread(fd, out, kClusterBytes, static_cast<off_t>(vcn * kClusterBytes));
        ::close(fd);
    }
}

void NtfsVolume::read(u64 offset, std::span<u8> out) {
    sync();
    std::lock_guard<std::mutex> g(m_mutex);
    std::vector<u8> cluster(kClusterBytes);
    u64 pos = offset;
    usize done = 0;
    while (done < out.size()) {
        const u64 lcn = pos / kClusterBytes;
        const u64 within = pos % kClusterBytes;
        const usize n = static_cast<usize>(std::min<u64>(kClusterBytes - within, out.size() - done));
        if (lcn < m_layout.total_clusters) {
            read_cluster_locked(lcn, cluster.data());
        } else {
            std::memset(cluster.data(), 0, kClusterBytes);
            // The backup boot sector: the partition's last sector.
            if (pos / 512 == number_sectors() || (within <= 3584 && lcn == m_layout.total_clusters)) {
                const auto b = boot_sector();
                const u64 sector_off = number_sectors() * 512 - lcn * kClusterBytes;
                if (sector_off + 512 <= kClusterBytes) std::memcpy(cluster.data() + sector_off, b.data(), 512);
            }
        }
        std::memcpy(out.data() + done, cluster.data() + within, n);
        done += n;
        pos += n;
    }
}

std::optional<EnumRecord> NtfsVolume::next_enum(u64 start, i64 low, i64 high) {
    sync();
    std::lock_guard<std::mutex> g(m_mutex);
    // Records below 16, the root and the view-index files are not
    // enumerated (usn probe: the first record returned is 27 and above).
    std::vector<u64> recs;
    recs.reserve(m_nodes.size() + 1);
    for (auto& [rec, n] : m_nodes) if (rec >= std::max<u64>(start, 16) && !n.names.empty()) recs.push_back(rec);
    const store::JournalInfo j = m_store->journal();
    if (j.active && start <= store::kUsnJrnlRecord) recs.push_back(store::kUsnJrnlRecord);
    std::sort(recs.begin(), recs.end());
    for (u64 rec : recs) {
        const i64 usn = m_store->last_usn(rec);
        if (usn < low || usn > high) continue;
        EnumRecord e;
        e.usn = usn;
        if (rec == store::kUsnJrnlRecord && !m_nodes.count(rec)) {
            e.frn = make_frn(rec, 1);
            e.parent_frn = make_frn(store::kExtendRecord, 11);
            e.attributes = 0x26;
            e.name = w16("$UsnJrnl");
            return e;
        }
        const Node& n = m_nodes[rec];
        const Name* nm = &n.names.front();
        for (const Name& x : n.names) if (x.ns != 2) { nm = &x; break; }
        auto p = m_nodes.find(nm->parent);
        e.frn = make_frn(rec, n.seq);
        e.parent_frn = make_frn(nm->parent, p != m_nodes.end() ? p->second.seq : 0);
        e.attributes = static_cast<u32>(n.info.attributes);
        e.name = nm->name;
        return e;
    }
    return std::nullopt;
}

std::optional<EnumRecord> NtfsVolume::file_usn(u64 frn) {
    sync();
    std::lock_guard<std::mutex> g(m_mutex);
    const u64 rec = frn & kRecordMask;
    auto it = m_nodes.find(rec);
    if (it == m_nodes.end()) return std::nullopt;
    EnumRecord e;
    e.frn = make_frn(rec, it->second.seq);
    e.usn = m_store->last_usn(rec);
    e.attributes = static_cast<u32>(it->second.info.attributes);
    if (rec == store::kRootRecord) {
        e.parent_frn = make_frn(5, 5);
        e.name = w16(".");
        return e;
    }
    const Name* nm = &it->second.names.front();
    for (const Name& x : it->second.names) if (x.ns != 2) { nm = &x; break; }
    auto p = m_nodes.find(nm->parent);
    e.parent_frn = make_frn(nm->parent, p != m_nodes.end() ? p->second.seq : 0);
    e.name = nm->name;
    return e;
}

}  // namespace vitreo::winapi::ntfs_view
