// The generated NTFS view of a capsule volume, checked against what real
// NTFS volumes showed on winoracle (tools/oracle_probe/ntfs_volume_probe):
//   tests/oracle_data/ntfs_volume_probe_layout64.expected   boot sector, records, indexes
//   tests/oracle_data/ntfs_volume_probe_usn64.expected      USN reason sequences
//   tests/oracle_data/ntfs_volume_probe_usn2_64.expected    version rules
//   tests/oracle_data/ntfs_volume_probe_access_system64.expected  open rules on C:
// Values are parsed from those files, never restated here.

#include <gtest/gtest.h>

#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/ntfs_store.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/common/elevation.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/io/ntfs_volume.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

using namespace vitreo;
using namespace vitreo::winapi;
using vitreo::capsule::HostFileSystem;
namespace store = vitreo::capsule::ntfs;

std::vector<std::string> oracle(const char* name) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + name);
    std::vector<std::string> out;
    for (std::string l; std::getline(in, l);) out.push_back(l);
    return out;
}

/// "key=value" from the first line starting with @p prefix.
std::string field(const std::vector<std::string>& lines, const std::string& prefix, const std::string& key) {
    for (const auto& l : lines) {
        if (l.rfind(prefix, 0) != 0) continue;
        std::smatch m;
        if (std::regex_search(l, m, std::regex("(^| )" + key + "=([^ ]*)"))) return m[2];
    }
    ADD_FAILURE() << "no " << key << " in line " << prefix;
    return {};
}

u64 num(const std::string& s) { return std::stoull(s, nullptr, s.rfind("0x", 0) == 0 ? 16 : 10); }
u64 hex(const std::string& s) { return std::stoull(s, nullptr, 16); }
u16 rd16(const std::vector<u8>& b, usize o) { u16 v; std::memcpy(&v, b.data() + o, 2); return v; }
u32 rd32(const std::vector<u8>& b, usize o) { u32 v; std::memcpy(&v, b.data() + o, 4); return v; }
u64 rd64(const std::vector<u8>& b, usize o) { u64 v; std::memcpy(&v, b.data() + o, 8); return v; }

void write(const std::string& p, const std::string& data) {
    std::ofstream o(p, std::ios::binary);
    o << data;
}

/// The probe's populate set, made on the host.
struct Volume {
    std::string dir, root, meta;
    std::unique_ptr<HostFileSystem> fs;
    std::shared_ptr<ntfs_view::NtfsVolume> vol;
    Volume() {
        char tmpl[] = "/tmp/vitreo_ntfs_view_XXXXXX";
        dir = ::mkdtemp(tmpl);
        root = dir + "/c";
        meta = dir + "/meta";
        std::filesystem::create_directories(root + "/dir1/sub");
        write(root + "/small.txt", std::string(100, 'a'));
        std::string big(1 << 20, '\0');
        for (usize i = 0; i < big.size(); ++i) big[i] = static_cast<char>(i * 7 + (i >> 8));
        write(root + "/medium.bin", big.substr(0, 5000));
        write(root + "/large.bin", big);
        write(root + "/empty.txt", "");
        write(root + "/LongFileName_Example.txt", "long");
        for (int i = 0; i < 300; ++i) {
            char n[32];
            std::snprintf(n, sizeof n, "dir1/f%03d.txt", i);
            write(root + "/" + n, n);
        }
        (void)::link((root + "/small.txt").c_str(), (root + "/link.txt").c_str());
        fs = std::make_unique<HostFileSystem>(root);
        EXPECT_TRUE(fs->enable_ntfs_view(meta));
        vol = ntfs_view::NtfsVolume::for_filesystem(fs.get());
        vol->sync();
    }
    ~Volume() {
        vol.reset();
        fs.reset();
        std::filesystem::remove_all(dir);
    }
    u64 frn(const std::string& rel) { return fs->stat(rel).value().file_id; }
    std::vector<u8> record(u64 rec) {
        u64 got = 0;
        auto r = vol->file_record(rec, got);
        EXPECT_TRUE(r.has_value());
        EXPECT_EQ(got, rec);
        return r ? *r : std::vector<u8>{};
    }
};

