// SPDX-License-Identifier: LGPL-2.1-only

/// @file api_set_namespace.hpp
/// @brief The API_SET_NAMESPACE a process finds through PEB.ApiSetMap.
///
/// Windows maps its API set schema read-only into every process and points
/// PEB.ApiSetMap at it; the loader, and any code that resolves contract names
/// by hand, walks it. The structure (version 6, Windows 10 and later):
///
///   API_SET_NAMESPACE        { Version, Size, Flags, Count, EntryOffset,
///                              HashOffset, HashFactor }
///   API_SET_NAMESPACE_ENTRY  { Flags, NameOffset, NameLength, HashedLength,
///                              ValueOffset, ValueCount }            (24 bytes)
///   API_SET_VALUE_ENTRY      { Flags, NameOffset, NameLength, ValueOffset,
///                              ValueLength }                        (20 bytes)
///   API_SET_HASH_ENTRY       { Hash, Index }                        (8 bytes)
///
/// Offsets are from the start of the namespace; names are UTF-16 without a
/// terminator, lengths in bytes. A contract's hash runs over its first
/// HashedLength bytes (the name up to its last hyphen, lower case):
/// hash = hash * HashFactor + character. The hash entries are sorted by hash.
/// Measured on Windows 11 (api_set_schema_probe): Version 6, Flags 0,
/// EntryOffset 152, HashFactor 31, hash entries after the name entries, every
/// name reachable through its hash, the first value of an entry unnamed.
#pragma once

#include "vitreo/types.hpp"

#include <vector>

namespace vitreo::pe {

/// Build the namespace bytes from the contract table
/// (api_set_schema_generated.inc).
[[nodiscard]] std::vector<u8> build_api_set_namespace();

}  // namespace vitreo::pe
