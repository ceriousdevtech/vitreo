#pragma once

/// @file export_forwards.hpp
/// @brief The exports one DLL publishes as another's entry, as one table, and
///        the one function every registration point applies it with.
///
/// Windows publishes many exports in more than one DLL: kernel32 forwards to
/// ntdll and KernelBase, the UCRT has an `_o_` twin of most exports. A row
/// says `dll!name` is `target_dll!target_name`. An Alias row materialises it
/// as a copy of the target's entry, with its own thunk; a Forward row as an
/// ExportForwarder, with none. Thunk addresses follow registration order, so
/// apply_export_forwards is called exactly where each copy is registered and
/// appends in the order the point's scan defines.

#include "winapi/core/export_table.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <optional>
#include <span>
#include <string_view>

namespace vitreo::winapi {

enum class ForwardKind : u8 {
    /// A copy of the target's entry under the row's name.
    Alias,
    /// An ExportForwarder to the target; no entry of its own.
    Forward,
};

/// `target_dll` of a row taken from whichever DLL it is applied from.
inline constexpr std::string_view kAnyForwardDll = "*";

/// `dll!name` is `target_dll!target_name`. DLL names are the registered ones
/// ("ntdll.dll"). A `name` ending in '*' with `target_name` "*" publishes
/// every target entry under that prefix, except the entries whose names
/// already carry it.
struct ExportForwardRow {
    std::string_view dll;
    std::string_view name;
    std::string_view target_dll;
    std::string_view target_name;
    Bits bits;
    ForwardKind kind;
};

/// Every row.
[[nodiscard]] std::span<const ExportForwardRow> export_forward_rows();

/// How one registration point takes its rows' targets from its source.
struct ForwardScan {
    enum class Order : u8 {
        /// Row order; a row takes the last non-internal entry of its target
        /// name, the one register_dll binds that name to.
        Rows,
        /// The source's entry order; every entry a row names is taken.
        Entries,
    };
    Order order{Order::Rows};
    /// Entries order: only the last entry of each name.
    bool last_only{false};
    /// Entries order: internal entries are targets as well.
    bool include_internal{false};
    /// The copy keeps the target's ordinal; otherwise it is name-only (0).
    bool keep_ordinal{false};
    /// A name @p out already has, or this call already added, is skipped.
    bool skip_present{false};
};

/// Append to @p out, the exports of @p dll, every row of @p dll whose target
/// DLL is @p from_dll (or kAnyForwardDll), taking the targets from @p from.
/// @p out and @p from may be the same object; the copies are appended after
/// the scan. @p is64 is the guest's bitness: a row is taken when its Bits
/// include it. Without it every row that applies must be Bits::Both.
void apply_export_forwards(DllExports& out, std::string_view dll,
                           const DllExports& from, std::string_view from_dll,
                           ForwardScan scan,
                           std::optional<bool> is64 = std::nullopt);

}  // namespace vitreo::winapi
