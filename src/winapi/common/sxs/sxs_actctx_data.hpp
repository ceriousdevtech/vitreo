// SPDX-License-Identifier: LGPL-2.1-only
/// @file sxs_actctx_data.hpp
/// @brief ACTIVATION_CONTEXT_DATA: the binary form of an activation context
///        that PEB.ActivationContextData and
///        PEB.SystemDefaultActivationContextData point at.
///
/// Microsoft documents only the query structures; the layout here is measured
/// on Windows 11 26200, x64 and x86 alike:
///
///   0    header: 'Actx', HeaderSize 32, FormatVersion 1, TotalSize,
///        DefaultTocOffset, ExtendedTocOffset 0, AssemblyRosterOffset 32,
///        Flags 0
///   32   roster header: HeaderSize 20, HashAlgorithm 1, EntryCount,
///        FirstEntryOffset 52, AssemblyInformationSectionOffset
///   52   roster entries, 24 bytes: Flags, PseudoKey, AssemblyNameOffset,
///        AssemblyNameLength, AssemblyInformationOffset,
///        AssemblyInformationLength. Entry 0 is the invalid entry (Flags 1),
///        entry 1 the root (Flags 2). An application's root has no name.
///   then the table of contents: HeaderSize 16, EntryCount,
///        FirstEntryOffset, Flags 2; entries {Id, Offset, Length, Format}
///   then the sections, in Id order:
///     1  assembly information (string section, always)
///     2  DLL redirection      (string section, when any file is declared)
///     3  window classes       (string section, when any class is declared)
///     4, 5, 6, 9  COM server / interface / type library / CLR surrogate
///        (GUID sections, always present, empty when nothing is declared)
///     11 eight zero bytes (always)
///
/// A string section is a 44-byte 'SsHd' header, optional user data, the
/// element list (24 bytes each: PseudoKey, KeyOffset, KeyLength, DataOffset,
/// DataLength, AssemblyRosterIndex), then each element's key (UTF-16, NUL,
/// padded to 4) and data (padded to 4), all offsets from the section start.
/// With one or two elements the list is sorted by pseudo-key (Flags 3) and
/// there is no search structure. With three or more the list is in
/// insertion order (Flags 1) and a hash table follows the data:
/// {BucketCount, BucketTableOffset}, buckets {ChainCount, ChainOffset}, and
/// each chain's element offsets; an element is in bucket PseudoKey %
/// BucketCount, and BucketCount is 3 below 15 elements, 11 below 100, and
/// 101 from there (measured up to 400).
///
/// Not built: COM classes, interfaces, type libraries, programmatic
/// identifiers and CLR surrogates (sections 4-7 and 9 stay empty or absent),
/// which sxs::Manifest does not model yet and reports as unbuilt.
#pragma once

#include "winapi/common/sxs/sxs_context.hpp"

#include <string>
#include <vector>

namespace vitreo::winapi::sxs {

struct ActCtxDataRequest {
    const ContextData* context = nullptr;
    /// The application directory with its trailing backslash, or the store
    /// root ("C:\\Windows\\WinSxS\\") for the system default context.
    std::string application_dir;
    /// The RT_MANIFEST resource the root manifest came from (1 for an
    /// executable's own), 0 when it is not a resource.
    u32 manifest_resource_id = 0;
    /// The system default context: its root is a named, shared assembly.
    bool system_default = false;
    std::string windows_dir = "C:\\Windows";
};

[[nodiscard]] std::vector<u8> build_activation_context_data(const ActCtxDataRequest& request);

/// The context Windows gives every process before any manifest applies:
/// Microsoft.Windows.SystemCompatible and the operating-system assemblies it
/// brings. Vitreo's has the ones it provides as built-in modules
/// (Common-Controls 5.82 with its resources, GdiPlus 1.1); Windows' also
/// carries the IsolationAutomation COM proxies, which Vitreo does not have.
[[nodiscard]] ContextData system_default_context(const std::string& architecture);

/// "name,attribute=\"value\",..." with the attributes in alphabetical order,
/// the form the assembly information section stores.
[[nodiscard]] std::string encode_identity(const Identity& identity);

}  // namespace vitreo::winapi::sxs
