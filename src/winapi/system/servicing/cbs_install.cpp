// SPDX-License-Identifier: LGPL-2.1-only
/// @file cbs_install.cpp
/// @brief Installing a CBS package into a capsule (see the header).

#include "winapi/system/servicing/cbs_install.hpp"

#include "capsule/registry/registry.hpp"
#include "capsule/vfs/vfs.hpp"
#include "vitreo/case_fold.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <set>
#include <unordered_map>

namespace vitreo::winapi::servicing {

namespace {

std::string lower(std::string_view s) { return ascii_to_lower(s); }

std::string identity_key(const Identity& id) {
    return lower(id.name) + "|" + lower(id.version) + "|" + lower(id.architecture) + "|" +
           lower(id.language) + "|" + lower(id.public_key_token);
}

bool is_wow64_component(const Identity& id) {
    const std::string a = lower(id.architecture);
    return a == "x86" || a == "wow64";
}

std::wstring widen_ascii(std::string_view s) {
    std::wstring out;
    out.reserve(s.size());
    // Key names in these manifests are ASCII; anything else is carried as
    // UTF-8 bytes decoded one code point at a time.
    for (usize i = 0; i < s.size();) {
        const u8 c = static_cast<u8>(s[i]);
        u32 cp;
        usize n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
        else { cp = c & 0x07; n = 4; }
        for (usize k = 1; k < n && i + k < s.size(); ++k) cp = (cp << 6) | (static_cast<u8>(s[i + k]) & 0x3F);
        i += n;
        out.push_back(static_cast<wchar_t>(cp));
    }
    return out;
}

/// Host-side writer of guest paths with WOW64 file redirection off.
class Placer {
public:
    explicit Placer(capsule::Vfs& vfs) : vfs_(vfs), was_disabled_(capsule::Vfs::thread_redirection_disabled()) {
        capsule::Vfs::set_thread_redirection_disabled(true);
    }
    ~Placer() { capsule::Vfs::set_thread_redirection_disabled(was_disabled_); }
    Placer(const Placer&) = delete;
    Placer& operator=(const Placer&) = delete;

    /// Host directory of guest directory @p dir (created), or empty.
    std::string directory(const std::string& dir) {
        std::string key = lower(dir);
        while (!key.empty() && key.back() == '\\') key.pop_back();
        if (auto it = dirs_.find(key); it != dirs_.end()) return it->second;
        std::string guest = dir;
        while (guest.size() > 3 && guest.back() == '\\') guest.pop_back();
        const auto resolved = vfs_.resolve_host_path(guest);
        if (resolved.is_err()) return {};
        std::string host = resolved.value();
        while (host.size() > 1 && host.back() == '/') host.pop_back();
        for (usize i = 1; i <= host.size(); ++i) {
            if (i == host.size() || host[i] == '/') {
                const std::string part = host.substr(0, i);
                if (::mkdir(part.c_str(), 0755) != 0 && errno != EEXIST) return {};
            }
        }
        dirs_.emplace(key, host);
        return host;
    }

    static bool write_file(const std::string& host_path, std::span<const u8> bytes) {
        const std::string temp = host_path + ".vitreo-partial." + std::to_string(::getpid());
        const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) return false;
        usize done = 0;
        while (done < bytes.size()) {
            const ssize_t n = ::write(fd, bytes.data() + done, bytes.size() - done);
            if (n <= 0) break;
            done += static_cast<usize>(n);
        }
        const bool ok = done == bytes.size();
        ::close(fd);
        if (!ok || ::rename(temp.c_str(), host_path.c_str()) != 0) {
            ::unlink(temp.c_str());
            return false;
        }
        return true;
    }

