/// @file volume_device.cpp
/// @brief Raw volume handles (CreateFile "\\.\X:") on capsule volumes that
///        Vitreo presents as NTFS: open rules, sector-aligned reads of the
///        generated image, and the NTFS FSCTLs and disk/volume IOCTLs.
///
/// Every rule here is measured by tools/oracle_probe/ntfs_volume_probe on a
/// real Windows 11 system volume and fresh NTFS VHDs
/// (tests/oracle_data/ntfs_volume_probe_*.expected); structures are the SDK
/// winioctl.h definitions.

#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/io/ntfs_volume.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/common/elevation.hpp"
#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/share_access.hpp"
#include "platform/host_hardware.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace vitreo::winapi::inline ntdll {

namespace {

namespace ns = capsule::ntfs;
using ntfs_view::NtfsVolume;

// winnt.h access rights.
constexpr u32 kReadData = 0x0001, kWriteData = 0x0002, kAppendData = 0x0004, kReadEa = 0x0008,
              kWriteEa = 0x0010, kExecute = 0x0020, kReadAttributes = 0x0080,
              kWriteAttributes = 0x0100, kDelete = 0x00010000, kReadControl = 0x00020000,
              kSynchronize = 0x00100000, kGenericAll = 0x10000000, kGenericExecute = 0x20000000,
              kGenericWrite = 0x40000000, kGenericRead = 0x80000000;
constexpr u32 kStandardWrite = 0x000F0000;

u32 map_generic(u32 a) {
    if (a & kGenericRead) a |= kReadControl | kReadData | kReadAttributes | kReadEa | kSynchronize;
    if (a & kGenericWrite) a |= kReadControl | kWriteData | kWriteAttributes | kWriteEa | kAppendData | kSynchronize;
    if (a & kGenericExecute) a |= kReadControl | kReadAttributes | kExecute | kSynchronize;
    if (a & kGenericAll) a |= 0x001F01FF;
    return a & ~(kGenericRead | kGenericWrite | kGenericExecute | kGenericAll);
}

// Win32 errors without a shared constant.
constexpr u32 kErrorJournalNotActive = 1179;
constexpr u32 kErrorJournalEntryDeleted = 1181;

// Control codes (winioctl.h).
constexpr u32 FSCTL_LOCK_VOLUME = 0x00090018, FSCTL_UNLOCK_VOLUME = 0x0009001C,
              FSCTL_DISMOUNT_VOLUME = 0x00090020, FSCTL_IS_VOLUME_MOUNTED = 0x00090028,
              FSCTL_GET_NTFS_VOLUME_DATA = 0x00090064, FSCTL_GET_NTFS_FILE_RECORD = 0x00090068,
              FSCTL_GET_VOLUME_BITMAP = 0x0009006F, FSCTL_GET_RETRIEVAL_POINTERS = 0x00090073,
              FSCTL_ALLOW_EXTENDED_DASD_IO = 0x00090083, FSCTL_ENUM_USN_DATA = 0x000900B3,
              FSCTL_READ_USN_JOURNAL = 0x000900BB, FSCTL_CREATE_USN_JOURNAL = 0x000900E7,
              FSCTL_READ_FILE_USN_DATA = 0x000900EB, FSCTL_QUERY_USN_JOURNAL = 0x000900F4,
              FSCTL_DELETE_USN_JOURNAL = 0x000900F8;
constexpr u32 IOCTL_DISK_GET_DRIVE_GEOMETRY = 0x00070000, IOCTL_DISK_GET_PARTITION_INFO = 0x00074004,
              IOCTL_DISK_GET_PARTITION_INFO_EX = 0x00070048, IOCTL_DISK_GET_LENGTH_INFO = 0x0007405C,
              IOCTL_DISK_GET_DRIVE_GEOMETRY_EX = 0x000700A0,
              IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS = 0x00560000,
              IOCTL_STORAGE_GET_DEVICE_NUMBER = 0x002D1080, IOCTL_STORAGE_QUERY_PROPERTY = 0x002D1400;

constexpr u64 kPartitionOffset = 1048576;  // hidden sectors 2048 in the boot sector
constexpr u32 kPartitionNumber = 1;
constexpr i64 kMaxUsnValue = 0x00000FFFFFFF0000ll;

void once_unimplemented(const char* what) {
    static std::mutex mu;
    static std::set<std::string> seen;
    std::lock_guard<std::mutex> g(mu);
    if (seen.insert(what).second) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!DeviceIoControl: %s\n", what);
    }
}

void put16(std::vector<u8>& b, usize o, u16 v) { std::memcpy(b.data() + o, &v, 2); }
void put32(std::vector<u8>& b, usize o, u32 v) { std::memcpy(b.data() + o, &v, 4); }
void put64(std::vector<u8>& b, usize o, u64 v) { std::memcpy(b.data() + o, &v, 8); }