/// Attributes of a logical FILE record: (type, offset).
std::vector<std::pair<u32, usize>> attrs(const std::vector<u8>& r) {
    std::vector<std::pair<u32, usize>> out;
    usize off = rd16(r, 20);
    while (off + 8 <= r.size() && rd32(r, off) != 0xFFFFFFFF) {
        out.emplace_back(rd32(r, off), off);
        if (rd32(r, off + 4) == 0) break;
        off += rd32(r, off + 4);
    }
    return out;
}

std::u16string fn_name(const std::vector<u8>& r, usize a) {
    const usize v = a + rd16(r, a + 20);
    std::u16string s(r[v + 64], u'\0');
    std::memcpy(s.data(), r.data() + v + 66, s.size() * 2);
    return s;
}

TEST(NtfsVolume, BootSectorMatchesTheOracleFields) {
    const auto L = oracle("ntfs_volume_probe_layout64.expected");
    const auto big = oracle("ntfs_volume_probe_bigvol_system.expected");
    Volume v;
    std::vector<u8> bs(512);
    v.vol->read(0, bs);
    EXPECT_EQ(std::string(reinterpret_cast<char*>(bs.data()) + 3, 8), "NTFS    ");
    EXPECT_EQ(rd16(bs, 11), num(field(L, "jump=", "bytes_per_sector")));
    EXPECT_EQ(bs[13], num(field(L, "jump=", "sectors_per_cluster")));
    EXPECT_EQ(bs[21], hex(field(L, "jump=", "media")));
    EXPECT_EQ(rd16(bs, 24), num(field(L, "spt=", "spt")));
    EXPECT_EQ(rd16(bs, 26), num(field(L, "spt=", "heads")));
    EXPECT_EQ(rd32(bs, 36), hex(field(L, "spt=", "bpb_0x24")));
    EXPECT_EQ(bs[64], hex(field(L, "total_sectors=", "clusters_per_record")));
    EXPECT_EQ(bs[68], hex(field(L, "total_sectors=", "clusters_per_index")));
    EXPECT_EQ(rd16(bs, 510), hex(field(L, "total_sectors=", "end")));
    EXPECT_EQ(rd64(bs, 56), num(field(L, "total_sectors=", "mftmirr_lcn")));
    // Big volumes keep $MFT at the measured LCN.
    if (v.vol->total_clusters() >= 4 * 786432ull) {
        EXPECT_EQ(rd64(bs, 48), num(field(big, "bps=", "mft_lcn")));
    }
    // (total_sectors + 1) * 512 is the partition length; the serial's low
    // half is GetVolumeInformation's.
    EXPECT_EQ(field(L, "length_info=", "total_sectors_plus1_times_bps_eq_length"), "1");
    EXPECT_EQ((rd64(bs, 40) + 1) * 512, v.vol->partition_length());
    EXPECT_EQ(field(L, "serial_low32", "serial_low32_matches_GetVolumeInformation"), "1");
    EXPECT_EQ(static_cast<u32>(rd64(bs, 72)), static_cast<u32>(v.fs->stat("").value().volume_id));
    // The backup boot sector at the partition's last sector.
    std::vector<u8> backup(512);
    v.vol->read(rd64(bs, 40) * 512, backup);
    EXPECT_EQ(backup, bs);
}