    /// Hard link @p target to @p source (replacing what is there); a copy
    /// where a link cannot be made.
    static bool project(const std::string& source, const std::string& target, std::span<const u8> bytes) {
        struct stat a{}, b{};
        if (::stat(source.c_str(), &a) == 0 && ::stat(target.c_str(), &b) == 0 && a.st_dev == b.st_dev &&
            a.st_ino == b.st_ino)
            return true;
        const std::string temp = target + ".vitreo-link." + std::to_string(::getpid());
        ::unlink(temp.c_str());
        if (::link(source.c_str(), temp.c_str()) == 0) {
            if (::rename(temp.c_str(), target.c_str()) == 0) return true;
            ::unlink(temp.c_str());
            return false;
        }
        return write_file(target, bytes);
    }

private:
    capsule::Vfs& vfs_;
    bool was_disabled_;
    std::unordered_map<std::string, std::string> dirs_;
};

std::string join(const std::string& dir, const std::string& name) { return dir + "/" + name; }

/// "HKEY_LOCAL_MACHINE\X" -> {HKLM, "X"}; HKEY_CLASSES_ROOT is the
/// machine's SOFTWARE\Classes for an installer.
std::optional<std::pair<capsule::RegHandle, std::wstring>> registry_target(std::string_view key_name) {
    const usize slash = key_name.find('\\');
    const std::string root = lower(key_name.substr(0, slash));
    const std::string rest = slash == std::string_view::npos ? std::string{} : std::string(key_name.substr(slash + 1));
    if (root == "hkey_local_machine") return std::pair{capsule::HKEY_LOCAL_MACHINE, widen_ascii(rest)};
    if (root == "hkey_classes_root")
        return std::pair{capsule::HKEY_LOCAL_MACHINE,
                         std::wstring(L"SOFTWARE\\Classes") + (rest.empty() ? L"" : L"\\" + widen_ascii(rest))};
    return std::nullopt;
}

void add_unhandled(InstallReport& report, const std::string& what) {
    if (std::find(report.unhandled.begin(), report.unhandled.end(), what) == report.unhandled.end())
        report.unhandled.push_back(what);
}

std::optional<std::string> find_name(const PackageFiles& files, const std::string& name) {
    const auto it = files.find(name);
    if (it == files.end()) return std::nullopt;
    return it->first;
}

}  // namespace

bool NameLess::operator()(const std::string& a, const std::string& b) const {
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
        const auto l = [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; };
        return l(x) < l(y);
    });
}

std::string package_servicing_name(const Identity& id) {
    const std::string lang = ascii_iequals(id.language, "neutral") ? std::string{} : id.language;
    return id.name + "~" + id.public_key_token + "~" + id.architecture + "~" + lang + "~" + id.version;
}

