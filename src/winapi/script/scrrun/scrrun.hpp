#pragma once
/// @file scrrun.hpp
/// @brief scrrun.dll, the Microsoft Scripting Runtime: Scripting.Dictionary
/// and Scripting.FileSystemObject with its Drive(s), Folder(s), File(s) and
/// TextStream objects.
///
/// Contract: Microsoft Learn "Scripting Runtime" reference (Dictionary
/// object, FileSystemObject object and their members) and scrrun.dll's type
/// library (DISPIDs, kinds, argument counts:
/// tools/oracle_probe/msi_automation/scrrun_typelib.expected, generated into
/// scrrun_members.inc). Behaviour the reference leaves open (error numbers,
/// TextStream line and column counting, Dictionary key comparison) is
/// measured by tools/oracle_probe/vbscript/scripts/objects.vbs.
///
/// The objects implement IDispatch (late binding). Their dual interfaces'
/// vtable slots past IDispatch are not exposed: QueryInterface for
/// IDictionary / IFileSystem3 / ... answers E_NOINTERFACE.

#include "winapi/script/vbscript/vbs_value.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::scrrun {

using vbscript::ObjectRef;

/// The file system operations the FileSystemObject family performs, each a
/// Win32 call of the process (kernel32 / shell32 / version).
class FsPort {
public:
    virtual ~FsPort() = default;
    struct Entry {
        std::u16string name;
        std::u16string short_name;
        u32 attributes{0};
        u64 size{0};
        u64 created{0}, accessed{0}, written{0};  ///< FILETIME (UTC)
    };
    /// GetLastError after a failed call.
    [[nodiscard]] virtual u32 last_error() = 0;
    virtual std::optional<u32> attributes(const std::u16string& path) = 0;
    virtual bool set_attributes(const std::u16string& path, u32 attributes) = 0;
    /// FindFirstFileW of one path (no wildcards).
    virtual std::optional<Entry> stat(const std::u16string& path) = 0;
    /// FindFirstFileW/FindNextFileW of "<dir>\*" without "." and "..".
    virtual std::vector<Entry> list(const std::u16string& dir) = 0;
    virtual bool create_directory(const std::u16string& path) = 0;
    virtual bool remove_directory(const std::u16string& path) = 0;
    virtual bool delete_file(const std::u16string& path) = 0;
    virtual bool copy_file(const std::u16string& from, const std::u16string& to, bool fail_if_exists) = 0;
    virtual bool move_file(const std::u16string& from, const std::u16string& to) = 0;
    [[nodiscard]] virtual std::u16string full_path(const std::u16string& path) = 0;
    [[nodiscard]] virtual std::u16string short_path(const std::u16string& path) = 0;
    /// CreateFileW; 0 on failure.
    virtual u64 open(const std::u16string& path, u32 access, u32 share, u32 disposition) = 0;
    virtual std::optional<std::vector<u8>> read(u64 handle, u32 max) = 0;
    virtual bool write(u64 handle, const std::vector<u8>& bytes) = 0;
    virtual bool seek_end(u64 handle) = 0;
    virtual void close(u64 handle) = 0;
    /// GetStdHandle(STD_INPUT/OUTPUT/ERROR_HANDLE) for 0/1/2.
    virtual u64 std_handle(int which) = 0;
    [[nodiscard]] virtual std::u16string windows_directory() = 0;
    [[nodiscard]] virtual std::u16string system_directory() = 0;
    [[nodiscard]] virtual std::u16string temp_directory() = 0;
    [[nodiscard]] virtual std::vector<std::u16string> logical_drives() = 0;  ///< "C:\" ...
    [[nodiscard]] virtual u32 drive_type(const std::u16string& root) = 0;
    virtual bool volume(const std::u16string& root, std::u16string& name, u32& serial, std::u16string& file_system) = 0;
    virtual bool set_volume_label(const std::u16string& root, const std::u16string& name) = 0;
    virtual bool free_space(const std::u16string& root, u64& available, u64& total, u64& free) = 0;
    /// GetFileVersionInfo's file version ("" when the file has none).
    [[nodiscard]] virtual std::u16string file_version(const std::u16string& path) = 0;
    /// SHGetFileInfo SHGFI_TYPENAME ("Text Document").
    [[nodiscard]] virtual std::u16string type_name(const std::u16string& path, u32 attributes) = 0;
    /// FILETIME (UTC) as a local DATE (FileTimeToLocalFileTime +
    /// FileTimeToSystemTime + SystemTimeToVariantTime).
    [[nodiscard]] virtual double local_date(u64 filetime) = 0;
};

/// CLSIDs (scrrun.dll's type library coclasses).
inline constexpr Guid kClsidDictionary{0xEE09B103, 0x97E0, 0x11CF, {0x97, 0x8F, 0x00, 0xA0, 0x24, 0x63, 0xE0, 0x6F}};
inline constexpr Guid kClsidFileSystemObject{0x0D43FE01, 0xF093, 0x11CF, {0x89, 0x40, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x28}};

[[nodiscard]] ObjectRef make_dictionary();
[[nodiscard]] ObjectRef make_file_system_object(FsPort& fs);

}  // namespace vitreo::winapi::scrrun
