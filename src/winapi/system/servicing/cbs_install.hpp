// SPDX-License-Identifier: LGPL-2.1-only
/// @file cbs_install.hpp
/// @brief Installing a component-based servicing package into a capsule
///        the way Windows' servicing stack lays it out.
///
/// What a package installs (cbs_manifest.hpp for the manifests):
///  1. The package applies when its own `parent` holds for the OS, and each
///     sub-package (update/package) whose `parent` holds contributes its
///     update/component deployments.
///  2. The components are the closure of those deployments over
///     dependency[@dependencyType=install].
///  3. Each component is staged in the component store:
///     %windir%\WinSxS\Manifests\<key>.manifest and %windir%\WinSxS\<key>\
///     <file>, <key> being the WinSxS key form the package names it by.
///  4. Each file is projected (hard-linked) to its expanded destinationPath,
///     and every file of a component with a `gac` file into its GAC
///     directory under %windir%\Microsoft.NET\assembly (gac_directory()).
///  5. `directories` are created; registryKeys are written, an x86 or wow64
///     component's into the 32-bit registry view (HKEY_CLASSES_ROOT is
///     HKLM\SOFTWARE\Classes, which the WOW64 redirector maps per key).
///  6. The package manifests and catalogs go to %windir%\servicing\Packages
///     as <name>~<token>~<arch>~<lang>~<version>.mum/.cat, the top-level
///     package last, so its .mum marks a finished install.
/// Not run (reported once per install as unhandled, see the contract doc):
/// security descriptors, ngen, lodctr, instrumentation (ETW publishers),
/// mof, taskScheduler, categoryMembership (services), migration, rescache,
/// and the CBS registry database (Component Based Servicing\Packages).
#pragma once

#include <vitreo/common.hpp>

#include "winapi/system/servicing/cbs_manifest.hpp"

#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::capsule {
class Vfs;
class Registry;
}  // namespace vitreo::capsule

namespace vitreo::winapi::servicing {

/// Case-insensitive ordering of the package's file names.
struct NameLess {
    bool operator()(const std::string& a, const std::string& b) const;
};

/// The files of a servicing package, by their names in it ("update.mum",
/// "<key>.manifest", "<key>\<file>"), viewing the caller's bytes.
using PackageFiles = std::map<std::string, std::span<const u8>, NameLess>;

struct PlannedComponent {
    std::string key;             ///< WinSxS key form (manifest file name without .manifest)
    ComponentManifest manifest;
};

struct InstallPlan {
    PackageManifest root;                    ///< update.mum
    std::string root_mum;                    ///< its name in the package
    std::string root_cat;
    /// Applicable sub-packages: (manifest, its .mum name, its .cat name).
    struct SubPackage {
        PackageManifest manifest;
        std::string mum;
        std::string cat;
    };
    std::vector<SubPackage> packages;
    std::vector<PlannedComponent> components;   ///< install closure
};

/// The servicing name of a package (<name>~<token>~<arch>~<lang>~<version>,
/// language empty for "neutral").
[[nodiscard]] std::string package_servicing_name(const Identity& id);

/// Work out what @p files installs on an OS whose installed packages are
/// @p os. nullopt (with @p why) when the package does not apply or is
/// incomplete (a sub-package or a component manifest it names is missing).
[[nodiscard]] std::optional<InstallPlan> plan_install(const PackageFiles& files,
                                                      std::span<const OsPackage> os,
                                                      std::string& why);

struct InstallReport {
    usize components = 0;
    usize files = 0;            ///< payload files staged in WinSxS
    usize projections = 0;      ///< hard links outside WinSxS (destinations and GAC)
    usize registry_values = 0;
    std::vector<std::string> unhandled;   ///< installers not run, once each
    std::vector<std::string> errors;      ///< what failed; non-empty = install failed
};

/// Install @p plan into the capsule: files through @p vfs (host paths of the
/// guest paths, WOW64 file redirection off), registry through @p registry.
/// The top-level package's .mum is written only when nothing failed.
bool apply_install(const InstallPlan& plan, const PackageFiles& files, capsule::Vfs& vfs,
                   capsule::Registry& registry, InstallReport& report);

}  // namespace vitreo::winapi::servicing