std::optional<InstallPlan> plan_install(const PackageFiles& files, std::span<const OsPackage> os,
                                        std::string& why) {
    InstallPlan plan;
    const auto root_it = files.find("update.mum");
    if (root_it == files.end()) {
        why = "the package has no update.mum";
        return std::nullopt;
    }
    auto root = parse_package_manifest(root_it->second);
    if (!root) {
        why = "update.mum does not parse";
        return std::nullopt;
    }
    if (root->parent && !parent_applies(*root->parent, os)) {
        why = "the package does not apply to this Windows edition";
        return std::nullopt;
    }
    plan.root = std::move(*root);
    plan.root_mum = root_it->first;
    plan.root_cat = find_name(files, "update.cat").value_or(std::string{});

    // Every component manifest, by identity.
    std::unordered_map<std::string, std::pair<std::string, const std::span<const u8>*>> manifests;
    for (const auto& [name, bytes] : files) {
        if (name.find('\\') != std::string::npos || name.find('/') != std::string::npos) continue;
        constexpr std::string_view kExt = ".manifest";
        if (name.size() <= kExt.size() || !ascii_iequals(std::string_view(name).substr(name.size() - kExt.size()), kExt))
            continue;
        const std::string key = name.substr(0, name.size() - kExt.size());
        // Identity comes from the manifest itself: parse lazily below.
        manifests.emplace(lower(key), std::pair{key, &bytes});
    }
    std::unordered_map<std::string, PlannedComponent> by_identity;
    for (const auto& [lkey, entry] : manifests) {
        auto m = parse_component_manifest(*entry.second);
        if (!m) {
            why = "component manifest " + entry.first + " does not parse";
            return std::nullopt;
        }
        const std::string id = identity_key(m->identity);
        by_identity.emplace(id, PlannedComponent{entry.first, std::move(*m)});
    }

    std::vector<Identity> roots;
    for (const PackageUpdate& update : plan.root.updates) {
        for (const Identity& sub : update.packages) {
            const std::string base = package_servicing_name(sub);
            const auto mum = find_name(files, base + ".mum");
            if (!mum) {
                why = "sub-package " + base + " is missing";
                return std::nullopt;
            }
            auto pm = parse_package_manifest(files.at(*mum));
            if (!pm) {
                why = "sub-package " + base + " does not parse";
                return std::nullopt;
            }
            if (pm->parent && !parent_applies(*pm->parent, os)) continue;
            for (const PackageUpdate& u : pm->updates)
                for (const Identity& c : u.components) roots.push_back(c);
            plan.packages.push_back({std::move(*pm), *mum, find_name(files, base + ".cat").value_or(std::string{})});
        }
        for (const Identity& c : update.components) roots.push_back(c);
    }
    if (roots.empty()) {
        why = "no sub-package of the package applies to this Windows edition";
        return std::nullopt;
    }

    std::set<std::string> seen;
    std::vector<Identity> pending = roots;
    while (!pending.empty()) {
        const Identity id = pending.back();
        pending.pop_back();
        const std::string k = identity_key(id);
        if (!seen.insert(k).second) continue;
        const auto it = by_identity.find(k);
        if (it == by_identity.end()) {
            why = "component " + id.name + " " + id.version + " " + id.architecture + " is not in the package";
            return std::nullopt;
        }
        for (const Identity& d : it->second.manifest.install_dependencies) pending.push_back(d);
        plan.components.push_back(it->second);
    }
    std::sort(plan.components.begin(), plan.components.end(),
              [](const PlannedComponent& a, const PlannedComponent& b) { return NameLess{}(a.key, b.key); });
    return plan;
}

