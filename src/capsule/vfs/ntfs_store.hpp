#pragma once

/// @file ntfs_store.hpp
/// @brief The persistent, capsule-wide state behind a host directory that
///        Vitreo presents as an NTFS volume: file reference numbers, cluster
///        runs, the last journaled state of every file, and the live USN
///        change journal.
///
/// One source of truth for file identity. NTFS names a file by its file
/// reference number (FRN): MFT record number in the low 48 bits, the
/// record's sequence number in the high 16 (Learn: "File Identification",
/// FILE_INTERNAL_INFORMATION; measured in ntfs_volume_probe_layout*.expected:
/// the root is 0x0005000000000005, user records start with sequence 1).
/// Every API that returns a file ID (GetFileInformationByHandle nFileIndex,
/// FileInternalInformation, FileIdInfo, the FileId directory classes,
/// FSCTL_GET_NTFS_FILE_RECORD, USN records) reads it from this table, and the
/// generated MFT places each file at that record.
///
/// Guest processes are separate host processes, so the table is a file
/// mapped MAP_SHARED by each of them and mutated under flock(LOCK_EX):
///
///   <meta>/records.bin  header | free cluster extents | 96-byte entries
///   <meta>/names.bin    UTF-16LE names the entries point into
///   <meta>/usn.jrnl     journal header page, then $J: byte 4096 + USN
///
/// The journal file is the $UsnJrnl:$J stream itself: a record's USN is its
/// offset in the stream, records are 8-byte aligned and never cross a
/// USN_PAGE_SIZE (4096) boundary (winioctl.h), and purged ranges are
/// punched out so the stream stays sparse below FirstUsn as on NTFS.
///
/// Reason accumulation follows the measured NTFS rule
/// (ntfs_volume_probe_usn*.expected): a record is written the first time a
/// reason bit joins a file's accumulated set, carrying the whole set; the
/// last close writes the set | USN_REASON_CLOSE and clears it. FILE_DELETE and
/// HARD_LINK_CHANGE appear only in the close record; RENAME_OLD_NAME is
/// written alone and never accumulates.

#include <vitreo/common.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace vitreo::capsule::ntfs {

// winioctl.h USN_REASON_*.
namespace usn_reason {
inline constexpr u32 DataOverwrite = 0x00000001;
inline constexpr u32 DataExtend = 0x00000002;
inline constexpr u32 DataTruncation = 0x00000004;
inline constexpr u32 FileCreate = 0x00000100;
inline constexpr u32 FileDelete = 0x00000200;
inline constexpr u32 SecurityChange = 0x00000800;
inline constexpr u32 RenameOldName = 0x00001000;
inline constexpr u32 RenameNewName = 0x00002000;
inline constexpr u32 BasicInfoChange = 0x00008000;
inline constexpr u32 HardLinkChange = 0x00010000;
inline constexpr u32 ReparsePointChange = 0x00100000;
inline constexpr u32 Close = 0x80000000;
}  // namespace usn_reason

inline constexpr u64 kRecordMask = 0x0000FFFFFFFFFFFFull;
inline constexpr u64 kRootRecord = 5;
inline constexpr u64 kExtendRecord = 11;
/// $Extend children at fixed records ($Quota, $ObjId, $Reparse, $UsnJrnl).
inline constexpr u64 kQuotaRecord = 24;
inline constexpr u64 kObjIdRecord = 25;
inline constexpr u64 kReparseRecord = 26;
inline constexpr u64 kUsnJrnlRecord = 27;
/// First record handed to host files.
inline constexpr u64 kFirstUserRecord = 32;
inline constexpr u32 kClusterBytes = 4096;
inline constexpr u32 kRecordBytes = 1024;
inline constexpr i64 kMaxUsn = 0x00000FFFFFFF0000ll;  // measured MaxUsn

[[nodiscard]] constexpr u64 make_frn(u64 record, u16 seq) noexcept {
    return (record & kRecordMask) | (static_cast<u64>(seq) << 48);
}

