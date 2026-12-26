#pragma once

/// @file ntfs_volume.hpp
/// @brief A read-only NTFS volume image generated from a capsule's host
///        directory: what a program that opens \\.\C: and reads sectors,
///        or issues the NTFS FSCTLs, sees.
///
/// Contract sources: the SDK winioctl.h structures, and the on-disk layout
/// measured on real NTFS volumes by tools/oracle_probe/ntfs_volume_probe
/// (tests/oracle_data/ntfs_volume_probe_*.expected): boot sector fields, the
/// FILE record header and update sequence array, attribute headers and
/// runlists, $I30 index nodes, the system files 0-15, $AttrDef, $UpCase
/// (== RtlUpcaseUnicodeChar), $Secure:$SDS framing, and the FSCTL size and
/// error rules. Nothing is copied from a Windows volume; every byte is
/// generated from the host files and the capsule NtfsStore.
///
/// Identity comes from the store: a file's MFT record is its FRN's record
/// number, so FSCTL_GET_NTFS_FILE_RECORD, GetFileInformationByHandle and USN
/// records agree. The model (one node per in-use record) is built by a scan
/// of the host tree the first time a process needs the volume, then kept
/// current by replaying the USN journal, which every process appends to.

#include <vitreo/common.hpp>

#include "capsule/vfs/filesystem.hpp"
#include "capsule/vfs/ntfs_store.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace vitreo::capsule { class HostFileSystem; }

namespace vitreo::winapi::ntfs_view {

struct EnumRecord {
    u64 frn = 0;
    u64 parent_frn = 0;
    i64 usn = 0;
    u32 attributes = 0;
    u32 security_id = 0;
    std::u16string name;
};

class NtfsVolume {
public:
    /// The shared image for @p fs (created on first use in this process).
    static std::shared_ptr<NtfsVolume> for_filesystem(capsule::HostFileSystem* fs);

    explicit NtfsVolume(capsule::HostFileSystem* fs,
                        std::shared_ptr<capsule::ntfs::NtfsStore> store);
    ~NtfsVolume();

    [[nodiscard]] capsule::ntfs::NtfsStore& store() { return *m_store; }

    /// Bring the model up to date (scan once, then journal replay).
    void sync();

    // ---- geometry ----
    [[nodiscard]] u64 total_clusters() const { return m_layout.total_clusters; }
    /// NTFS NumberSectors: the volume, one sector short of the partition
    /// (the last sector holds the backup boot sector).
    [[nodiscard]] u64 number_sectors() const { return m_layout.total_clusters * 8 + 7; }
    /// Partition length in bytes.
    [[nodiscard]] u64 partition_length() const { return (number_sectors() + 1) * 512; }
    [[nodiscard]] u64 free_clusters();
    [[nodiscard]] const capsule::ntfs::Layout& layout() const { return m_layout; }

    /// Raw read of [offset, offset + out.size()) of the partition.
    void read(u64 offset, std::span<u8> out);

    // ---- FSCTL backing ----
    /// The logical (fixed-up) FILE record for @p record, or the nearest lower
    /// in-use record (FSCTL_GET_NTFS_FILE_RECORD); nullopt past the MFT.
    std::optional<std::vector<u8>> file_record(u64 record, u64& returned_record);
    /// Volume bitmap bits [start, start + count) packed LSB-first.
    std::vector<u8> bitmap(u64 start, u64 count);
    /// The run backing @p frn's data or index allocation: (lcn, clusters);
    /// nullopt when it has none (resident / empty / unknown).
    std::optional<std::pair<u64, u64>> retrieval(u64 frn);
    /// FSCTL_ENUM_USN_DATA: the next enumerable record at or after
    /// @p start_record whose USN is in [low, high].
    std::optional<EnumRecord> next_enum(u64 start_record, i64 low, i64 high);
    /// FSCTL_READ_FILE_USN_DATA for @p frn.
    std::optional<EnumRecord> file_usn(u64 frn);

    /// Start journaling host changes (FSEvents) when no other process of
    /// the capsule does.
    void start_watcher(const std::shared_ptr<NtfsVolume>& self);
    void on_host_changes(const std::vector<std::string>& host_paths, bool rescan);

    /// MFT records the generated $MFT holds.
    [[nodiscard]] u64 mft_records();

private:
    struct Name {
        u64 parent = 0;          // parent record
        std::u16string name;
        u8 ns = 0;               // FILE_NAME namespace
    };
    struct Node {
        u64 record = 0;
        u16 seq = 0;
        bool directory = false;
        capsule::FileInfo info;
        std::vector<Name> names;
        std::vector<u64> children;  // directories
        bool resident = true;       // $DATA resident
        u64 clusters = 0;           // data or index allocation run
        u64 lcn = 0;
    };
    struct IndexTree;

    void scan_locked();
    void diff_one_locked(u64 rec, u16 seq, const capsule::FileInfo& info, bool directory,
                         u64 parent, const std::u16string& name, bool report_new);
    void reconcile_path_locked(const std::string& host_path);
    std::optional<u64> find_record_locked(const std::string& host_path);
    void replay_locked(i64 from, i64 to);
    void refresh_node_locked(u64 record, const std::string& host_path, u64 parent, const std::u16string& name);
    void remove_name_locked(u64 record, u64 parent, const std::u16string& name);
    void add_child_locked(u64 parent, u64 child);
    void drop_child_locked(u64 parent, u64 child);
    std::string host_path_locked(u64 record);
    void plan_locked(Node& n);
    void rebuild_runs_locked();
    std::vector<u8> build_record_locked(u64 record);
    std::vector<u8> build_system_record_locked(u64 record);
    std::vector<u8> index_entries_locked(u64 dir_record, std::vector<std::vector<u8>>& out_entries);
    const IndexTree& index_tree_locked(u64 dir_record);
    void read_cluster_locked(u64 lcn, u8* out);
    void protect(std::vector<u8>& rec, u32 block) const;
    std::vector<u8> boot_sector() const;
    std::vector<u8> attrdef() const;
    std::vector<u8> sds() const;
    std::vector<u8> mft_bitmap_locked();
    std::vector<u8> bitmap_locked(u64 start, u64 count);

    // Watch callbacks hold the volume alive while the VFS may unmount.
    std::unique_ptr<capsule::HostFileSystem> m_fs;
    std::shared_ptr<capsule::ntfs::NtfsStore> m_store;
    capsule::ntfs::Layout m_layout;
    std::mutex m_mutex;
    bool m_scanned = false;
    i64 m_synced_usn = 0;
    u64 m_generation = 0;
    std::unordered_map<u64, Node> m_nodes;
    std::map<u64, std::pair<u64, u64>> m_runs;   // lcn -> (clusters, record)
    std::unordered_map<u64, std::shared_ptr<IndexTree>> m_trees;
    std::string m_meta_dir;
    std::string m_meta_marker;
    std::string m_real_root;
    void* m_stream = nullptr;
    void* m_queue = nullptr;
    int m_watch_lock_fd = -1;
    std::vector<u8> m_upcase;
    std::vector<u8> m_sds;
};

}  // namespace vitreo::winapi::ntfs_view
