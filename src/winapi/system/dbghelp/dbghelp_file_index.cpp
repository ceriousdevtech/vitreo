// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/system/dbghelp/dbghelp_file_index.hpp"

#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline dbghelp {
namespace {

constexpr u16 kImageFileDebugStripped = 0x0200;
constexpr u32 kDebugTypeCodeView = 2;
constexpr u32 kDebugTypeMisc = 4;
constexpr u32 kMiscExeName = 1;
constexpr u32 kDebugDirectoryIndex = 6;
constexpr u32 kDebugEntrySize = 28;
/// A debug directory larger than this is not an image's (pecoff limits
/// nothing; this bounds the read).
constexpr u32 kMaxDebugEntries = 256;
constexpr usize kMaxPath = 260;

u16 le16(const u8* p) { return static_cast<u16>(p[0] | (p[1] << 8)); }
u32 le32(const u8* p) {
    return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) |
           (static_cast<u32>(p[2]) << 16) | (static_cast<u32>(p[3]) << 24);
}

struct Section {
    u32 va, vsize, raw_ptr, raw_size;
};

/// A NUL-terminated name of at most @p limit bytes at @p offset.
std::string read_name(const FileReadAt& read, u64 file_size, u64 offset, u64 limit) {
    std::string out;
    if (offset >= file_size) return out;
    const u64 n = std::min<u64>(limit, file_size - offset);
    std::vector<u8> bytes(static_cast<usize>(n));
    if (n == 0 || !read(offset, bytes)) return out;
    for (u8 b : bytes) {
        if (b == 0) break;
        out.push_back(static_cast<char>(b));
    }
    return out;
}

/// Copy at most MAX_PATH characters plus the terminator into a field.
void put_text(std::vector<u8>& buf, usize at, const std::string& utf8, bool wide) {
    if (wide) {
        std::vector<u16> units = utf8_to_utf16(utf8);
        if (units.size() > kMaxPath) units.resize(kMaxPath);
        for (usize i = 0; i < units.size(); ++i) {
            buf[at + i * 2] = static_cast<u8>(units[i]);
            buf[at + i * 2 + 1] = static_cast<u8>(units[i] >> 8);
        }
    } else {
        std::string bytes = utf8_to_acp(utf8);
        if (bytes.size() > kMaxPath) bytes.resize(kMaxPath);
        std::memcpy(buf.data() + at, bytes.data(), bytes.size());
    }
}

void put32(std::vector<u8>& buf, usize at, u32 v) {
    for (int i = 0; i < 4; ++i) buf[at + i] = static_cast<u8>(v >> (8 * i));
}

}  // namespace

std::string file_name_part(const std::string& path) {
    const usize cut = path.find_last_of("\\/:");
    return cut == std::string::npos ? path : path.substr(cut + 1);
}