bool apply_install(const InstallPlan& plan, const PackageFiles& files, capsule::Vfs& vfs,
                   capsule::Registry& registry, InstallReport& report) {
    Placer placer(vfs);
    const std::string winsxs = placer.directory("C:\\Windows\\WinSxS");
    const std::string manifests_dir = placer.directory("C:\\Windows\\WinSxS\\Manifests");
    if (winsxs.empty() || manifests_dir.empty()) {
        report.errors.push_back("C:\\Windows\\WinSxS has no host location in this capsule");
        return false;
    }
    const auto fail = [&](std::string message) { report.errors.push_back(std::move(message)); };

    for (const PlannedComponent& pc : plan.components) {
        const ComponentManifest& m = pc.manifest;
        ++report.components;
        for (const std::string& u : m.unhandled) add_unhandled(report, u);

        const auto manifest_bytes = files.find(pc.key + ".manifest");
        if (manifest_bytes == files.end() ||
            !Placer::write_file(join(manifests_dir, pc.key + ".manifest"), manifest_bytes->second)) {
            fail("could not stage the manifest of " + pc.key);
            continue;
        }

        Variables vars;
        vars.wow64_component = is_wow64_component(m.identity);

        // Stage the payload, then project it.
        std::optional<std::string> gac_dir;
        for (const FileEntry& f : m.files)
            if (f.gac && !gac_dir) gac_dir = gac_directory(m, f);
        if (std::any_of(m.files.begin(), m.files.end(), [](const FileEntry& f) { return f.gac; }) && !gac_dir)
            fail(pc.key + ": a gac file of an architecture with no GAC");

        const std::string store = m.files.empty() ? std::string{} : placer.directory("C:\\Windows\\WinSxS\\" + pc.key);
        for (const FileEntry& f : m.files) {
            const auto payload = files.find(pc.key + "\\" + f.name);
            if (payload == files.end()) {
                fail(pc.key + ": payload " + f.name + " is missing");
                continue;
            }
            if (store.empty()) {
                fail(pc.key + ": the component store directory could not be made");
                continue;
            }
            std::string name = f.name;
            std::replace(name.begin(), name.end(), '\\', '/');
            const std::string staged = join(store, name);
            if (name.find('/') != std::string::npos) (void)placer.directory("C:\\Windows\\WinSxS\\" + pc.key + "\\" +
                                                                            f.name.substr(0, f.name.rfind('\\')));
            if (!Placer::write_file(staged, payload->second)) {
                fail(pc.key + ": could not stage " + f.name);
                continue;
            }
            ++report.files;
            std::vector<std::string> targets;
            if (!f.destination.empty()) {
                std::string unknown;
                const auto dest = expand(f.destination, vars, &unknown);
                if (!dest) {
                    fail(pc.key + ": unknown manifest variable $(" + unknown + ")");
                    continue;
                }
                targets.push_back(*dest);
            }
            if (gac_dir) targets.push_back("C:\\Windows\\Microsoft.NET\\assembly\\" + *gac_dir);
            for (const std::string& t : targets) {
                const usize sep = f.name.rfind('\\');
                const std::string dir = sep == std::string::npos ? t : t + "\\" + f.name.substr(0, sep);
                const std::string host_dir = placer.directory(dir);
                const std::string leaf = sep == std::string::npos ? f.name : f.name.substr(sep + 1);
                if (host_dir.empty() || !Placer::project(staged, join(host_dir, leaf), payload->second)) {
                    fail(pc.key + ": could not place " + f.name + " in " + t);
                    continue;
                }
                ++report.projections;
            }
        }

        for (const std::string& d : m.directories) {
            std::string unknown;
            const auto dir = expand(d, vars, &unknown);
            if (!dir) {
                fail(pc.key + ": unknown manifest variable $(" + unknown + ")");
            } else if (placer.directory(*dir).empty()) {
                fail(pc.key + ": could not create " + *dir);
            }
        }

        const capsule::RegView view = vars.wow64_component ? capsule::RegView::Wow32 : capsule::RegView::Native64;
        for (const RegistryKeyEntry& k : m.registry_keys) {
            const auto target = registry_target(k.key_name);
            if (!target) {
                fail(pc.key + ": registry root of " + k.key_name + " is not a machine root");
                continue;
            }
            const capsule::RegHandle root = registry.view_root(target->first, view);
            auto key = registry.open_key(root, target->second, /*create=*/true, view);
            if (key.is_err()) {
                fail(pc.key + ": could not create " + k.key_name);
                continue;
            }
            for (const RegistryValueEntry& v : k.values) {
                std::string why;
                const auto value = registry_value(v, vars, why);
                if (!value) {
                    fail(pc.key + ": " + k.key_name + " " + v.name + ": " + why);
                    continue;
                }
                if (registry.set_value(key.value(), widen_ascii(v.name), *value).is_err()) {
                    fail(pc.key + ": could not set " + k.key_name + " " + v.name);
                    continue;
                }
                ++report.registry_values;
            }
            registry.close_key(key.value());
        }
    }
    add_unhandled(report, "CBS package database (Component Based Servicing registry)");

    const std::string packages_dir = placer.directory("C:\\Windows\\servicing\\Packages");
    if (packages_dir.empty()) {
        fail("C:\\Windows\\servicing\\Packages has no host location in this capsule");
        return false;
    }
    for (const InstallPlan::SubPackage& sp : plan.packages) {
        const std::string base = join(packages_dir, package_servicing_name(sp.manifest.identity));
        if (!Placer::write_file(base + ".mum", files.at(sp.mum)) ||
            (!sp.cat.empty() && !Placer::write_file(base + ".cat", files.at(sp.cat))))
            fail("could not record package " + package_servicing_name(sp.manifest.identity));
    }
    if (!report.errors.empty()) return false;
    const std::string base = join(packages_dir, package_servicing_name(plan.root.identity));
    if (!plan.root_cat.empty() && !Placer::write_file(base + ".cat", files.at(plan.root_cat))) {
        fail("could not record the package catalog");
        return false;
    }
    if (!Placer::write_file(base + ".mum", files.at(plan.root_mum))) {
        fail("could not record the package");
        return false;
    }
    return true;
}

}  // namespace vitreo::winapi::servicing