TEST(NtfsVolume, RecordsCarryTheMeasuredHeaderAndFixups) {
    const auto L = oracle("ntfs_volume_probe_layout64.expected");
    Volume v;
    const std::vector<u8> root = v.record(5);
    ASSERT_EQ(root.size(), 1024u);
    // record 5's header line on the real volume
    std::string hdr;
    for (usize i = 0; i < L.size(); ++i) if (L[i].rfind("record 5 ->", 0) == 0) { hdr = L[i + 2]; break; }
    ASSERT_FALSE(hdr.empty());
    const std::vector<std::string> one{hdr.substr(2)};
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(root.data()), 4), field(one, "sig=", "sig"));
    EXPECT_EQ(rd16(root, 4), num(field(one, "sig=", "usa_ofs")));
    EXPECT_EQ(rd16(root, 6), num(field(one, "sig=", "usa_count")));
    EXPECT_EQ(rd16(root, 16), num(field(one, "sig=", "seq")));
    EXPECT_EQ(rd16(root, 20), num(field(one, "sig=", "attr_ofs")));
    EXPECT_EQ(rd16(root, 22), hex(field(one, "sig=", "flags")));
    EXPECT_EQ(rd32(root, 44), 5u);
    // A raw read of the MFT holds the protected form: every sector ends in
    // the update sequence number and undoing it gives the FSCTL bytes
    // (raw_fixups_good=1 fsctl_equals_raw_fixed=1).
    std::vector<u8> bs(512);
    v.vol->read(0, bs);
    std::vector<u8> raw(1024);
    v.vol->read(rd64(bs, 48) * 4096 + 5 * 1024, raw);
    const u16 usn = rd16(raw, 48);
    EXPECT_EQ(rd16(raw, 510), usn);
    EXPECT_EQ(rd16(raw, 1022), usn);
    std::memcpy(raw.data() + 510, raw.data() + 50, 2);
    std::memcpy(raw.data() + 1022, raw.data() + 52, 2);
    EXPECT_EQ(raw, root);
    // Unused records 16..23: the FSCTL returns the nearest lower in-use one.
    u64 got = 0;
    ASSERT_TRUE(v.vol->file_record(20, got).has_value());
    EXPECT_EQ(got, hex(field(L, "record 20 ->", "frn")));
}

TEST(NtfsVolume, FileIdsAreTheRecordNumbers) {
    const auto L = oracle("ntfs_volume_probe_layout64.expected");
    Volume v;
    // The root's ID is the measured one.
    EXPECT_EQ(v.frn(""), hex(field(L, "file '' ", "frn")));
    for (const char* f : {"small.txt", "medium.bin", "large.bin", "empty.txt", "LongFileName_Example.txt",
                          "dir1", "dir1/f000.txt", "dir1/f299.txt", "dir1/sub", "link.txt"}) {
        SCOPED_TRACE(f);
        const u64 frn = v.frn(f);
        const std::vector<u8> r = v.record(frn & store::kRecordMask);
        ASSERT_EQ(r.size(), 1024u);
        EXPECT_EQ(rd16(r, 16), frn >> 48) << "sequence";
        // Every $FILE_NAME names the parent by its own file ID.
        const std::string rel(f);
        const std::string parent = rel.find('/') == std::string::npos ? "" : rel.substr(0, rel.rfind('/'));
        bool seen = false;
        for (auto [t, a] : attrs(r)) {
            if (t != 0x30) continue;
            seen = true;
            EXPECT_EQ(rd64(r, a + rd16(r, a + 20)), v.frn(parent));
        }
        EXPECT_TRUE(seen);
    }
    // Hard links share a record and both names are in it (layout probe:
    // small.txt links=2).
    EXPECT_EQ(v.frn("small.txt"), v.frn("link.txt"));
    const std::vector<u8> r = v.record(v.frn("small.txt") & store::kRecordMask);
    std::string small_hdr;
    for (usize i = 0; i < L.size(); ++i) if (L[i].rfind("file 'small.txt'", 0) == 0) { small_hdr = L[i + 2]; break; }
    EXPECT_EQ(rd16(r, 18), num(field({small_hdr.substr(2)}, "sig=", "links")));
}

TEST(NtfsVolume, ResidencyAndClusterContents) {
    const auto L = oracle("ntfs_volume_probe_layout64.expected");
    Volume v;
    auto data_attr = [&](const char* f) {
        const std::vector<u8> r = v.record(v.frn(f) & store::kRecordMask);
        for (auto [t, a] : attrs(r)) if (t == 0x80 && r[a + 9] == 0) return std::make_pair(r, a);
        return std::make_pair(r, usize{0});
    };
    // small.txt (100 bytes) resident, medium.bin (5000) not: the probe's
    // retrieval answers (ERROR_HANDLE_EOF for resident data).
    auto [sr, sa] = data_attr("small.txt");
    EXPECT_EQ(sr[sa + 8], 0);
    EXPECT_EQ(field(L, "  retrieval ok=0", "gle"), "38");
    auto [mr, ma] = data_attr("medium.bin");
    ASSERT_EQ(mr[ma + 8], 1);
    EXPECT_EQ(rd64(mr, ma + 48), 5000u);
    EXPECT_EQ(rd64(mr, ma + 40), 8192u);   // two clusters (layout probe alloc=8192)
    auto run = v.vol->retrieval(v.frn("medium.bin"));
    ASSERT_TRUE(run.has_value());
    std::vector<u8> cluster(4096);
    v.vol->read(run->first * 4096, cluster);
    std::ifstream in(v.root + "/medium.bin", std::ios::binary);
    std::vector<char> head(16);
    in.read(head.data(), 16);
    EXPECT_EQ(std::memcmp(cluster.data(), head.data(), 16), 0) << "raw_cluster_matches_data";
}

