// SPDX-License-Identifier: LGPL-2.1-only

/// @file rtl_dos_path.cpp
/// @brief RtlDosPathNameToNtPathName_U_WithStatus: a Win32 path as the NT
///        path the object manager resolves ("\??\..."), on the
///        GetFullPathNameW normalization (capsule/vfs/win32_full_path.hpp).
///
/// NTSTATUS RtlDosPathNameToNtPathName_U_WithStatus(PCWSTR DosFileName,
///     PUNICODE_STRING NtFileName, PWSTR* FilePart, PRTL_RELATIVE_NAME_U
///     RelativeName) (ntdll.lib x86 @16). Measured (ntdll_staples_probe
///     "dos", x86 = x64, LongPathsEnabled = 0):
///  * NULL NtFileName: STATUS_INVALID_PARAMETER; NULL DosFileName, "" and an
///    all-space name: STATUS_OBJECT_NAME_INVALID; more than 32766 characters:
///    STATUS_NAME_TOO_LONG with FilePart untouched. Every other failure
///    stores NULL in *FilePart first; NtFileName and RelativeName are left
///    as they were on failure, and the last error is never touched.
///  * "\\?\X" and "\??\X" become "\??\X" verbatim (no normalization, no
///    length limit). Otherwise the full path (GetFullPathNameW) must be
///    shorter than MAX_PATH (259 characters pass, 260 are
///    STATUS_NAME_TOO_LONG), and becomes "\??\" + it, a "\\.\X" device path
///    "\??\X" and a UNC "\\server\share..." "\??\UNC\server\share...".
///  * NtFileName: process-heap buffer, NUL-terminated, MaximumLength =
///    Length + 2. *FilePart: the final component inside it, NULL when the
///    path ends in a separator, is a root or share, or is a DOS device.
///  * RelativeName: for a relative input whose full path lies below the
///    current directory, RelativeName is the part after "<cwd>\" (a view
///    into NtFileName, MaximumLength = Length); ContainingDirectory and
///    CurDirRef are NULL. Every other input zeroes all three.

#include "winapi/system/ntdll/rtl_staples_internal.hpp"

#include "capsule/vfs/win32_full_path.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"

#include <string>
#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace {

using namespace rtl_staples;

constexpr usize kMaxDosChars = 32766;  // what fits a UNICODE_STRING with its NUL
constexpr usize kMaxPath = 260;

[[nodiscard]] bool starts_with(const std::vector<u16>& s, std::u16string_view p) {
    if (s.size() < p.size()) return false;
    for (usize i = 0; i < p.size(); ++i) {
        if (s[i] != p[i]) return false;
    }
    return true;
}

[[nodiscard]] bool is_separator(u16 c) { return c == '\\' || c == '/'; }

/// RtlDetermineDosPathNameType_U's "relative" (no root, no drive letter).
[[nodiscard]] bool is_relative(const std::vector<u16>& s) {
    if (s.empty()) return true;
    if (is_separator(s[0])) return false;
    if (s.size() >= 2 && s[1] == ':' && s[0] < 0x80 &&
        ((s[0] | 0x20) >= 'a' && (s[0] | 0x20) <= 'z')) {
        return false;
    }
    return true;
}

