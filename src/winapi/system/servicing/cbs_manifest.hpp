// SPDX-License-Identifier: LGPL-2.1-only
/// @file cbs_manifest.hpp
/// @brief Component-based servicing (CBS) manifests: the component
///        .manifest and package .mum XML of a Windows servicing package.
///
/// A servicing package (an update cabinet such as Microsoft's
/// x64-Windows10.0-KB4486153-x64.cab) holds, as plain files:
///  - update.mum, the package manifest: one `package` whose `update`s name
///    the sub-packages (Package_N_for_KB...), each a .mum of its own;
///  - each sub-package's `parent` (the OS packages it extends: an edition,
///    an optional-component package; buildCompare against their version,
///    alternatives OR'ed, a nested `parent` also required) and `update`s
///    naming deployment components;
///  - `<key>.manifest` for every component (schema urn:schemas-microsoft-
///    com:asm.v3): `assemblyIdentity`, `deployment` (a component that only
///    lists others), `dependency/dependentAssembly[@dependencyType=install]`,
///    `file` (name, destinationPath, and the `gac` / `ngen` / `lodctr`
///    installers attached to it), `directories/directory`,
///    `registryKeys/registryKey/registryValue`, and advanced installers
///    (instrumentation, mof, taskScheduler, memberships, migration, ...);
///  - `<key>\<file>` payload, where <key> is the component's WinSxS key form
///    (the same name the manifest file carries).
/// The grammar here is the one those manifests use, read from the package
/// itself; nothing is inferred from another implementation.
#pragma once

#include <vitreo/common.hpp>

#include "capsule/registry/hive.hpp"

#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::servicing {

/// A minimal XML element tree: local names, unqualified attributes (entity
/// references decoded), children. Text content is not kept.
struct XmlElement {
    std::string local;
    std::map<std::string, std::string> attributes;
    std::vector<std::unique_ptr<XmlElement>> children;

    [[nodiscard]] const std::string* attr(std::string_view name) const;
    [[nodiscard]] const XmlElement* child(std::string_view local) const;
};

/// Parse a document (UTF-8, UTF-8 with BOM, or UTF-16 with BOM). nullptr on
/// malformed XML.
[[nodiscard]] std::unique_ptr<XmlElement> parse_xml(std::span<const u8> bytes);

/// assemblyIdentity. Empty strings are absent attributes.
struct Identity {
    std::string name;
    std::string version;
    std::string architecture;      ///< amd64, x86, wow64, msil, neutral ...
    std::string language;          ///< "neutral", a culture, or "*"
    std::string public_key_token;
    std::string build_type;
    std::string version_scope;     ///< "nonSxS" or empty

    /// Same component: name, version, architecture, language and token
    /// compared case-insensitively.
    [[nodiscard]] bool same_component(const Identity& other) const;
};

struct FileEntry {
    std::string name;            ///< file name (the payload is <key>\<name>)
    std::string destination;     ///< destinationPath, unexpanded; empty = none
    bool gac = false;            ///< carries a `gac` installer
    std::string gac_version;     ///< gac@managedversion (the assembly version)
    bool ngen = false;           ///< carries an `ngen` installer
    bool lodctr = false;         ///< carries a `lodctr` installer
};

struct RegistryValueEntry {
    std::string name;            ///< empty for the key's default value
    std::string type;            ///< REG_SZ, REG_DWORD, ...
    std::string value;           ///< unexpanded
    bool has_value = false;
};

struct RegistryKeyEntry {
    std::string key_name;        ///< HKEY_LOCAL_MACHINE\... or HKEY_CLASSES_ROOT\...
    std::vector<RegistryValueEntry> values;
};

struct ComponentManifest {
    Identity identity;
    bool deployment = false;
    std::vector<Identity> install_dependencies;   ///< dependencyType="install"
    std::vector<FileEntry> files;
    std::vector<std::string> directories;         ///< destinationPath, unexpanded
    std::vector<RegistryKeyEntry> registry_keys;
    /// Elements whose installers this servicing implementation does not run
    /// (instrumentation, mof, taskScheduler, memberships, ...), and file
    /// installers (ngen, lodctr), once each, for the report.
    std::vector<std::string> unhandled;
};

[[nodiscard]] std::optional<ComponentManifest> parse_component_manifest(std::span<const u8> bytes);

struct PackageParent {
    std::string build_compare;           ///< "GE", "EQ", ... (empty = any)
    std::vector<Identity> any_of;        ///< one of these packages is installed
    std::vector<PackageParent> nested;   ///< each also has to hold
};

struct PackageUpdate {
    std::string name;
    std::vector<Identity> components;    ///< update/component
    std::vector<Identity> packages;      ///< update/package (sub-packages)
};

struct PackageManifest {
    Identity identity;
    std::string identifier;              ///< "KB4486153"
    std::string release_type;
    std::optional<PackageParent> parent;
    std::vector<PackageUpdate> updates;
};

[[nodiscard]] std::optional<PackageManifest> parse_package_manifest(std::span<const u8> bytes);

/// A package the OS has installed (name and version).
struct OsPackage {
    std::string name;
    std::string version;
};

/// The parent condition holds for an OS with @p installed packages.
[[nodiscard]] bool parent_applies(const PackageParent& parent, std::span<const OsPackage> installed);

/// Four-part version comparison (-1, 0, 1); a part that does not parse is 0.
[[nodiscard]] int compare_versions(std::string_view a, std::string_view b);

/// The manifest variables of one component on an amd64 OS: $(runtime.*)
/// paths depend on whether the component is native (amd64, msil, neutral)
/// or a 32-bit one (x86, wow64), which see SysWOW64 and Program Files (x86).
struct Variables {
    bool wow64_component = false;
    [[nodiscard]] std::optional<std::string> lookup(std::string_view name) const;
};

/// Expand every $(name) in @p text. A '$' not followed by '(' is literal,
/// so "$$(assembly.empty)(x)" is "$(x)". nullopt when a name is unknown
/// (@p unknown receives it).
[[nodiscard]] std::optional<std::string> expand(std::string_view text, const Variables& vars,
                                                std::string* unknown = nullptr);

/// The registry value a registryValue declares, with variables expanded.
/// nullopt (and @p why) for a type or value that does not parse.
[[nodiscard]] std::optional<capsule::RegValue> registry_value(const RegistryValueEntry& entry,
                                                              const Variables& vars,
                                                              std::string& why);

/// The GAC directory (relative to %windir%\Microsoft.NET\assembly) a file
/// with a `gac` installer is installed into:
/// GAC_{MSIL,32,64}\<assembly name>\v4.0_<managedversion>_<culture>_<token>,
/// GAC by the component's architecture (msil, x86, amd64), the assembly name
/// being the file name without its extension (an assembly's manifest module
/// is named after it), culture empty for "neutral". Every file of the
/// component goes into that directory (measured against a stock Windows 11:
/// mscorlib's .nlp files sit beside mscorlib.dll in GAC_32 / GAC_64).
/// nullopt for an architecture with no GAC.
[[nodiscard]] std::optional<std::string> gac_directory(const ComponentManifest& component,
                                                       const FileEntry& file);

}  // namespace vitreo::winapi::servicing
