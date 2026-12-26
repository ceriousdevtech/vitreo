/// @file nt_query_attributes_file.cpp
/// @brief ntdll!NtQueryAttributesFile and ntdll!NtQueryFullAttributesFile.
///
/// Learn (ZwQueryFullAttributesFile) documents the prototype and
/// FILE_NETWORK_OPEN_INFORMATION; NtQueryAttributesFile is the same call
/// returning FILE_BASIC_INFORMATION. Every status below is measured by
/// tools/oracle_probe/nt_query_attributes_file_probe (Windows 11 10.0.26200,
/// x64 and WoW64 recordings agree on every status):
///  * a NULL or unwritable information buffer is STATUS_ACCESS_VIOLATION;
///  * a NULL OBJECT_ATTRIBUTES, a Length that is not the structure's size,
///    or an Attributes bit outside 0x11EC2 is STATUS_INVALID_PARAMETER; an
///    x64 structure that is not 8-byte aligned STATUS_DATATYPE_MISALIGNMENT
///    (nt_create_file_oa_probe attr_bit_NN, qaf_oa_misaligned_4);
///  * a NULL ObjectName is STATUS_OBJECT_PATH_SYNTAX_BAD, an unreadable name
///    buffer STATUS_ACCESS_VIOLATION, an odd byte length
///    STATUS_OBJECT_NAME_INVALID;
///  * with a RootDirectory: a name starting with a backslash is
///    STATUS_INVALID_PARAMETER, a handle that is not open
///    STATUS_INVALID_HANDLE, a root that is a file STATUS_OBJECT_PATH_NOT_FOUND;
///  * without one: a name that does not start with a backslash (empty, or a
///    Win32 "C:\x") is STATUS_OBJECT_PATH_SYNTAX_BAD; "\??\", "\DosDevices\"
///    and "\GLOBAL??\" name the DOS devices; a "\Device\..." path is the
///    drive it is the target of; "\\?\..." is STATUS_OBJECT_NAME_INVALID; an
///    unknown root object is STATUS_OBJECT_NAME_NOT_FOUND and an unknown
///    directory under the root STATUS_OBJECT_PATH_NOT_FOUND;
///  * "\??\" alone is STATUS_OBJECT_NAME_INVALID, "\??\C:" (no backslash)
///    STATUS_INVALID_PARAMETER, an unknown drive STATUS_OBJECT_PATH_NOT_FOUND,
///    a device that is not a file system (NUL, \Device\Null)
///    STATUS_INVALID_INFO_CLASS;
///  * in the file part: a wildcard, a forward slash or a ".." component is
///    STATUS_OBJECT_NAME_INVALID; a "." component is an ordinary (missing)
///    directory name; a missing final component is
///    STATUS_OBJECT_NAME_NOT_FOUND; a missing or non-directory intermediate
///    one STATUS_OBJECT_PATH_NOT_FOUND; a trailing backslash on a file is
///    STATUS_NOT_A_DIRECTORY and on a directory is accepted;
///  * names compare without regard to case whether or not
///    OBJ_CASE_INSENSITIVE is given;
///  * success reports GetFileAttributesEx's attributes, times and size, an
///    AllocationSize of at least the size, and the same times in both forms;
///  * x64 leaves the buffer untouched on failure.
/// Not reproduced: WoW64 writes the buffer on failure as well.

#include "winapi/system/ntdll/nt_query_attributes_file.hpp"

#include <cctype>
#include <utility>

#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/ntdll_system_services.hpp"
#include "winapi/system/ntdll/object/object_attributes.hpp"