/// Fixed cluster layout of the generated volume, derived once from the
/// volume size when the store is created and then persisted.
struct Layout {
    u64 total_clusters = 0;
    u64 boot_lcn = 0;        // 2 clusters ($Boot is 8192 bytes)
    u64 mftmirr_lcn = 2;     // 1 cluster (4 records)
    u64 upcase_lcn = 3;      // 32 clusters
    u64 attrdef_lcn = 35;    // 1 cluster
    u64 bitmap_lcn = 0;      // $Bitmap
    u64 bitmap_clusters = 0;
    u64 logfile_lcn = 0;     // $LogFile
    u64 logfile_clusters = 0;
    u64 secure_lcn = 0;      // $Secure:$SDS
    u64 secure_clusters = 0;
    u64 mftbitmap_lcn = 0;   // $MFT:$BITMAP
    u64 mftbitmap_clusters = 0;
    u64 mft_lcn = 0;         // $MFT, inside the MFT zone
    u64 mft_zone_end = 0;    // [mft_lcn, mft_zone_end) is reserved for $MFT
    u64 data_start = 0;      // first cluster the allocator may hand out
};

struct RecordState {
    u64 record = 0;
    u16 seq = 0;
    bool in_use = false;
    bool directory = false;
    bool state_valid = false;   // parent/name/ctime/size were recorded
    u64 ino = 0;
    u64 parent = 0;             // parent record
    std::u16string name;        // last journaled (Win32) name
    i64 ctime_ns = 0;
    u64 size = 0;
    i64 last_usn = 0;
    u32 pending = 0;
    u64 lcn = 0;                // single run: data ($DATA) or $I30 allocation
    u64 clusters = 0;
};

struct JournalInfo {
    bool active = false;
    u64 id = 0;
    i64 first = 0;
    i64 next = 0;
    i64 lowest = 0;
    u64 max_size = 0;
    u64 delta = 0;
    u64 ring_lcn = 0;           // clusters backing the live part of $J
    u64 ring_clusters = 0;
};

/// What a change is about, as the hooks know it.
struct ChangeTarget {
    u64 frn = 0;
    u64 parent_frn = 0;
    std::u16string name;
    u32 attributes = 0;
};

class NtfsStore {
public:
    /// Open (creating when needed) the store in @p meta_dir for the volume
    /// rooted at @p host_root, whose host device is @p root_dev. Returns
    /// nullptr when the files cannot be created or mapped.
    static std::shared_ptr<NtfsStore> open(const std::string& meta_dir,
                                           const std::string& host_root);
    ~NtfsStore();

    NtfsStore(const NtfsStore&) = delete;
    NtfsStore& operator=(const NtfsStore&) = delete;

    [[nodiscard]] const std::string& host_root() const noexcept { return m_root; }
    [[nodiscard]] const std::string& meta_dir() const noexcept { return m_dir; }
    [[nodiscard]] u64 root_dev() const noexcept { return m_root_dev; }
    [[nodiscard]] u64 root_ino() const noexcept { return m_root_ino; }
    /// 64-bit NTFS volume serial; its low 32 bits are the host st_dev the
    /// rest of Vitreo reports as dwVolumeSerialNumber.
    [[nodiscard]] u64 serial64() const noexcept;
    [[nodiscard]] Layout layout() const noexcept;
    /// FILETIME the volume was created (FileFsVolumeInformation).
    [[nodiscard]] u64 created_time() const noexcept;
    /// Records the generated $MFT holds: the high water rounded up to 64.
    [[nodiscard]] u64 mft_records();
    /// Clusters in use: the fixed system area, $MFT, the journal ring and
    /// every record's run.
    [[nodiscard]] u64 used_clusters();

    /// FRN of the host file (dev, ino). Files on another host device keep
    /// their inode as their ID (another volume). Allocates a record for a
    /// file seen for the first time; nullopt only when the table is full.
    [[nodiscard]] std::optional<u64> frn_for(u64 dev, u64 ino, bool directory);
    /// Lookup only.
    [[nodiscard]] std::optional<u64> lookup_frn(u64 dev, u64 ino);

    [[nodiscard]] std::optional<RecordState> record(u64 record_no);
    /// One past the highest record ever used.
    [[nodiscard]] u64 record_high_water();

    /// Record the state a file was last journaled in (used by the volume
    /// scan to diff against the host).
    void set_state(u64 record, u64 parent, std::u16string_view name,
                   i64 ctime_ns, u64 size, bool directory);
    /// Mark a record unused (its file is gone); the next reuse bumps seq.
    void free_record(u64 record);

    /// Give @p record a contiguous run of at least @p clusters clusters
    /// (0 releases the run). Returns false when the volume is full.
    bool ensure_clusters(u64 record, u64 clusters);
    /// Every run currently owned by a record, sorted by LCN.
    [[nodiscard]] std::vector<std::pair<u64, u64>> owned_runs();
    [[nodiscard]] u64 owned_clusters();