/// GUID bytes from the capsule's volume GUID path "\\?\Volume{...}\".
std::array<u8, 16> volume_guid_bytes(capsule::Vfs& vfs, char letter) {
    std::array<u8, 16> g{};
    auto path = vfs.volume_guid_path(letter);
    if (!path) return g;
    const usize open = path->find('{');
    if (open == std::string::npos) return g;
    std::string hex;
    for (usize i = open + 1; i < path->size() && (*path)[i] != '}'; ++i) {
        if (std::isxdigit(static_cast<unsigned char>((*path)[i]))) hex.push_back((*path)[i]);
    }
    if (hex.size() != 32) return g;
    auto byte = [&](usize i) { return static_cast<u8>(std::stoul(hex.substr(i * 2, 2), nullptr, 16)); };
    // Data1 (LE u32), Data2, Data3 (LE u16), Data4[8].
    const u8 b[16] = {byte(3), byte(2), byte(1), byte(0), byte(5), byte(4), byte(7), byte(6),
                      byte(8), byte(9), byte(10), byte(11), byte(12), byte(13), byte(14), byte(15)};
    std::memcpy(g.data(), b, 16);
    return g;
}

/// A USN_RECORD_V2 from the journal rendered as V2 or V3.
std::vector<u8> render_usn(const u8* v2, u16 version) {
    u32 len = 0;
    u16 nl = 0;
    std::memcpy(&len, v2, 4);
    std::memcpy(&nl, v2 + 56, 2);
    if (version == 2) return std::vector<u8>(v2, v2 + len);
    const u32 len3 = static_cast<u32>((76 + nl + 7) & ~7u);
    std::vector<u8> r(len3, 0);
    put32(r, 0, len3);
    put16(r, 4, 3);
    std::memcpy(r.data() + 8, v2 + 8, 8);     // FILE_ID_128 low half
    std::memcpy(r.data() + 24, v2 + 16, 8);
    std::memcpy(r.data() + 40, v2 + 24, 36);  // Usn .. FileNameLength
    put16(r, 72, nl);
    put16(r, 74, 76);
    std::memcpy(r.data() + 76, v2 + 60, nl);
    return r;
}

std::vector<u8> enum_record(const ntfs_view::EnumRecord& e, u16 version) {
    const u32 nl = static_cast<u32>(e.name.size() * 2);
    if (version == 2) {
        const u32 len = (60 + nl + 7) & ~7u;
        std::vector<u8> r(len, 0);
        put32(r, 0, len);
        put16(r, 4, 2);
        put64(r, 8, e.frn);
        put64(r, 16, e.parent_frn);
        put64(r, 24, static_cast<u64>(e.usn));
        put32(r, 48, e.security_id);
        put32(r, 52, e.attributes);
        put16(r, 56, static_cast<u16>(nl));
        put16(r, 58, 60);
        std::memcpy(r.data() + 60, e.name.data(), nl);
        return r;
    }
    const u32 len = (76 + nl + 7) & ~7u;
    std::vector<u8> r(len, 0);
    put32(r, 0, len);
    put16(r, 4, 3);
    put64(r, 8, e.frn);
    put64(r, 24, e.parent_frn);
    put64(r, 40, static_cast<u64>(e.usn));
    put32(r, 64, e.security_id);
    put32(r, 68, e.attributes);
    put16(r, 72, static_cast<u16>(nl));
    put16(r, 74, 76);
    std::memcpy(r.data() + 76, e.name.data(), nl);
    return r;
}

/// The Min/MaxMajorVersion rule shared by READ_USN_JOURNAL_DATA_V1,
/// MFT_ENUM_DATA_V1 and READ_FILE_USN_DATA (usn2 probe): V3 when the
/// maximum allows it, V2 otherwise; an empty or V4-only range is invalid.
std::optional<u16> pick_version(u16 min, u16 max) {
    if (max < 2 || min > max || min > 3) return std::nullopt;
    return max >= 3 ? 3 : 2;
}

}  // namespace

struct FileManager::VolumeHandleState {
    char letter = 0;
    u32 access = 0;              // generic rights mapped
    bool fs_handle = false;      // opened the filesystem (any data access)
    bool dasd = false;           // FSCTL_ALLOW_EXTENDED_DASD_IO
    u64 position = 0;
    capsule::ShareToken share_token = 0;
    capsule::HostFileSystem* host = nullptr;
    std::shared_ptr<NtfsVolume> ntfs;
    std::mutex mutex;
};

std::shared_ptr<FileManager::VolumeHandleState> FileManager::volume_state(Handle handle) const {
    std::lock_guard<std::mutex> g(m_volume_mutex);
    auto it = m_volume_states.find(handle);
    return it == m_volume_states.end() ? nullptr : it->second;
}

void FileManager::close_volume_state(Handle handle) {
    std::shared_ptr<VolumeHandleState> st;
    {
        std::lock_guard<std::mutex> g(m_volume_mutex);
        auto it = m_volume_states.find(handle);
        if (it == m_volume_states.end()) return;
        st = it->second;
        m_volume_states.erase(it);
    }
    capsule::share_access_release(st->share_token);
    // A thread blocked in FSCTL_READ_USN_JOURNAL on this handle returns.
    if (st->ntfs) st->ntfs->store().wake_waiters();
}