namespace vitreo::winapi::inline ntdll {

namespace {

constexpr u32 kStatusSuccess = 0x00000000;
constexpr u32 kStatusInvalidInfoClass = 0xC0000003;
constexpr u32 kStatusAccessViolation = 0xC0000005;
constexpr u32 kStatusInvalidHandle = 0xC0000008;
constexpr u32 kStatusInvalidParameter = 0xC000000D;
constexpr u32 kStatusObjectNameInvalid = 0xC0000033;
constexpr u32 kStatusObjectNameNotFound = 0xC0000034;
constexpr u32 kStatusObjectPathNotFound = 0xC000003A;
constexpr u32 kStatusObjectPathSyntaxBad = 0xC000003B;
constexpr u32 kStatusNotADirectory = 0xC0000103;

constexpr u32 kFileAttributeDirectory = 0x10;
/// The Attributes bits NtOpenFile and NtQueryAttributesFile accept
/// (nt_create_file_oa_probe attr_bit_NN).
constexpr u32 kFileValidAttributes = 0x00011EC2;
constexpr u32 kBasicSize = 40;    // FILE_BASIC_INFORMATION
constexpr u32 kNetworkSize = 56;  // FILE_NETWORK_OPEN_INFORMATION
constexpr u64 kClusterSize = 4096;

NtQueryAttributesFileHost& host_slot() {
    static NtQueryAttributesFileHost host;
    return host;
}

bool starts_with_ci(std::string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) return false;
    for (usize i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(text[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

/// Reads OBJECT_ATTRIBUTES into its root handle and UTF-8 name. Returns the
/// status for a structure the service rejects.
u32 read_query_target(Marshaler& m, GuestAddr oa, u64& root, std::string& name) {
    if (oa == 0) return kStatusInvalidParameter;
    const ObjectAttributesPolicy policy{.valid_attributes = kFileValidAttributes,
                                        .check_alignment = true};
    ObjectAttributes attributes;
    if (const u32 st = read_object_attributes(m, oa, policy, attributes); st != kStatusSuccess) {
        return st;
    }
    root = attributes.root;
    if (attributes.object_name == 0) return kStatusObjectPathSyntaxBad;
    std::u16string text;
    // The WoW64 thunk captures the name buffer before the service checks the
    // Length (nt_create_file_oa_probe name_odd_buffer_null).
    if (const u32 st = read_object_name(m, attributes.object_name, policy.fault_status,
                                        !m.cpu_is_64bit(), text);
        st != kStatusSuccess) {
        return st;
    }
    name = text.empty() ? std::string{}
                        : utf16_to_utf8(reinterpret_cast<const u16*>(text.data()),
                                        static_cast<int>(text.size()));
    return kStatusSuccess;
}

/// The status for a file-system path below an existing drive or directory,
/// filling @p out on success. @p base is "C:" or a directory's Win32 path;
/// @p rest is the remainder, starting with a backslash or empty.
u32 query_below(const NtQueryAttributesFileHost& host, const std::string& base,
                std::string_view rest, NtFileAttributes& out) {
    // Component rules first: they do not depend on what exists.
    bool trailing_separator = false;
    std::string walked = base;
    std::vector<std::string_view> components;
    usize at = 0;
    while (at < rest.size()) {
        // `rest` starts each component with one backslash.
        ++at;
        const usize end = rest.find('\\', at);
        const std::string_view part =
            rest.substr(at, end == std::string_view::npos ? rest.size() - at : end - at);
        if (part.empty()) {
            // Only a final empty component (a trailing backslash) is a name.
            if (end != std::string_view::npos) return kStatusObjectNameInvalid;
            trailing_separator = true;
            break;
        }
        if (part.find_first_of("*?<>\"|/") != std::string_view::npos || part == "..") {
            return kStatusObjectNameInvalid;
        }
        components.push_back(part);
        at = end == std::string_view::npos ? rest.size() : end;
    }

    std::optional<NtFileAttributes> found =
        host.attributes(components.empty() ? base + "\\" : base);
    if (components.empty()) {
        if (!found) return kStatusObjectPathNotFound;
        out = *found;
        return kStatusSuccess;
    }
    for (usize i = 0; i < components.size(); ++i) {
        walked += '\\';
        walked.append(components[i]);
        // "." is an ordinary name to the object manager, and no file or
        // directory has it; the host file system would resolve it.
        found = components[i] == "." ? std::nullopt : host.attributes(walked);
        const bool last = i + 1 == components.size();
        if (!found) return last ? kStatusObjectNameNotFound : kStatusObjectPathNotFound;
        if (!last && (found->attributes & kFileAttributeDirectory) == 0) {
            return kStatusObjectPathNotFound;
        }
    }
    if (trailing_separator && (found->attributes & kFileAttributeDirectory) == 0) {
        return kStatusNotADirectory;
    }
    out = *found;
    return kStatusSuccess;
}

u32 resolve(const NtQueryAttributesFileHost& host, u64 root, const std::string& name,
            NtFileAttributes& out) {
    if (!host.attributes) return kStatusObjectPathNotFound;
    if (root != 0) {
        if (!name.empty() && name.front() == '\\') return kStatusInvalidParameter;
        const std::string base = host.handle_path ? host.handle_path(root) : std::string{};
        if (base.empty()) return kStatusInvalidHandle;
        const auto base_info = host.attributes(base);
        if (!base_info || (base_info->attributes & kFileAttributeDirectory) == 0) {
            return kStatusObjectPathNotFound;
        }
        std::string trimmed = base;
        while (trimmed.size() > 2 && trimmed.back() == '\\') trimmed.pop_back();
        return query_below(host, trimmed, "\\" + name, out);
    }
    if (name.empty() || name.front() != '\\') return kStatusObjectPathSyntaxBad;
    if (name.size() >= 2 && name[1] == '\\') return kStatusObjectNameInvalid;

    std::string dos;  // "C:\..." once the DOS-device prefix is removed
    for (const std::string_view prefix : {"\\??\\", "\\DosDevices\\", "\\GLOBAL??\\"}) {
        if (starts_with_ci(name, prefix)) {
            dos = name.substr(prefix.size());
            if (dos.empty()) return kStatusObjectNameInvalid;
            break;
        }
    }
    if (dos.empty()) {
        if (starts_with_ci(name, "\\Device\\")) {
            if (starts_with_ci(name, "\\Device\\Null")) return kStatusInvalidInfoClass;
            const auto win32 = host.device_to_win32 ? host.device_to_win32(name)
                                                    : std::nullopt;
            if (!win32) return kStatusObjectPathNotFound;
            dos = *win32;
        } else {
            // Some other object: a name directly under the root that does not
            // exist, or a path below a directory that does not.
            return name.find('\\', 1) == std::string::npos ? kStatusObjectNameNotFound
                                                           : kStatusObjectPathNotFound;
        }
    }
    // A DOS device name: a drive, or a device that is not a file system.
    const bool drive = dos.size() >= 2 && dos[1] == ':' &&
                       std::isalpha(static_cast<unsigned char>(dos[0])) != 0;
    if (!drive) {
        const usize end = dos.find('\\');
        const std::string device = dos.substr(0, end);
        for (const std::string_view known : {"NUL", "CON", "PRN", "AUX"}) {
            if (device.size() == known.size() && starts_with_ci(device, known)) {
                return kStatusInvalidInfoClass;
            }
        }
        return end == std::string::npos ? kStatusObjectNameNotFound
                                        : kStatusObjectPathNotFound;
    }
    if (dos.size() == 2) return kStatusInvalidParameter;
    if (dos[2] != '\\') return kStatusObjectNameInvalid;
    if (host.drive_exists && !host.drive_exists(dos[0])) return kStatusObjectPathNotFound;
    return query_below(host, dos.substr(0, 2), std::string_view(dos).substr(2), out);
}

void query(Marshaler& m, const NtQueryAttributesFileHost& host, bool full) {
    const GuestAddr oa = m.arg_ptr(0);
    const GuestAddr info = m.arg_ptr(1);
    const u32 size = full ? kNetworkSize : kBasicSize;
    // The buffer is probed for writing before anything is looked up.
    if (info == 0) {
        m.set_return(kStatusAccessViolation);
        return;
    }
    for (u32 i = 0; i < size; i += 8) {
        const auto probe = m.read_u64(info + i);
        if (probe.is_err() || m.write_u64(info + i, probe.value()).is_err()) {
            m.set_return(kStatusAccessViolation);
            return;
        }
    }
    u64 root = 0;
    std::string name;
    u32 status = read_query_target(m, oa, root, name);
    NtFileAttributes found{};
    if (status == kStatusSuccess) status = resolve(host, root, name, found);
    VITREO_TRACE("[ntdll] %s root=0x%llx name='%s' -> 0x%08x\n",
                 full ? "NtQueryFullAttributesFile" : "NtQueryAttributesFile",
                 static_cast<unsigned long long>(root), name.c_str(), status);
    if (status != kStatusSuccess) {
        m.set_return(status);
        return;
    }
    // FILE_BASIC_INFORMATION: four times, FileAttributes, padding.
    // FILE_NETWORK_OPEN_INFORMATION: four times, AllocationSize, EndOfFile,
    // FileAttributes, padding. ChangeTime is the last write.
    (void)m.write_u64(info + 0, found.creation_time);
    (void)m.write_u64(info + 8, found.last_access_time);
    (void)m.write_u64(info + 16, found.last_write_time);
    (void)m.write_u64(info + 24, found.last_write_time);
    if (full) {
        // The size GetFileAttributesEx reports, for a directory too (zero
        // for an ordinary one, not for a volume's root).
        const u64 eof = found.size;
        const u64 allocation = (eof + kClusterSize - 1) / kClusterSize * kClusterSize;
        (void)m.write_u64(info + 32, allocation);
        (void)m.write_u64(info + 40, eof);
        (void)m.write_u32(info + 48, found.attributes);
        (void)m.write_u32(info + 52, 0);
    } else {
        (void)m.write_u32(info + 32, found.attributes);
        (void)m.write_u32(info + 36, 0);
    }
    m.set_return(kStatusSuccess);
}

}  // namespace

void set_query_attributes_file_host(NtQueryAttributesFileHost host) {
    host_slot() = std::move(host);
}

const NtQueryAttributesFileHost& query_attributes_file_host() {
    return host_slot();
}

void query_attributes_file(Marshaler& m, const NtQueryAttributesFileHost& host) {
    query(m, host, /*full=*/false);
}

void query_full_attributes_file(Marshaler& m, const NtQueryAttributesFileHost& host) {
    query(m, host, /*full=*/true);
}

}  // namespace vitreo::winapi::ntdll