void rtl_dos_path_name_to_nt_path_name_u_with_status(Marshaler& m, RtlStaplesCtx& c) {
    const GuestAddr dos = m.arg_ptr(0);
    const GuestAddr nt = m.arg_ptr(1);
    const GuestAddr file_part = m.arg_ptr(2);
    const GuestAddr relative = m.arg_ptr(3);
    const bool x64 = m.cpu_is_64bit();
    const u32 ps = ptr_size(m);

    if (nt == 0) {
        m.set_return(kStatusInvalidParameter);
        return;
    }
    if (dos == 0) {
        m.set_return(kStatusObjectNameInvalid);
        return;
    }
    std::vector<u16> input;
    for (GuestAddr p = dos;; p += 2) {
        const auto unit = m.read_u16(p);
        if (unit.is_err()) { fault(m, false, p); return; }
        if (unit.value() == 0) break;
        input.push_back(unit.value());
        if (input.size() > kMaxDosChars) {
            m.set_return(kStatusNameTooLong);
            return;
        }
    }
    if (file_part != 0 && m.write_ptr(file_part, 0).is_err()) { fault(m, true, file_part); return; }
    bool all_spaces = true;
    for (const u16 u : input) all_spaces = all_spaces && u == ' ';
    if (all_spaces) {
        m.set_return(kStatusObjectNameInvalid);
        return;
    }

    std::vector<u16> name;        // the NT path
    i64 part = -1;                // index of the final component in name
    usize relative_at = 0;        // index of the relative part in name (0: none)
    const std::u16string_view nt_prefix = u"\\??\\";
    if (starts_with(input, u"\\\\?\\") || starts_with(input, nt_prefix)) {
        name.assign(nt_prefix.begin(), nt_prefix.end());
        name.insert(name.end(), input.begin() + 4, input.end());
        if (name.size() > 4 && !is_separator(name.back())) {
            usize i = name.size();
            while (i > 4 && !is_separator(name[i - 1])) --i;
            part = static_cast<i64>(i);
        }
    } else {
        const std::string cwd = c.services.current_directory ? c.services.current_directory() : "C:\\";
        const auto full = capsule::win32_full_path(utf16_to_utf8(input.data(), static_cast<int>(input.size())), cwd);
        if (!full) {
            m.set_return(kStatusObjectNameInvalid);
            return;
        }
        std::vector<u16> units = utf8_to_utf16(full->path);
        // A bare "\\server" / "\\server\share" stays without a trailing
        // separator (measured unc_share, unc_server_only); the shared
        // normalizer reports the share root with one.
        if (units.size() > 2 && units[0] == '\\' && units[1] == '\\' &&
            !starts_with(units, u"\\\\.\\") && units.back() == '\\' &&
            !is_separator(input.back())) {
            units.pop_back();
        }
        if (units.size() >= kMaxPath) {
            m.set_return(kStatusNameTooLong);
            return;
        }
        usize skip = 0;   // characters of the full path the prefix replaces
        name.assign(nt_prefix.begin(), nt_prefix.end());
        if (starts_with(units, u"\\\\.\\")) {
            skip = 4;
        } else if (starts_with(units, u"\\\\")) {
            const std::u16string_view unc = u"UNC\\";
            name.insert(name.end(), unc.begin(), unc.end());
            skip = 2;
        }
        name.insert(name.end(), units.begin() + static_cast<std::ptrdiff_t>(skip), units.end());
        const i64 shift = static_cast<i64>(name.size()) - static_cast<i64>(units.size());
        if (full->file_part != std::string::npos) {
            const usize part_units = utf8_to_utf16(std::string_view(full->path).substr(0, full->file_part)).size();
            part = static_cast<i64>(part_units) + shift;
        }
        if (is_relative(input)) {
            std::string base = cwd;
            if (base.empty() || base.back() != '\\') base.push_back('\\');
            const std::vector<u16> base16 = utf8_to_utf16(base);
            if (units.size() > base16.size()) {
                bool under = true;
                for (usize i = 0; i < base16.size() && under; ++i) {
                    const u16 a = units[i], b = base16[i];
                    const auto fold = [](u16 ch) -> u16 {
                        return (ch >= 'a' && ch <= 'z') ? static_cast<u16>(ch - 0x20) : ch;
                    };
                    under = fold(a) == fold(b);
                }
                if (under) relative_at = static_cast<usize>(static_cast<i64>(base16.size()) + shift);
            }
        }
    }

    HeapManager* heaps = c.mgr != nullptr ? c.mgr->heap_manager() : nullptr;
    if (heaps == nullptr) {
        unimplemented_once("RtlDosPathNameToNtPathName_U_WithStatus", "no process heap wired");
        m.set_return(kStatusNoMemory);
        return;
    }
    const u64 bytes = (name.size() + 1) * 2;
    if (bytes > 0xFFFE) {
        m.set_return(kStatusNameTooLong);
        return;
    }
    const GuestAddr buffer = static_cast<GuestAddr>(heaps->heap_alloc(heaps->get_process_heap(), 0, bytes));
    if (buffer == 0) {
        m.set_return(kStatusNoMemory);
        return;
    }
    name.push_back(0);
    if (m.memory().write_bytes(buffer, reinterpret_cast<const Byte*>(name.data()), bytes).is_err()) {
        fault(m, true, buffer);
        return;
    }
    const u16 length = static_cast<u16>((name.size() - 1) * 2);
    const GuestAddr buffer_field = nt + (x64 ? 8u : 4u);
    if (m.write_u16(nt, length).is_err() || m.write_u16(nt + 2, static_cast<u16>(length + 2)).is_err() ||
        m.write_ptr(buffer_field, buffer).is_err()) {
        fault(m, true, nt);
        return;
    }
    if (file_part != 0 && part >= 0) {
        (void)m.write_ptr(file_part, buffer + static_cast<GuestAddr>(part) * 2);
    }
    if (relative != 0) {
        // RTL_RELATIVE_NAME_U { UNICODE_STRING RelativeName; HANDLE
        // ContainingDirectory; PRTLP_CURDIR_REF CurDirRef; }
        const u32 us_size = x64 ? 16u : 8u;
        const u16 rlen = relative_at != 0 ? static_cast<u16>(length - relative_at * 2) : u16{0};
        const GuestAddr rbuf = relative_at != 0 ? buffer + static_cast<GuestAddr>(relative_at) * 2 : 0;
        if (m.write_u16(relative, rlen).is_err() || m.write_u16(relative + 2, rlen).is_err() ||
            m.write_ptr(relative + (x64 ? 8u : 4u), rbuf).is_err() ||
            m.write_ptr(relative + us_size, 0).is_err() ||
            m.write_ptr(relative + us_size + ps, 0).is_err()) {
            fault(m, true, relative);
            return;
        }
    }
    m.set_return(kStatusSuccess);
}

constexpr ExportRow<RtlStaplesCtx> kDosPathRows[] = {
    row<RtlStaplesCtx, rtl_dos_path_name_to_nt_path_name_u_with_status>(
        "RtlDosPathNameToNtPathName_U_WithStatus", 0, 16),
};

}  // namespace

std::span<const ExportRow<RtlStaplesCtx>> rtl_staples::dos_path_rows() {
    return kDosPathRows;
}

}  // namespace vitreo::winapi::ntdll