Handle FileManager::open_volume_device(std::string_view path, char letter, u32 desired_access,
                                       u32 share_mode, u32 flags_and_attrs,
                                       u32 creation_disposition) {
    auto resolved = m_vfs.resolve_components(std::string(1, letter) + ":\\");
    capsule::IFileSystem* fs = resolved.is_ok() ? resolved.value().first : nullptr;
    capsule::HostFileSystem* host = fs ? fs->as_host_filesystem() : nullptr;
    const bool ntfs = host && host->ntfs_store();
    auto state = std::make_shared<VolumeHandleState>();
    state->letter = letter;
    state->access = map_generic(desired_access);
    // Only READ_ATTRIBUTES, SYNCHRONIZE and READ_CONTROL open the device
    // without the filesystem (access probe: such handles fail every FSCTL
    // with ERROR_INVALID_FUNCTION and every read with ERROR_ACCESS_DENIED).
    state->fs_handle = (state->access & ~(kReadAttributes | kSynchronize | kReadControl)) != 0;
    if (ntfs) {
        if (state->fs_handle && (m_elevation == nullptr || !m_elevation->is_elevated())) {
            // The system volume admits data access only to administrators
            // (access_system probe: filtered token -> ERROR_ACCESS_DENIED).
            set_last_error(error_codes::ERROR_ACCESS_DENIED);
            return INVALID_HANDLE;
        }
        if (creation_disposition == TRUNCATE_EXISTING || creation_disposition < CREATE_NEW ||
            creation_disposition > TRUNCATE_EXISTING) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            return INVALID_HANDLE;
        }
        if (state->fs_handle && (creation_disposition == CREATE_NEW || creation_disposition == CREATE_ALWAYS)) {
            set_last_error(error_codes::ERROR_ACCESS_DENIED);
            return INVALID_HANDLE;
        }
        if (state->fs_handle) {
            const u32 bits = ((state->access & (kReadData | kExecute)) ? capsule::share_bits::Read : 0u) |
                             ((state->access & (kWriteData | kAppendData)) ? capsule::share_bits::Write : 0u) |
                             ((state->access & kDelete) ? capsule::share_bits::Delete : 0u);
            if (bits) {
                auto token = capsule::share_access_acquire(host->ntfs_store()->root_dev(),
                                                           0xFFFFFF0000000000ull | static_cast<u8>(letter), bits,
                                                           share_mode & capsule::share_bits::All);
                if (!token) {
                    set_last_error(error_codes::ERROR_SHARING_VIOLATION);
                    return INVALID_HANDLE;
                }
                state->share_token = *token;
            }
        }
        state->host = host;
        state->ntfs = NtfsVolume::for_filesystem(host);
    } else if (creation_disposition != OPEN_EXISTING && creation_disposition != OPEN_ALWAYS) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE;
    }
    auto* object = new std::string(std::string("vol:") +
                                   static_cast<char>(std::tolower(static_cast<unsigned char>(letter))));
    const Handle handle = m_handles.allocate(HandleType::Device, object, 0, desired_access);
    if (handle == NULL_HANDLE || handle == INVALID_HANDLE) {
        delete object;
        capsule::share_access_release(state->share_token);
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE;
    }
    {
        std::lock_guard<std::mutex> g(m_volume_mutex);
        m_volume_states[handle] = state;
    }
    // FILE_FLAG_OVERLAPPED: DeviceIoControl with an OVERLAPPED pends a
    // request that has to wait (FSCTL_READ_USN_JOURNAL) instead of blocking.
    constexpr u32 kFileFlagOverlapped = 0x40000000u;
    if ((flags_and_attrs & kFileFlagOverlapped) != 0) {
        std::lock_guard<std::mutex> lock(m_file_path_mutex);
        m_overlapped_file_handles.insert(handle);
    }
    VITREO_TRACE("[device] CreateFile('%.*s') -> volume '%c:' handle=0x%x ntfs=%d fs=%d\n",
                 static_cast<int>(path.size()), path.data(), letter, handle, ntfs ? 1 : 0,
                 state->fs_handle ? 1 : 0);
    set_last_error(ntfs && state->fs_handle && creation_disposition == OPEN_ALWAYS
                       ? error_codes::ERROR_ALREADY_EXISTS : error_codes::ERROR_SUCCESS);
    return handle;
}

std::optional<u64> FileManager::volume_seek(Handle handle, i64 offset, u32 move_method) {
    auto st = volume_state(handle);
    if (!st) return std::nullopt;
    std::lock_guard<std::mutex> g(st->mutex);
    i64 target = 0;
    if (move_method == FILE_BEGIN) target = offset;
    else if (move_method == FILE_CURRENT) target = static_cast<i64>(st->position) + offset;
    else {
        // A volume has no end the file pointer can be set from (alignment probe).
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return std::nullopt;
    }
    if (target < 0) {
        set_last_error(error_codes::ERROR_NEGATIVE_SEEK);
        return std::nullopt;
    }
    if (st->ntfs && (target % 512) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return std::nullopt;
    }
    st->position = static_cast<u64>(target);
    return st->position;
}

bool FileManager::volume_write(Handle handle) {
    auto st = volume_state(handle);
    if (st && !(st->access & (kWriteData | kAppendData))) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return false;
    }
    once_unimplemented("WriteFile on a raw capsule volume (the NTFS view is read-only)");
    set_last_error(error_codes::ERROR_WRITE_PROTECT);
    return false;
}

