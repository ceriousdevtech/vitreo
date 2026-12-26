// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file wmi_path.hpp
/// @brief The object-path model behind wmiutils.dll's WbemDefPath
///        (CLSID_WbemDefPath, IWbemPath / IWbemPathKeyList, wmiutils.h).
///
/// Every rule here is the behavior recorded on Windows 11, x64 and x86
/// identically, by tools/oracle_probe/wmi_path_probe.c
/// (tests/oracle_data/wmi_path_probe{,.x86}.expected); the Learn pages of the
/// methods give the shape (modes, flags, the WBEMPATH_INFO_* bits) but not
/// the grammar. A path is
///
///   [ "\\" | "//" server [ sep [ namespace (sep namespace)* ] ] ]
///   [ namespace (sep namespace)* ":" ] scope (":" scope)*
///
/// with sep '\' or '/', and a scope `class`, `class=@`, `class=value` (an
/// implied key) or `class.key=value(,key=value)*`. Values are "..." (only \\
/// and \" escapes), '...' (no escapes), {...} (a reference), true/false (any
/// case), decimal integers (typed by range: sint32, uint32, sint64, uint64,
/// wrapping past 2^64) and 0x hex (always uint64). The parser commits each
/// part as it is read, so a SetText that fails leaves what came before the
/// error. A key list is an object of its own: the IWbemPathKeyList a caller
/// holds keeps the scope it came from even after SetText replaced the path.

#include <vitreo/common.hpp>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::wmi_path {

// WbemCli.h CIMTYPE_ENUMERATION.
inline constexpr u32 kCimSint16 = 2, kCimSint32 = 3, kCimReal32 = 4, kCimReal64 = 5,
                     kCimString = 8, kCimBoolean = 11, kCimObject = 13, kCimSint8 = 16,
                     kCimUint8 = 17, kCimUint16 = 18, kCimUint32 = 19, kCimSint64 = 20,
                     kCimUint64 = 21, kCimDatetime = 101, kCimReference = 102, kCimChar16 = 103;

// HRESULTs (WbemCli.h WBEMSTATUS).
inline constexpr u32 kOk = 0;
inline constexpr u32 kInvalidParameter = 0x80041008u;  // WBEM_E_INVALID_PARAMETER
inline constexpr u32 kNotAvailable = 0x80041009u;      // WBEM_E_NOT_AVAILABLE
inline constexpr u32 kInvalidClass = 0x8004103Au;      // WBEM_E_INVALID_CLASS
inline constexpr u32 kBufferTooSmall = 0x8004103Cu;    // WBEM_E_BUFFER_TOO_SMALL

struct Key {
    std::u16string name;  ///< empty: the implied key of `class=value`
    u32 cimtype = kCimString;
    /// The value as GetKey(uFlags 0) hands it out: the UTF-16 text with its
    /// terminator for the string types, the little-endian integer otherwise
    /// (a boolean is a 4-byte BOOL).
    std::vector<u8> data;
};

struct Scope {
    std::u16string class_name;
    std::vector<Key> keys;
    bool singleton = false;
};

/// True for the CIM types SetKey accepts.
[[nodiscard]] bool key_type_supported(u32 cimtype) noexcept;
/// Bytes SetKey reads for a fixed-size type; 0 for the string types.
[[nodiscard]] usize key_value_size(u32 cimtype) noexcept;
/// The value as text: escaped (\\ and \"), quoted for a string when @p quoted.
[[nodiscard]] std::u16string key_value_text(const Key& key, bool quoted);

/// IWbemPathKeyList on one scope.
[[nodiscard]] u32 scope_set_key(Scope& scope, const char16_t* name, u32 flags, u32 cimtype,
                                std::vector<u8> data);
[[nodiscard]] u32 scope_remove_key(Scope& scope, const char16_t* name, u32 flags);
[[nodiscard]] u32 scope_remove_all_keys(Scope& scope, u32 flags);
void scope_make_singleton(Scope& scope, bool set);
/// GetInfo bits of a key list (compound, V2 references, implied, singleton).
[[nodiscard]] u64 scope_key_info(const Scope& scope);
/// GetText: flags 0 / WBEMPATH_TEXT (unquoted) or WBEMPATH_QUOTEDTEXT.
[[nodiscard]] u32 scope_keys_text(const Scope& scope, i32 flags, std::u16string& out);
/// The scope as it appears in a path ("class", "class=@", "class.k=v").
[[nodiscard]] std::u16string scope_text(const Scope& scope);

class Path {
public:
    [[nodiscard]] u32 set_text(u32 mode, const char16_t* text);
    [[nodiscard]] u32 get_text(i32 flags, std::u16string& out) const;
    /// Writes @p out even when it fails (a non-zero uRequestedInfo).
    [[nodiscard]] u32 get_info(u32 requested, u64& out) const;

    [[nodiscard]] u32 set_server(const char16_t* name);
    [[nodiscard]] u32 get_server(std::u16string& out) const;

    [[nodiscard]] usize namespace_count() const noexcept { return namespaces_.size(); }
    [[nodiscard]] u32 set_namespace_at(u32 index, const char16_t* name);
    [[nodiscard]] u32 get_namespace_at(u32 index, std::u16string& out) const;
    [[nodiscard]] u32 remove_namespace_at(u32 index);
    void remove_all_namespaces();

    [[nodiscard]] usize scope_count() const noexcept { return scopes_.size(); }
    [[nodiscard]] u32 set_scope(u32 index, const char16_t* class_name);
    [[nodiscard]] std::shared_ptr<Scope> scope_at(u32 index) const;
    [[nodiscard]] u32 remove_scope(u32 index);
    void remove_all_scopes();

    [[nodiscard]] u32 set_class_name(const char16_t* name);
    [[nodiscard]] u32 get_class_name(std::u16string& out) const;
    /// The last scope (its key list), or nullptr when there is none.
    [[nodiscard]] std::shared_ptr<Scope> last_scope() const;
    [[nodiscard]] u32 create_class_part(i32 flags, const char16_t* name);
    [[nodiscard]] u32 delete_class_part(i32 flags);

    [[nodiscard]] bool is_relative(const char16_t* machine, const char16_t* ns) const;
    [[nodiscard]] bool is_relative_or_child(const char16_t* machine, const char16_t* ns,
                                            i32 flags) const;
    [[nodiscard]] bool is_local(const char16_t* machine) const;
    [[nodiscard]] bool is_same_class_name(const char16_t* name) const;

    /// Mark the path edited (a method other than SetText changed it).
    void touch() noexcept { valid_ = true; }

private:
    friend struct Parser;
    [[nodiscard]] std::u16string namespace_text() const;
    [[nodiscard]] std::u16string relative_text() const;
    [[nodiscard]] std::u16string server_prefix() const;
    [[nodiscard]] bool server_matches(const char16_t* machine) const;
    [[nodiscard]] bool is_local_server() const;

    std::optional<std::u16string> server_;
    bool server_explicit_ = false;  ///< from "\\server" or SetServer (WBEMPATH_INFO_PATH_HAD_SERVER)
    std::vector<std::u16string> namespaces_;
    std::vector<std::shared_ptr<Scope>> scopes_;
    std::optional<std::u16string> original_;
    bool valid_ = true;  ///< false after a SetText that failed
};

}  // namespace vitreo::winapi::wmi_path