TEST(NtfsVolume, LargeDirectoryIsAnIndexTree) {
    const auto L = oracle("ntfs_volume_probe_layout64.expected");
    Volume v;
    const u64 dir = v.frn("dir1") & store::kRecordMask;
    const std::vector<u8> r = v.record(dir);
    usize alloc = 0, root_attr = 0;
    for (auto [t, a] : attrs(r)) { if (t == 0xA0) alloc = a; if (t == 0x90) root_attr = a; }
    ASSERT_NE(alloc, 0u);
    ASSERT_NE(root_attr, 0u);
    // INDEX_ROOT: $I30 over FILE_NAME, collation 1, 4096-byte blocks.
    const usize rv = root_attr + rd16(r, root_attr + 20);
    EXPECT_EQ(rd32(r, rv + 0), hex(field(L, "    index_root", "type")));
    EXPECT_EQ(rd32(r, rv + 4), num(field(L, "    index_root", "collation")));
    EXPECT_EQ(rd32(r, rv + 8), num(field(L, "    index_root", "block")));
    // Walk every INDX block: protected form, measured header, and the
    // in-order key sequence is the 300 files plus "sub", sorted.
    const usize mp = alloc + rd16(r, alloc + 32);
    ASSERT_EQ(r[mp] & 0x0F, 1);
    const u64 blocks = rd64(r, alloc + 48) / 4096;
    std::vector<u8> bs(512);
    v.vol->read(0, bs);
    auto run = v.vol->retrieval(v.frn("dir1"));
    ASSERT_TRUE(run.has_value());
    std::map<u64, std::vector<u8>> nodes;
    std::string blk_line;
    bool in_dir1 = false;
    for (const auto& l : L) {
        if (l.rfind("  dir1 INDX", 0) == 0) in_dir1 = true;
        if (in_dir1 && l.find("block0 sig=INDX") != std::string::npos) { blk_line = l; break; }
    }
    for (u64 b = 0; b < blocks; ++b) {
        std::vector<u8> blk(4096);
        v.vol->read((run->first + b) * 4096, blk);
        EXPECT_EQ(std::string(reinterpret_cast<char*>(blk.data()), 4), "INDX");
        EXPECT_EQ(rd16(blk, 4), num(field({blk_line}, "  block0", "usa_ofs")));
        EXPECT_EQ(rd16(blk, 6), num(field({blk_line}, "  block0", "usa_count")));
        EXPECT_EQ(rd32(blk, 24), num(field({blk_line}, "  block0", "eo")));
        EXPECT_EQ(rd32(blk, 32), num(field({blk_line}, "  block0", "al")));
        const u16 usn = rd16(blk, 40);
        for (int s = 1; s <= 8; ++s) {
            EXPECT_EQ(rd16(blk, s * 512 - 2), usn);
            std::memcpy(blk.data() + s * 512 - 2, blk.data() + 40 + 2 * s, 2);
        }
        nodes[rd64(blk, 16)] = blk;
    }
    std::vector<std::u16string> order;
    std::function<void(const std::vector<u8>&, usize)> walk = [&](const std::vector<u8>& n, usize e) {
        for (;;) {
            const u16 len = rd16(n, e + 8), flags = rd16(n, e + 12);
            if (flags & 1) {
                const u64 sub = rd64(n, e + len - 8);
                walk(nodes.at(sub), 24 + rd32(nodes.at(sub), 24));
            }
            if (flags & 2) return;
            std::u16string s(n[e + 16 + 64], u'\0');
            std::memcpy(s.data(), n.data() + e + 16 + 66, s.size() * 2);
            order.push_back(s);
            e += len;
        }
    };
    walk(r, rv + 16 + rd32(r, rv + 16));
    ASSERT_EQ(order.size(), 301u);
    for (usize i = 0; i < 300; ++i) {
        char n[16];
        std::snprintf(n, sizeof n, "f%03zu.txt", i);
        EXPECT_EQ(order[i], store::utf16_name(n));
    }
    EXPECT_EQ(order[300], u"sub");
}