bool FileManager::read_volume_at(Handle handle, GuestAddr buffer_addr,
                                 u32 bytes_to_read, GuestAddr bytes_read_addr,
                                 u64 offset, u32* bytes_read_out) {
    if (bytes_read_out) *bytes_read_out = 0;
    if (!m_memory) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return false;
    }
    if (m_handles.get_type(handle) != HandleType::Device) return false;
    const auto* device = static_cast<const std::string*>(m_handles.get(handle, HandleType::Device));
    if (device == nullptr || device->size() != 5 || device->compare(0, 4, "vol:") != 0) return false;
    const char letter = (*device)[4];
    auto st = volume_state(handle);
    // offset == UINT64_MAX: the synchronous file pointer.
    const bool use_position = offset == ~0ull;
    if (st && st->ntfs) {
        std::lock_guard<std::mutex> g(st->mutex);
        if (!(st->access & kReadData)) {
            set_last_error(error_codes::ERROR_ACCESS_DENIED);
            return false;
        }
        const u64 at = use_position ? st->position : offset;
        // Volume I/O is always unbuffered: sector-multiple lengths and
        // offsets, aligned buffers (alignment probe, with and without
        // FILE_FLAG_NO_BUFFERING).
        if ((bytes_to_read % 512) != 0 || (at % 512) != 0 || (buffer_addr & 1) != 0) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            return false;
        }
        const u64 limit = st->dasd ? st->ntfs->partition_length() : st->ntfs->number_sectors() * 512;
        u32 n = bytes_to_read;
        // A read that does not fit before the end returns nothing
        // (read_crossing_end / read_at_length / read_past_end: TRUE, 0 bytes).
        if (at >= limit || at + bytes_to_read > limit) n = 0;
        if (n) {
            std::vector<u8> buf(n);
            st->ntfs->read(at, buf);
            if (m_memory->write_bytes(buffer_addr, buf.data(), n).is_err()) {
                set_last_error(error_codes::ERROR_NOACCESS);
                return false;
            }
        }
        if (use_position) st->position += n;
        if (bytes_read_addr) (void)m_memory->write_u32(bytes_read_addr, n);
        if (bytes_read_out) *bytes_read_out = n;
        VITREO_TRACE("[device] volume %c: ReadFile offset=%llu req=%u got=%u\n", letter,
                     static_cast<unsigned long long>(at), bytes_to_read, n);
        return true;
    }
    const std::string root = std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(letter)))) + ":\\";
    auto resolved = m_vfs.resolve_components(root);
    if (resolved.is_err() || resolved.value().first == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return false;
    }
    capsule::IFileSystem* fs = resolved.value().first;
    if (bytes_to_read == 0) {
        if (bytes_read_addr != 0) (void)m_memory->write_u32(bytes_read_addr, 0);
        return true;
    }
    u64 at = offset;
    if (use_position) at = st ? st->position : 0;
    std::vector<u8> host_buf(bytes_to_read);
    auto result = fs->read_volume(at, std::span<u8>(host_buf));
    if (result.is_err()) {
        set_last_error(result.error() == capsule::VfsError::NotSupported
                           ? error_codes::ERROR_INVALID_FUNCTION
                           : error_codes::ERROR_READ_FAULT);
        return false;
    }
    const usize n = result.value();
    if (n > 0 && m_memory->write_bytes(buffer_addr, host_buf.data(), n).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        return false;
    }
    if (use_position && st) {
        std::lock_guard<std::mutex> g(st->mutex);
        st->position += n;
    }
    if (bytes_read_addr != 0) (void)m_memory->write_u32(bytes_read_addr, static_cast<u32>(n));
    if (bytes_read_out) *bytes_read_out = static_cast<u32>(n);
    return true;
}

// ---------------------------------------------------------------------------
// Control codes
// ---------------------------------------------------------------------------