    // ---- USN journal ----
    [[nodiscard]] JournalInfo journal();
    /// FSCTL_CREATE_USN_JOURNAL: 0 or a Win32 error.
    u32 create_journal(u64 max_size, u64 delta);
    /// FSCTL_DELETE_USN_JOURNAL: 0 or a Win32 error.
    u32 delete_journal(u64 id, u32 flags);
    /// Copy $J bytes [usn, usn + out.size()); bytes outside [first, next)
    /// read as zero. Returns the journal's next USN at the time of the copy.
    i64 read_journal(i64 usn, std::span<u8> out);
    /// Block until the journal's next USN exceeds @p next or @p timeout_ms
    /// elapses (negative: forever). True when it grew.
    bool wait_for_growth(i64 next, i64 timeout_ms);
    /// Wake waiters in this process (journal deleted, shutdown).
    void wake_waiters();

    // ---- change recording (guest hooks and host diff) ----
    /// Accumulate @p reason for @p target; writes a record when the set
    /// grows. With @p close_now (an operation that opens and closes its own
    /// handle), also writes the close record unless this process holds the
    /// file open.
    void note(const ChangeTarget& target, u32 reason, bool close_now);
    /// RENAME_OLD_NAME: written alone with the old name and parent.
    void note_rename_old(const ChangeTarget& old_target);
    /// A record closing immediately with exactly @p reason | CLOSE folded
    /// into the accumulated set (FILE_DELETE, HARD_LINK_CHANGE).
    void note_close_reason(const ChangeTarget& target, u32 reason);
    /// Handle bookkeeping for the close record.
    void opened(u64 frn);
    void closed(const ChangeTarget& target);
    /// After a guest operation: remember the host state so the host-change
    /// diff does not report it again.
    void remember_state(u64 frn, u64 parent_frn, std::u16string_view name,
                        i64 ctime_ns, u64 size, bool directory);

    /// The last USN written for a record (0 when none).
    [[nodiscard]] i64 last_usn(u64 record);

private:
    NtfsStore() = default;
    bool init(const std::string& meta_dir, const std::string& host_root);

    struct Lock;  // in-process mutex + flock(LOCK_EX)
    struct Header;
    struct Entry;
    struct JournalHeader;

    Header* header() const noexcept;
    Entry* entry(u64 record) const noexcept;
    bool ensure_mapped(u64 records);
    void index_new_entries();
    u64 allocate_record_locked(u64 ino, bool directory);
    std::u16string read_name_locked(const Entry& e);
    void write_name_locked(Entry& e, std::u16string_view name);
    bool alloc_extent_locked(u64 clusters, u64& lcn);
    void free_extent_locked(u64 lcn, u64 clusters);
    i64 append_locked(const ChangeTarget& t, u32 reason);
    void read_journal_header(JournalHeader& h);
    void write_journal_header(const JournalHeader& h);
    void purge_locked(JournalHeader& h);
    bool ensure_ring_locked(JournalHeader& h);
    std::optional<u64> record_of_frn(u64 frn);

    std::string m_dir;
    std::string m_root;
    u64 m_root_dev = 0;
    u64 m_root_ino = 0;
    int m_table_fd = -1;
    int m_names_fd = -1;
    int m_journal_fd = -1;
    struct MapView { u8* base; usize size; };
    MapView m_empty_view{nullptr, 0};
    std::atomic<MapView*> m_view{&m_empty_view};
    std::vector<MapView*> m_views;
    std::mutex m_map_mutex;                  // serializes remaps
    std::mutex m_lock_mutex;                 // in-process half of Lock
    std::mutex m_index_mutex;
    std::unordered_map<u64, u64> m_ino_to_record;
    u64 m_indexed_upto = 0;
    u64 m_indexed_reuse_gen = 0;
    std::thread m_first_index;
    std::unordered_map<u64, u32> m_open_counts;  // record -> opens here
    std::mutex m_wait_mutex;
    std::atomic<u64> m_wake_generation{0};
};

/// UTF-16 of a host (UTF-8) name; invalid sequences become U+FFFD.
[[nodiscard]] std::u16string utf16_name(std::string_view utf8);

/// The store for the volume rooted at @p host_root, when Vitreo presents
/// that root as an NTFS volume (set by HostFileSystem::enable_ntfs_view).
[[nodiscard]] std::shared_ptr<NtfsStore> store_for_root(const std::string& host_root);
void register_store(const std::shared_ptr<NtfsStore>& store);

}  // namespace vitreo::capsule::ntfs