bool read_file_index(const FileReadAt& read, u64 file_size, FileIndexInfo& out) {
    out = FileIndexInfo{};
    u8 dos[64];
    if (file_size < sizeof dos || !read(0, dos) || dos[0] != 'M' || dos[1] != 'Z') return false;
    const u32 pe = le32(dos + 0x3C);
    u8 nt[24];
    if (!read(pe, nt) || std::memcmp(nt, "PE\0\0", 4) != 0) return false;
    const u16 sections = le16(nt + 6);
    const u16 optional_size = le16(nt + 20);
    out.timestamp = le32(nt + 8);
    out.stripped = (le16(nt + 22) & kImageFileDebugStripped) != 0;

    std::vector<u8> opt(optional_size);
    if (optional_size < 2 || !read(pe + 24, opt)) return false;
    const u16 magic = le16(opt.data());
    const usize dirs_at = magic == 0x20B ? 112 : magic == 0x10B ? 96 : 0;
    if (dirs_at == 0 || optional_size < 60) return false;
    out.size = le32(opt.data() + 56);
    const u32 dir_count = optional_size >= dirs_at ? le32(opt.data() + dirs_at - 4) : 0;
    u32 debug_rva = 0, debug_size = 0;
    if (dir_count > kDebugDirectoryIndex && optional_size >= dirs_at + 8 * (kDebugDirectoryIndex + 1)) {
        debug_rva = le32(opt.data() + dirs_at + 8 * kDebugDirectoryIndex);
        debug_size = le32(opt.data() + dirs_at + 8 * kDebugDirectoryIndex + 4);
    }

    std::vector<Section> table;
    {
        std::vector<u8> raw(static_cast<usize>(sections) * 40);
        if (!raw.empty() && !read(pe + 24 + optional_size, raw)) return false;
        for (u16 i = 0; i < sections; ++i) {
            const u8* s = raw.data() + i * 40;
            table.push_back({le32(s + 12), le32(s + 8), le32(s + 20), le32(s + 16)});
        }
    }
    const auto file_offset = [&](u32 rva) -> std::optional<u64> {
        for (const Section& s : table) {
            const u32 span = std::max(s.vsize, s.raw_size);
            if (rva >= s.va && rva < s.va + span && rva - s.va < s.raw_size)
                return static_cast<u64>(s.raw_ptr) + (rva - s.va);
        }
        return std::nullopt;
    };

    if (debug_rva != 0 && debug_size >= kDebugEntrySize) {
        const auto at = file_offset(debug_rva);
        const u32 count = std::min(debug_size / kDebugEntrySize, kMaxDebugEntries);
        std::vector<u8> entries(static_cast<usize>(count) * kDebugEntrySize);
        if (at && read(*at, entries)) {
            for (u32 i = 0; i < count; ++i) {
                const u8* e = entries.data() + i * kDebugEntrySize;
                const u32 type = le32(e + 12);
                const u32 data_size = le32(e + 16);
                const u32 data_ptr = le32(e + 24);
                if (type == kDebugTypeCodeView && data_size >= 16) {
                    u8 head[24]{};
                    if (!read(data_ptr, std::span<u8>(head, std::min<u32>(data_size, 24)))) continue;
                    if (std::memcmp(head, "RSDS", 4) == 0 && data_size >= 24) {
                        std::copy(head + 4, head + 20, out.guid.begin());
                        out.age = le32(head + 20);
                        out.sig = 0;
                        out.pdbfile = read_name(read, file_size, data_ptr + 24, data_size - 24);
                    } else if (std::memcmp(head, "NB10", 4) == 0) {
                        out.sig = le32(head + 8);
                        out.age = le32(head + 12);
                        out.pdbfile = read_name(read, file_size, data_ptr + 16, data_size - 16);
                    }
                } else if (type == kDebugTypeMisc && data_size > 12) {
                    std::vector<u8> misc(data_size);
                    if (!read(data_ptr, misc) || le32(misc.data()) != kMiscExeName) continue;
                    const u32 len = std::min<u32>(le32(misc.data() + 4), data_size);
                    if (len <= 12) continue;
                    if (misc[8] != 0) {
                        std::vector<u16> units;
                        for (u32 k = 12; k + 1 < len; k += 2) {
                            const u16 c = le16(misc.data() + k);
                            if (c == 0) break;
                            units.push_back(c);
                        }
                        out.dbgfile = utf16_to_utf8(units.data(), static_cast<int>(units.size()));
                    } else {
                        for (u32 k = 12; k < len && misc[k] != 0; ++k)
                            out.dbgfile.push_back(static_cast<char>(misc[k]));
                    }
                }
            }
        }
    }
    return !out.stripped && (!out.pdbfile.empty() || !out.dbgfile.empty());
}

std::vector<u8> encode_index_info(const FileIndexInfo& info, const std::string& file_name,
                                  bool wide) {
    // SYMSRV_INDEX_INFOW: sizeofstruct@0 file@4 stripped@528 timestamp@532
    // size@536 dbgfile@540 pdbfile@1062 guid@1584 sig@1600 age@1604.
    // SYMSRV_INDEX_INFO: file@4 stripped@268 timestamp@272 size@276
    // dbgfile@280 pdbfile@541 guid@804 sig@820 age@824 (828 bytes).
    const usize total = wide ? kIndexInfoWSize : kIndexInfoASize;
    const usize stripped_at = wide ? 528 : 268;
    const usize dbg_at = wide ? 540 : 280;
    const usize pdb_at = wide ? 1062 : 541;
    const usize guid_at = wide ? 1584 : 804;
    std::vector<u8> buf(total, 0);
    put32(buf, 0, static_cast<u32>(total));
    put_text(buf, 4, file_name, wide);
    put32(buf, stripped_at, info.stripped ? 1u : 0u);
    put32(buf, stripped_at + 4, info.timestamp);
    put32(buf, stripped_at + 8, info.size);
    put_text(buf, dbg_at, info.dbgfile, wide);
    put_text(buf, pdb_at, info.pdbfile, wide);
    std::copy(info.guid.begin(), info.guid.end(), buf.begin() + static_cast<std::ptrdiff_t>(guid_at));
    put32(buf, guid_at + 16, info.sig);
    put32(buf, guid_at + 20, info.age);
    return buf;
}

}  // namespace vitreo::winapi::dbghelp