namespace {

struct Io {
    GuestMemory& mem;
    GuestAddr in;
    u32 in_size;
    GuestAddr out;
    u32 out_size;
    u32& returned;
    std::vector<u8> read_in(u32 n) const {
        std::vector<u8> b(n, 0);
        if (n && in && mem.read_bytes(in, b.data(), n).is_err()) b.clear();
        return b;
    }
    bool write(const std::vector<u8>& b, usize n) {
        if (n && (out == 0 || mem.write_bytes(out, b.data(), n).is_err())) {
            set_last_error(error_codes::ERROR_NOACCESS);
            return false;
        }
        returned = static_cast<u32>(n);
        return true;
    }
    bool fail(u32 err) { set_last_error(err); return false; }
};

u64 rd64(const std::vector<u8>& b, usize o) { u64 v = 0; std::memcpy(&v, b.data() + o, 8); return v; }
u32 rd32(const std::vector<u8>& b, usize o) { u32 v = 0; std::memcpy(&v, b.data() + o, 4); return v; }
u16 rd16(const std::vector<u8>& b, usize o) { u16 v = 0; std::memcpy(&v, b.data() + o, 2); return v; }

bool query_usn(ns::NtfsStore& store, Io& io) {
    if (io.out_size < 56) return io.fail(error_codes::ERROR_INVALID_USER_BUFFER);
    const ns::JournalInfo j = store.journal();
    if (!j.active) return io.fail(kErrorJournalNotActive);
    std::vector<u8> b(80, 0);
    put64(b, 0, j.id);
    put64(b, 8, static_cast<u64>(j.first));
    put64(b, 16, static_cast<u64>(j.next));
    put64(b, 24, static_cast<u64>(j.lowest));
    put64(b, 32, static_cast<u64>(kMaxUsnValue));
    put64(b, 40, j.max_size);
    put64(b, 48, j.delta);
    // Records V2 and V3; range tracking (V4) is not provided.
    put16(b, 56, 2);
    put16(b, 58, 3);
    const usize n = io.out_size >= 80 ? 80 : io.out_size >= 64 ? 64 : io.out_size >= 60 ? 60 : 56;
    return io.write(b, n);
}

bool read_usn(ns::NtfsStore& store, Io& io) {
    if (io.in_size < 40) return io.fail(error_codes::ERROR_INVALID_USER_BUFFER);
    const std::vector<u8> in = io.read_in(std::min<u32>(io.in_size, 48));
    if (in.empty()) return io.fail(error_codes::ERROR_NOACCESS);
    i64 start = static_cast<i64>(rd64(in, 0));
    const u32 mask = rd32(in, 8);
    const bool only_close = rd32(in, 12) != 0;
    const u64 bytes_to_wait = rd64(in, 24);
    const u64 id = rd64(in, 32);
    u16 version = 2;
    if (io.in_size >= 48) {
        auto v = pick_version(rd16(in, 40), rd16(in, 42));
        if (!v) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
        version = *v;
    }
    ns::JournalInfo j = store.journal();
    if (!j.active) return io.fail(kErrorJournalNotActive);
    if (id != j.id || start < 0 || (start % 8) != 0) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
    if (io.out_size < 8) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
    if (start == 0) start = j.first;
    if (start < j.first) return io.fail(kErrorJournalEntryDeleted);
    for (;;) {
        j = store.journal();
        if (!j.active) return io.fail(kErrorJournalNotActive);
        std::vector<u8> out(8, 0);
        i64 pos = start;
        i64 next_out = std::max(start, j.next);
        bool matched = false;
        bool full = false;
        std::vector<u8> page(4096);
        while (pos < j.next && !full) {
            const i64 page_start = pos & ~i64{4095};
            store.read_journal(page_start, page);
            usize off = static_cast<usize>(pos - page_start);
            while (off + 60 <= 4096 && page_start + static_cast<i64>(off) < j.next) {
                u32 len = 0;
                std::memcpy(&len, page.data() + off, 4);
                if (len == 0) break;  // the rest of the page is padding
                if (len < 60 || off + len > 4096) break;
                const i64 usn = page_start + static_cast<i64>(off);
                u32 reason = 0;
                std::memcpy(&reason, page.data() + off + 40, 4);
                if ((reason & mask) && (!only_close || (reason & ns::usn_reason::Close))) {
                    const std::vector<u8> rec = render_usn(page.data() + off, version);
                    if (out.size() + rec.size() > io.out_size) {
                        next_out = usn;
                        full = true;
                        break;
                    }
                    out.insert(out.end(), rec.begin(), rec.end());
                    matched = true;
                }
                off += len;
            }
            if (!full) pos = page_start + 4096;
        }
        if (!full) next_out = std::max(start, j.next);
        if (matched || full || bytes_to_wait == 0) {
            put64(out, 0, static_cast<u64>(next_out));
            return io.write(out, out.size());
        }
        // BytesToWaitFor: block until a matching record exists. Timeout
        // did not bound the wait on Windows (usn2 probe), so neither here.
        // An overlapped caller's first attempt does not wait: it pends.
        if (FileManager::t_io_no_wait) {
            FileManager::t_io_would_block = true;
            return false;
        }
        start = std::max(start, j.next);
        (void)store.wait_for_growth(j.next, -1);
        if (!store.journal().active) return io.fail(kErrorJournalNotActive);
        if (store.journal().next <= j.next) {
            // Woken without new records: the handle was closed.
            return io.fail(error_codes::ERROR_OPERATION_ABORTED);
        }
    }
}

bool enum_usn(NtfsVolume& vol, Io& io) {
    if (io.in_size < 24) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
    const std::vector<u8> in = io.read_in(std::min<u32>(io.in_size, 32));
    if (in.empty()) return io.fail(error_codes::ERROR_NOACCESS);
    const u64 start = rd64(in, 0) & ns::kRecordMask;
    const i64 low = static_cast<i64>(rd64(in, 8));
    const i64 high = static_cast<i64>(rd64(in, 16));
    u16 version = 2;
    if (io.in_size >= 32) {
        auto v = pick_version(rd16(in, 24), rd16(in, 26));
        if (!v) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
        version = *v;
    }
    if (io.out_size < 8) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
    if (low > high) return io.fail(error_codes::ERROR_HANDLE_EOF);
    std::vector<u8> out(8, 0);
    u64 cursor = start;
    bool any = false;
    for (;;) {
        auto e = vol.next_enum(cursor, low, high);
        if (!e) break;
        any = true;
        const std::vector<u8> rec = enum_record(*e, version);
        if (out.size() + rec.size() > io.out_size) break;
        out.insert(out.end(), rec.begin(), rec.end());
        cursor = (e->frn & ns::kRecordMask) + 1;
    }
    if (!any) return io.fail(error_codes::ERROR_HANDLE_EOF);
    put64(out, 0, cursor);
    return io.write(out, out.size());
}

bool volume_data(NtfsVolume& vol, Io& io) {
    if (io.out_size < 96) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
    vol.sync();
    const ns::Layout& L = vol.layout();
    const u64 mft_bytes = vol.mft_records() * ns::kRecordBytes;
    std::vector<u8> b(128, 0);
    put64(b, 0, vol.store().serial64());
    put64(b, 8, vol.number_sectors());
    put64(b, 16, L.total_clusters);
    put64(b, 24, vol.free_clusters());
    put64(b, 32, 0);                                // TotalReserved
    put32(b, 40, 512);
    put32(b, 44, ns::kClusterBytes);
    put32(b, 48, ns::kRecordBytes);
    put32(b, 52, 0);                                // records are smaller than a cluster
    put64(b, 56, mft_bytes);
    put64(b, 64, L.mft_lcn);
    put64(b, 72, L.mftmirr_lcn);
    put64(b, 80, L.mft_lcn + mft_bytes / ns::kClusterBytes);
    put64(b, 88, L.mft_zone_end);
    // NTFS_EXTENDED_VOLUME_DATA, filled in whole ULONGs once ByteCount and
    // the version fit (volume_data probe: 104 -> 8, 112 -> 16, 127 -> 28).
    usize n = 96;
    if (io.out_size >= 104) {
        const usize ext = std::min<usize>(32, (io.out_size - 96) & ~usize{3});
        put32(b, 96, static_cast<u32>(ext));
        put16(b, 100, 3);
        put16(b, 102, 1);
        put32(b, 104, 4096);                        // BytesPerPhysicalSector
        put16(b, 108, 2);                           // LFS 2.0
        put16(b, 110, 0);
        // No TRIM: the four trim limits stay 0.
        n = 96 + ext;
    }
    return io.write(b, n);
}

bool file_record(NtfsVolume& vol, Io& io) {
    if (io.in_size < 8) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
    const std::vector<u8> in = io.read_in(8);
    if (in.empty()) return io.fail(error_codes::ERROR_NOACCESS);
    if (io.out_size < 14) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
    u64 got = 0;
    auto rec = vol.file_record(rd64(in, 0) & ns::kRecordMask, got);
    if (!rec) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
    std::vector<u8> b(12 + rec->size(), 0);
    put64(b, 0, got);                               // the record number, no sequence
    put32(b, 8, static_cast<u32>(rec->size()));
    std::memcpy(b.data() + 12, rec->data(), rec->size());
    if (io.out_size < b.size()) {
        if (!io.write(b, io.out_size)) return false;
        return io.fail(error_codes::ERROR_MORE_DATA);
    }
    return io.write(b, b.size());
}

bool volume_bitmap(NtfsVolume& vol, Io& io) {
    if (io.in_size < 8) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
    const std::vector<u8> in = io.read_in(8);
    if (in.empty()) return io.fail(error_codes::ERROR_NOACCESS);
    const i64 req = static_cast<i64>(rd64(in, 0));
    const u64 total = vol.total_clusters();
    if (req < 0 || static_cast<u64>(req) >= total) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
    if (io.out_size < 24) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
    const u64 start = static_cast<u64>(req) & ~u64{7};
    const u64 count = total - start;
    const u64 bytes = (count + 7) / 8;
    const u64 room = io.out_size - 16;
    const u64 take = std::min(bytes, room);
    std::vector<u8> bits = vol.bitmap(start, std::min(count, take * 8));
    std::vector<u8> b(16 + take, 0);
    put64(b, 0, start);
    put64(b, 8, count);
    std::memcpy(b.data() + 16, bits.data(), std::min<usize>(bits.size(), take));
    if (!io.write(b, b.size())) return false;
    if (take < bytes) return io.fail(error_codes::ERROR_MORE_DATA);
    return true;
}

}  // namespace

