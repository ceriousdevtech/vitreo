// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_registry_access.hpp
/// @brief The HKEY_LOCAL_MACHINE access the transform registry needs
/// (MFTRegister / MFTUnregister / MFTGetInfo / MFTEnum* / the plug-in
/// control's Preferred lists), injected so ctest backs it with a fresh
/// capsule registry and production with the capsule's own. Every call names
/// the registry view: a 32-bit caller reads and writes the WOW6432Node copy
/// (Learn MFTRegister remarks; recorded "schema views subkeys view64=61
/// view32=61").

#pragma once

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::capsule {
class Registry;
}

namespace vitreo::winapi::inline mfplat {

/// Root key of a read: HKCU holds per-user Media Foundation registrations
/// (scheme and byte-stream handlers, Learn "Scheme Handlers and Byte-Stream
/// Handlers"; recorded under HKCU by mf_m5_source_probe "== Handler
/// registry").
enum class MfHive : u8 { LocalMachine, CurrentUser };

class MfRegistry {
public:
    virtual ~MfRegistry() = default;
    /// A value as RegQueryValueExW returns it: the REG_* code and its bytes
    /// (REG_SZ as UTF-16LE with its terminator).
    struct Value {
        u32 reg_type{0};
        std::vector<u8> data;
    };
    [[nodiscard]] virtual std::vector<std::wstring> subkeys(std::wstring_view hklm_path, bool wow32) = 0;
    [[nodiscard]] virtual std::vector<std::wstring> value_names(std::wstring_view hklm_path, bool wow32) = 0;
    [[nodiscard]] virtual bool key_exists(std::wstring_view hklm_path, bool wow32) = 0;
    [[nodiscard]] virtual std::optional<Value> query(std::wstring_view hklm_path, std::wstring_view name,
                                                     bool wow32) = 0;
    /// Win32 error codes (0 = ERROR_SUCCESS). set creates the key.
    [[nodiscard]] virtual u32 set(std::wstring_view hklm_path, std::wstring_view name, const Value& v,
                                  bool wow32) = 0;
    [[nodiscard]] virtual u32 delete_value(std::wstring_view hklm_path, std::wstring_view name, bool wow32) = 0;
    [[nodiscard]] virtual u32 create_key(std::wstring_view hklm_path, bool wow32) = 0;
    /// RegDeleteTree: the key and everything under it; ERROR_FILE_NOT_FOUND
    /// when absent.
    [[nodiscard]] virtual u32 delete_tree(std::wstring_view hklm_path, bool wow32) = 0;
    /// Reads under either hive. HKCU ignores @p wow32: HKCU\Software is
    /// shared between the 32- and 64-bit views (Learn "Registry Keys
    /// Affected by WOW64").
    [[nodiscard]] virtual std::vector<std::wstring> hive_subkeys(MfHive hive, std::wstring_view path, bool wow32) = 0;
    [[nodiscard]] virtual std::vector<std::wstring> hive_value_names(MfHive hive, std::wstring_view path,
                                                                     bool wow32) = 0;
};

inline constexpr u32 kRegNone = 0;
inline constexpr u32 kRegSz = 1;
inline constexpr u32 kRegExpandSz = 2;
inline constexpr u32 kRegBinary = 3;
inline constexpr u32 kRegDword = 4;
inline constexpr u32 kErrorSuccess = 0;
inline constexpr u32 kErrorFileNotFound = 2;

/// REG_SZ bytes of @p s (UTF-16LE, terminated) and back (stops at the
/// first NUL; an odd trailing byte is ignored).
[[nodiscard]] std::vector<u8> mf_reg_sz(std::u16string_view s);
[[nodiscard]] std::u16string mf_reg_sz_text(const std::vector<u8>& data);

/// MfRegistry over a capsule::Registry: RegView::Wow32 for a 32-bit
/// caller, RegView::Native64 otherwise.
class CapsuleMfRegistry final : public MfRegistry {
public:
    explicit CapsuleMfRegistry(capsule::Registry& reg) : m_reg(reg) {}
    [[nodiscard]] std::vector<std::wstring> subkeys(std::wstring_view hklm_path, bool wow32) override;
    [[nodiscard]] std::vector<std::wstring> value_names(std::wstring_view hklm_path, bool wow32) override;
    [[nodiscard]] bool key_exists(std::wstring_view hklm_path, bool wow32) override;
    [[nodiscard]] std::optional<Value> query(std::wstring_view hklm_path, std::wstring_view name,
                                             bool wow32) override;
    [[nodiscard]] u32 set(std::wstring_view hklm_path, std::wstring_view name, const Value& v,
                          bool wow32) override;
    [[nodiscard]] u32 delete_value(std::wstring_view hklm_path, std::wstring_view name, bool wow32) override;
    [[nodiscard]] u32 create_key(std::wstring_view hklm_path, bool wow32) override;
    [[nodiscard]] u32 delete_tree(std::wstring_view hklm_path, bool wow32) override;
    [[nodiscard]] std::vector<std::wstring> hive_subkeys(MfHive hive, std::wstring_view path, bool wow32) override;
    [[nodiscard]] std::vector<std::wstring> hive_value_names(MfHive hive, std::wstring_view path,
                                                             bool wow32) override;

private:
    capsule::Registry& m_reg;
};

} // namespace vitreo::winapi::mfplat