/// Reasons of the records the journal holds after @p from.
std::vector<u32> reasons_since(store::NtfsStore& s, i64 from, std::vector<std::u16string>* names = nullptr) {
    std::vector<u32> out;
    const store::JournalInfo j = s.journal();
    std::vector<u8> buf(static_cast<usize>(j.next - from) + 64);
    s.read_journal(from, buf);
    usize off = 0;
    while (off + 60 <= static_cast<usize>(j.next - from)) {
        const u32 len = rd32(buf, off);
        if (len == 0) { off = (off / 4096 + 1) * 4096; continue; }
        out.push_back(rd32(buf, off + 40));
        if (names) {
            std::u16string n(rd16(buf, off + 56) / 2, u'\0');
            std::memcpy(n.data(), buf.data() + off + 60, n.size() * 2);
            names->push_back(n);
        }
        off += len;
    }
    return out;
}

/// The measured reasons for one file of the usn probe, in order.
std::vector<u32> oracle_reasons(const char* file, usize first, usize count) {
    std::vector<u32> out;
    bool in = false;
    for (const auto& l : oracle("ntfs_volume_probe_usn64.expected")) {
        if (l.rfind("read v0_all", 0) == 0) { in = true; continue; }
        if (in && l.rfind("read ", 0) == 0) break;
        if (in && l.find(std::string("file=") + file + " ") != std::string::npos) {
            out.push_back(static_cast<u32>(hex(field({l}, "  v2.0", "reason"))));
        }
    }
    return std::vector<u32>(out.begin() + static_cast<long>(std::min(first, out.size())),
                            out.begin() + static_cast<long>(std::min(first + count, out.size())));
}