std::optional<bool> FileManager::ntfs_volume_control(Handle handle, u32 code, GuestAddr input,
                                                     u32 input_size, GuestAddr output,
                                                     u32 output_size, u32& returned) {
    auto st = volume_state(handle);
    if (!st || !st->ntfs || m_memory == nullptr) return std::nullopt;
    Io io{*m_memory, input, input_size, output, output_size, returned};
    NtfsVolume& vol = *st->ntfs;
    const bool fsctl = (code >> 16) == 0x0009;
    if (fsctl && !st->fs_handle) return io.fail(error_codes::ERROR_INVALID_FUNCTION);
    const bool elevated = m_elevation != nullptr && m_elevation->is_elevated();
    (void)elevated;
    switch (code) {
    case FSCTL_IS_VOLUME_MOUNTED: returned = 0; return true;
    case FSCTL_LOCK_VOLUME:
        // The system volume always has open files (bigvol: lock C: fails).
        return io.fail(error_codes::ERROR_ACCESS_DENIED);
    case FSCTL_UNLOCK_VOLUME: return io.fail(error_codes::ERROR_NOT_LOCKED);
    case FSCTL_DISMOUNT_VOLUME:
        once_unimplemented("FSCTL_DISMOUNT_VOLUME on a capsule system volume");
        return io.fail(error_codes::ERROR_ACCESS_DENIED);
    case FSCTL_ALLOW_EXTENDED_DASD_IO: {
        std::lock_guard<std::mutex> g(st->mutex);
        st->dasd = true;
        returned = 0;
        return true;
    }
    case FSCTL_GET_NTFS_VOLUME_DATA: return volume_data(vol, io);
    case FSCTL_GET_NTFS_FILE_RECORD: return file_record(vol, io);
    case FSCTL_GET_VOLUME_BITMAP: return volume_bitmap(vol, io);
    case FSCTL_GET_RETRIEVAL_POINTERS: return io.fail(error_codes::ERROR_HANDLE_EOF);
    case FSCTL_QUERY_USN_JOURNAL: return query_usn(vol.store(), io);
    case FSCTL_READ_USN_JOURNAL: return read_usn(vol.store(), io);
    case FSCTL_ENUM_USN_DATA: return enum_usn(vol, io);
    case FSCTL_READ_FILE_USN_DATA: return io.fail(error_codes::ERROR_INVALID_PARAMETER);
    case FSCTL_CREATE_USN_JOURNAL: {
        if (input_size < 16) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
        const auto in = io.read_in(16);
        const u32 err = vol.store().create_journal(rd64(in, 0), rd64(in, 8));
        if (err) return io.fail(err);
        returned = 0;
        return true;
    }
    case FSCTL_DELETE_USN_JOURNAL: {
        if (input_size < 12) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
        const auto in = io.read_in(12);
        const u32 err = vol.store().delete_journal(rd64(in, 0), rd32(in, 8));
        if (err) return io.fail(err);
        returned = 0;
        return true;
    }
    case IOCTL_DISK_GET_DRIVE_GEOMETRY:
    case IOCTL_DISK_GET_DRIVE_GEOMETRY_EX: {
        // The disk as this volume's sectors see it: 512-byte logical sectors
        // (the NTFS image's BytesPerSector; 4096-byte physical sectors are in
        // NTFS_EXTENDED_VOLUME_DATA), in the fixed-disk translation
        // 255 heads x 63 sectors (geometry probe: media 12, 255, 63, 512).
        const bool ex = code == IOCTL_DISK_GET_DRIVE_GEOMETRY_EX;
        if (output_size < (ex ? 32u : 24u)) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        const u64 disk_bytes = std::max<u64>(platform::host_hardware().disk.size_bytes,
                                             kPartitionOffset + vol.partition_length());
        std::vector<u8> b(112, 0);
        put64(b, 0, disk_bytes / (255ull * 63 * 512));
        put32(b, 8, 12);       // FixedMedia
        put32(b, 12, 255);
        put32(b, 16, 63);
        put32(b, 20, 512);
        if (!ex) return io.write(b, 24);
        put64(b, 24, disk_bytes);
        // DISK_PARTITION_INFO (GPT: the disk GUID) and DISK_DETECTION_INFO.
        put32(b, 32, 24);
        put32(b, 36, 1);
        const auto guid = volume_guid_bytes(m_vfs, st->letter);
        std::memcpy(b.data() + 40, guid.data(), 16);
        put32(b, 56, 56);
        return io.write(b, std::min<usize>(output_size, b.size()));
    }
    case IOCTL_DISK_GET_LENGTH_INFO: {
        if (!(st->access & kReadData)) return io.fail(error_codes::ERROR_ACCESS_DENIED);
        if (output_size < 8) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        std::vector<u8> b(8);
        put64(b, 0, vol.partition_length());
        return io.write(b, 8);
    }
    case IOCTL_DISK_GET_PARTITION_INFO:
        if (!(st->access & kReadData)) return io.fail(error_codes::ERROR_ACCESS_DENIED);
        // GPT partitions have no PARTITION_INFORMATION (C: on winoracle).
        return io.fail(error_codes::ERROR_INVALID_FUNCTION);
    case IOCTL_DISK_GET_PARTITION_INFO_EX: {
        if (output_size < 144) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        std::vector<u8> b(144, 0);
        put32(b, 0, 1);                              // PARTITION_STYLE_GPT
        put64(b, 8, kPartitionOffset);
        put64(b, 16, vol.partition_length());
        put32(b, 24, kPartitionNumber);
        // PARTITION_BASIC_DATA_GUID ebd0a0a2-b9e5-4433-87c0-68b6b72699c7.
        const u8 basic[16] = {0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                              0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7};
        std::memcpy(b.data() + 32, basic, 16);
        const auto id = volume_guid_bytes(m_vfs, st->letter);
        std::memcpy(b.data() + 48, id.data(), 16);
        const char16_t name[] = u"Basic data partition";
        std::memcpy(b.data() + 72, name, sizeof(name) - 2);
        return io.write(b, 144);
    }
    case IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS: {
        if (output_size < 32) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
        std::vector<u8> b(32, 0);
        put32(b, 0, 1);
        put32(b, 8, 0);                              // PhysicalDrive0
        put64(b, 16, kPartitionOffset);
        put64(b, 24, vol.partition_length());
        return io.write(b, 32);
    }
    case IOCTL_STORAGE_GET_DEVICE_NUMBER: {
        if (output_size < 12) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        std::vector<u8> b(12, 0);
        put32(b, 0, 7);                              // FILE_DEVICE_DISK
        put32(b, 4, 0);
        put32(b, 8, kPartitionNumber);
        return io.write(b, 12);
    }
    case IOCTL_STORAGE_QUERY_PROPERTY: {
        // The volume reports its disk's device descriptor (layout probe).
        if (input_size >= 4) {
            const auto in = io.read_in(4);
            if (!in.empty() && rd32(in, 0) == 0) {
                return disk_query_property(platform::host_hardware().disk, input, input_size,
                                           output, output_size, returned);
            }
        }
        return std::nullopt;
    }
    default:
        return std::nullopt;
    }
}

