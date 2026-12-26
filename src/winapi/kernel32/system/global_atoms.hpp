#pragma once
/// @file global_atoms.hpp
/// @brief The global atom table (GlobalAddAtom / GlobalFindAtom /
///        GlobalGetAtomName) for other host DLLs: USER names window
///        properties by global atoms (Learn SetProp: "If this parameter is an
///        atom, it must be a global atom created by a previous call to the
///        GlobalAddAtom function"; prop_atom_probe: SetProp with a string
///        adds the string to the global table).

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace vitreo::winapi::inline kernel32 {

/// GlobalAddAtom of the UTF-8 name: the atom (a new reference when it
/// exists); "#nnnnn" is the integer atom nnnnn; nullopt when the table is full
/// or the name invalid.
[[nodiscard]] std::optional<u16> global_atom_add(std::string_view utf8_name);
/// GlobalFindAtom of the UTF-8 name (case-insensitive); "#nnnnn" is the
/// integer atom nnnnn.
[[nodiscard]] std::optional<u16> global_atom_find(std::string_view utf8_name);
/// GlobalGetAtomName: the stored name of a string atom (>= 0xC000).
[[nodiscard]] std::optional<std::string> global_atom_name(u16 atom);

} // namespace vitreo::winapi::kernel32