TEST(NtfsVolume, GuestChangesBecomeUsnRecords) {
    Volume v;
    store::NtfsStore& s = *v.fs->ntfs_store();
    const auto j0 = s.journal();
    ASSERT_TRUE(j0.active);
    // CreateFile(CREATE_NEW) + two writes + close: FILE_CREATE, then
    // | DATA_EXTEND once, then | CLOSE (usn probe, usn\a.txt).
    auto h = v.fs->open("a.txt", capsule::AccessMode::Write, capsule::ShareMode::None,
                        capsule::CreationDisposition::CreateNew);
    ASSERT_TRUE(h.is_ok());
    const u8 data[10] = {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9'};
    ASSERT_TRUE(v.fs->write(h.value(), data).is_ok());
    ASSERT_TRUE(v.fs->write(h.value(), std::span<const u8>(data, 3)).is_ok());
    ASSERT_TRUE(v.fs->close(h.value()).is_ok());
    std::vector<std::u16string> names;
    EXPECT_EQ(reasons_since(s, j0.next, &names), oracle_reasons("usn\\a.txt", 0, 3));
    EXPECT_EQ(names.front(), u"a.txt");
    // Rename: OLD alone, NEW, NEW|CLOSE (usn probe a.txt -> b.txt).
    const i64 j1 = s.journal().next;
    ASSERT_TRUE(v.fs->rename("a.txt", "b.txt").is_ok());
    names.clear();
    const auto oracle_all = oracle_reasons("usn\\a.txt", 0, 64);
    std::vector<u32> rename_expect;
    for (usize i = 0; i < oracle_all.size(); ++i) {
        if (oracle_all[i] == store::usn_reason::RenameOldName) {
            rename_expect.assign(oracle_all.begin() + static_cast<long>(i), oracle_all.begin() + static_cast<long>(i + 3));
            break;
        }
    }
    EXPECT_EQ(reasons_since(s, j1, &names), rename_expect);
    ASSERT_EQ(names.size(), 3u);
    EXPECT_EQ(names[0], u"a.txt");
    EXPECT_EQ(names[1], u"b.txt");
    // Delete: one FILE_DELETE | CLOSE record.
    const i64 j2 = s.journal().next;
    ASSERT_TRUE(v.fs->remove("b.txt").is_ok());
    const auto del = reasons_since(s, j2);
    ASSERT_EQ(del.size(), 1u);
    EXPECT_EQ(del[0], oracle_all.back());
    // The model follows the journal: the file is gone from the root index
    // and a new file appears in it with the FRN stat reports.
    write(v.root + "/later.txt", "x");
    auto h2 = v.fs->open("made.txt", capsule::AccessMode::Write, capsule::ShareMode::None,
                         capsule::CreationDisposition::CreateNew);
    ASSERT_TRUE(h2.is_ok());
    ASSERT_TRUE(v.fs->close(h2.value()).is_ok());
    v.vol->sync();
    const u64 made = v.frn("made.txt");
    auto e = v.vol->file_usn(made);
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(e->name, u"made.txt");
    EXPECT_EQ(e->frn, made);
}

TEST(NtfsVolume, HostChangesFoundByTheScanAreJournaled) {
    Volume v;
    store::NtfsStore& s = *v.fs->ntfs_store();
    const i64 j0 = s.journal().next;
    // A change made outside the capsule while no view was watching.
    write(v.root + "/small.txt", std::string(200, 'b'));
    v.vol.reset();
    v.vol = std::make_shared<ntfs_view::NtfsVolume>(v.fs.get(), v.fs->ntfs_store());
    // An in-flight host watcher retains the volume after the mount goes
    // away. Its first scan must still use the same file IDs and journal.
    v.fs.reset();
    v.vol->sync();
    std::vector<std::u16string> names;
    const auto r = reasons_since(s, j0, &names);
    ASSERT_FALSE(r.empty());
    EXPECT_TRUE(r.back() & store::usn_reason::Close);
    EXPECT_TRUE(r.back() & store::usn_reason::DataExtend);
}

TEST(NtfsVolume, FileIdsPersistAcrossStores) {
    Volume v;
    const u64 before = v.frn("dir1/f123.txt");
    v.vol.reset();
    auto fs2 = std::make_unique<HostFileSystem>(v.root);
    // Another process: a fresh mapping of the same store files.
    capsule::ntfs::NtfsStore::open(v.meta, v.root);
    ASSERT_TRUE(fs2->enable_ntfs_view(v.meta));
    EXPECT_EQ(fs2->stat("dir1/f123.txt").value().file_id, before);
}

// Two processes share the tables. Records one of them frees and hands to other
// files must reach the other's inode index, whether it follows the log of
// recent reuses or has fallen further behind than the log goes: a file it
// missed would be given a second record, and so a second file ID.
TEST(NtfsVolume, ReusedRecordsReachEveryOpenStore) {
    char tmpl[] = "/tmp/vitreo_ntfs_reuse_XXXXXX";
    const std::string dir = ::mkdtemp(tmpl);
    std::filesystem::create_directories(dir + "/c");
    {
        auto a = capsule::ntfs::NtfsStore::open(dir + "/meta", dir + "/c");
        auto b = capsule::ntfs::NtfsStore::open(dir + "/meta", dir + "/c");
        ASSERT_TRUE(a && b);
        const u64 dev = a->root_dev();
        constexpr u64 kFirst = 1ull << 40;  // no real inode of this volume
        constexpr u64 kFiles = 400;
        std::vector<u64> frn(kFiles);
        for (u64 i = 0; i < kFiles; ++i) frn[i] = a->frn_for(dev, kFirst + i, false).value();
        for (u64 i = 0; i < kFiles; ++i) ASSERT_EQ(b->lookup_frn(dev, kFirst + i), frn[i]) << i;

        u64 next = kFirst + kFiles;
        for (const u64 batch : {1u, 100u, 300u}) {  // the log holds 128
            SCOPED_TRACE(batch);
            const u64 high_water = a->record_high_water();
            std::vector<u64> old(batch);
            for (u64 i = 0; i < batch; ++i) {
                old[i] = kFirst + i + (batch == 1 ? 0 : batch == 100 ? 1 : 101);
                if (old[i] >= kFirst + kFiles) { old[i] = 0; continue; }
                a->free_record(a->lookup_frn(dev, old[i]).value() & 0xFFFFFFFFFFFFull);
            }
            std::map<u64, u64> added;
            for (u64 i = 0; i < batch; ++i, ++next) {
                if (old[i] != 0) added[next] = a->frn_for(dev, next, false).value();
            }
            EXPECT_EQ(a->record_high_water(), high_water) << "records were not reused";
            for (const auto& [ino, id] : added) {
                ASSERT_EQ(b->lookup_frn(dev, ino), id);
                ASSERT_EQ(b->frn_for(dev, ino, false), id);
            }
            for (const u64 ino : old) {
                if (ino != 0) EXPECT_FALSE(b->lookup_frn(dev, ino).has_value()) << ino;
            }
        }
        // A store opened now indexes the reused records from the table.
        auto c = capsule::ntfs::NtfsStore::open(dir + "/meta", dir + "/c");
        ASSERT_TRUE(c);
        EXPECT_EQ(c->lookup_frn(dev, next - 1).has_value(), b->lookup_frn(dev, next - 1).has_value());
        EXPECT_EQ(c->lookup_frn(dev, kFirst + kFiles), b->lookup_frn(dev, kFirst + kFiles));
        EXPECT_TRUE(c->lookup_frn(dev, kFirst + kFiles).has_value());
    }
    std::filesystem::remove_all(dir);
}

// ---- FileManager: volume handle rules ----

struct VolumeFm {
    Volume v;
    capsule::Vfs vfs;
    HandleTable handles;
    GuestMemory memory;
    GuestElevationState elevated{true};
    GuestElevationState user{false};
    std::unique_ptr<FileManager> fm;
    explicit VolumeFm(bool admin) {
        auto fs = std::make_unique<HostFileSystem>(v.root);
        EXPECT_TRUE(fs->enable_ntfs_view(v.meta));
        EXPECT_TRUE(vfs.mount_drive('C', std::move(fs)).is_ok());
        EXPECT_TRUE(memory.map_region(0x100000, 0x20000, MemoryProtection::ReadWrite).is_ok());
        fm = std::make_unique<FileManager>(vfs, handles, memory);
        fm->set_elevation_state(admin ? &elevated : &user);
    }
};

TEST(NtfsVolumeHandle, NonElevatedDataOpensOfTheSystemVolumeAreDenied) {
    const auto A = oracle("ntfs_volume_probe_access_system64.expected");
    VolumeFm t(false);
    struct Case { const char* name; u32 access; };
    for (Case c : {Case{"generic_read", 0x80000000u}, Case{"file_read_data", 0x1u}, Case{"read_ea", 0x8u},
                   Case{"zero_access", 0u}, Case{"read_attributes", 0x80u}, Case{"read_control", 0x20000u}}) {
        SCOPED_TRACE(c.name);
        set_last_error(0);
        const Handle h = t.fm->create_file("\\\\.\\C:", c.access, 3, 3, 0);
        const std::string prefix = std::string("filtered ") + c.name + " ";
        EXPECT_EQ(h != INVALID_HANDLE ? "1" : "0", field(A, prefix, "ok"));
        if (h == INVALID_HANDLE) {
            EXPECT_EQ(std::to_string(get_last_error()), field(A, prefix, "gle"));
        } else {
            // FSCTLs on a handle that did not open the filesystem.
            u32 got = 0;
            EXPECT_FALSE(t.fm->device_io_control(h, 0x00090028, 0, 0, 0, 0, got));
            EXPECT_EQ(std::to_string(get_last_error()), field(A, prefix, "mounted ok=0 gle"));
            t.fm->close_file(h);
        }
    }
}

TEST(NtfsVolumeHandle, ReadsAreSectorAlignedAndFsctlsAnswer) {
    const auto L = oracle("ntfs_volume_probe_layout64.expected");
    VolumeFm t(true);
    const Handle h = t.fm->create_file("\\\\.\\C:", 0x80000000u, 3, 3, 0);
    ASSERT_NE(h, INVALID_HANDLE);
    u32 n = 0;
    // len100 / len513 / oddbuf -> ERROR_INVALID_PARAMETER; 512 at 0 reads.
    EXPECT_FALSE(t.fm->read_file(h, 0x100000, 100, 0, &n));
    EXPECT_EQ(std::to_string(get_last_error()), field(L, "  len100", "gle"));
    EXPECT_FALSE(t.fm->read_file(h, 0x100001, 512, 0, &n));
    EXPECT_EQ(std::to_string(get_last_error()), field(L, "  oddbuf", "gle"));
    EXPECT_TRUE(t.fm->read_file(h, 0x100000, 512, 0, &n));
    EXPECT_EQ(n, 512u);
    // SetFilePointer to an unaligned offset fails and leaves the pointer.
    EXPECT_FALSE(t.fm->set_file_pointer64(h, 100, FILE_BEGIN).has_value());
    EXPECT_EQ("0/" + std::to_string(get_last_error()), field(L, "  off100", "setptr"));
    EXPECT_FALSE(t.fm->set_file_pointer64(h, 0, FILE_END).has_value());
    // FSCTL_IS_VOLUME_MOUNTED and the NTFS volume data sizes.
    u32 got = 0;
    EXPECT_TRUE(t.fm->device_io_control(h, 0x00090028, 0, 0, 0, 0, got));
    for (u32 size : {95u, 96u, 100u, 104u, 112u, 127u, 128u, 200u}) {
        SCOPED_TRACE(size);
        const std::string prefix = "size" + std::to_string(size) + " ";
        const bool ok = t.fm->device_io_control(h, 0x00090064, 0, 0, 0x100000, size, got);
        EXPECT_EQ(ok ? "1" : "0", field(L, prefix, "ok"));
        if (ok) {
            EXPECT_EQ(std::to_string(got), field(L, prefix, "bytes"));
        } else {
            EXPECT_EQ(std::to_string(get_last_error()), field(L, prefix, "gle"));
        }
    }
    // FSCTL_GET_NTFS_FILE_RECORD output sizes.
    (void)t.memory.write_u32(0x110000, 5);
    (void)t.memory.write_u32(0x110004, 0);
    for (u32 size : {13u, 100u, 1035u, 1036u}) {
        SCOPED_TRACE(size);
        const std::string prefix = "getrec_out" + std::to_string(size) + " ";
        const bool ok = t.fm->device_io_control(h, 0x00090068, 0x110000, 8, 0x100000, size, got);
        EXPECT_EQ(ok ? "1" : "0", field(L, prefix, "ok"));
        if (!ok) EXPECT_EQ(std::to_string(get_last_error()), field(L, prefix, "gle"));
    }
    // FSCTL_QUERY_USN_JOURNAL output sizes (usn probe query_outN).
    const auto U = oracle("ntfs_volume_probe_usn64.expected");
    for (u32 size : {55u, 56u, 60u, 63u, 64u, 80u, 81u}) {
        SCOPED_TRACE(size);
        const std::string prefix = "query_out" + std::to_string(size) + " ";
        const bool ok = t.fm->device_io_control(h, 0x000900F4, 0, 0, 0x100000, size, got);
        EXPECT_EQ(ok ? "1" : "0", field(U, prefix, "ok"));
        if (ok) EXPECT_EQ(std::to_string(got), field(U, prefix, "bytes"));
        else EXPECT_EQ(std::to_string(get_last_error()), field(U, prefix, "gle"));
    }
    // FSCTL_ENUM_USN_DATA reaches the end with ERROR_HANDLE_EOF, and every
    // record names a file whose stat ID it carries.
    std::vector<u8> in(24, 0);
    u64 high = 0x7FFFFFFFFFFFFFFFull;
    std::memcpy(in.data() + 16, &high, 8);
    std::set<u64> frns;
    for (int calls = 0; calls < 100; ++calls) {
        (void)t.memory.write_bytes(0x110000, in.data(), 24);
        if (!t.fm->device_io_control(h, 0x000900B3, 0x110000, 24, 0x100000, 0x10000, got)) {
            EXPECT_EQ(std::to_string(get_last_error()), field(U, "enum_v0 end", "gle"));
            break;
        }
        std::vector<u8> out(got);
        (void)t.memory.read_bytes(0x100000, out.data(), got);
        for (usize off = 8; off < got; off += rd32(out, off)) frns.insert(rd64(out, off + 8));
        std::memcpy(in.data(), out.data(), 8);
    }
    EXPECT_TRUE(frns.count(t.v.frn("dir1/f150.txt")));
    EXPECT_TRUE(frns.count(t.v.frn("medium.bin")));
    t.fm->close_file(h);
}

}  // namespace