std::optional<bool> FileManager::ntfs_file_control(Handle handle, u32 code, GuestAddr input,
                                                   u32 input_size, GuestAddr output,
                                                   u32 output_size, u32& returned) {
    if ((code >> 16) != 0x0009 || m_memory == nullptr) return std::nullopt;
    switch (code) {
    case FSCTL_GET_RETRIEVAL_POINTERS: case FSCTL_READ_FILE_USN_DATA: case FSCTL_QUERY_USN_JOURNAL:
    case FSCTL_READ_USN_JOURNAL: case FSCTL_ENUM_USN_DATA: case FSCTL_GET_NTFS_VOLUME_DATA:
    case FSCTL_GET_NTFS_FILE_RECORD: break;
    default: return std::nullopt;
    }
    const std::string path = path_for_handle(handle);
    if (path.size() < 2 || path[1] != ':') return std::nullopt;
    auto resolved = m_vfs.resolve_components(std::string(1, path[0]) + ":\\");
    capsule::IFileSystem* fs = resolved.is_ok() ? resolved.value().first : nullptr;
    capsule::HostFileSystem* host = fs ? fs->as_host_filesystem() : nullptr;
    if (!host || !host->ntfs_store()) return std::nullopt;
    auto vol = NtfsVolume::for_filesystem(host);
    if (!vol) return std::nullopt;
    Io io{*m_memory, input, input_size, output, output_size, returned};
    const bool elevated = m_elevation != nullptr && m_elevation->is_elevated();
    auto info = m_vfs.stat_handle(vfs_handle_for(handle));
    if (info.is_err()) return io.fail(error_codes::ERROR_INVALID_HANDLE);
    const u64 frn = info.value().file_id;
    switch (code) {
    case FSCTL_QUERY_USN_JOURNAL: return query_usn(vol->store(), io);
    case FSCTL_GET_NTFS_VOLUME_DATA: return volume_data(*vol, io);
    case FSCTL_READ_USN_JOURNAL:
    case FSCTL_ENUM_USN_DATA:
    case FSCTL_GET_NTFS_FILE_RECORD:
        // Through a file handle these need an administrator (root-dir
        // handle under the filtered token: ERROR_ACCESS_DENIED).
        if (!elevated) return io.fail(error_codes::ERROR_ACCESS_DENIED);
        if (code == FSCTL_READ_USN_JOURNAL) return read_usn(vol->store(), io);
        if (code == FSCTL_ENUM_USN_DATA) return enum_usn(*vol, io);
        return file_record(*vol, io);
    case FSCTL_GET_RETRIEVAL_POINTERS: {
        if (input_size < 8) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
        const auto in = io.read_in(8);
        const i64 vcn = static_cast<i64>(rd64(in, 0));
        auto run = vol->retrieval(frn);
        if (!run || vcn < 0 || static_cast<u64>(vcn) >= run->second) return io.fail(error_codes::ERROR_HANDLE_EOF);
        if (output_size < 32) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        std::vector<u8> b(32, 0);
        put32(b, 0, 1);
        put64(b, 8, static_cast<u64>(vcn));
        put64(b, 16, run->second);
        put64(b, 24, run->first + static_cast<u64>(vcn));
        return io.write(b, 32);
    }
    case FSCTL_READ_FILE_USN_DATA: {
        u16 version = 2;
        if (input_size >= 4) {
            const auto in = io.read_in(4);
            auto v = pick_version(rd16(in, 0), rd16(in, 2));
            if (!v) return io.fail(error_codes::ERROR_INVALID_PARAMETER);
            version = *v;
        }
        auto e = vol->file_usn(frn);
        if (!e) return io.fail(error_codes::ERROR_FILE_NOT_FOUND);
        const std::vector<u8> rec = enum_record(*e, version);
        if (output_size < rec.size()) return io.fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
        return io.write(rec, rec.size());
    }
    default:
        return std::nullopt;
    }
}

} // namespace vitreo::winapi::ntdll
