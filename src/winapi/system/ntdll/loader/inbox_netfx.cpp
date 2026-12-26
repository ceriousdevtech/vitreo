// SPDX-License-Identifier: LGPL-2.1-only
/// @file inbox_netfx.cpp
/// @brief On-demand install of Windows' .NET Framework 4.8 (see the header).

#include "winapi/system/ntdll/loader/inbox_netfx.hpp"

#include "capsule/registry/registry.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/compression/cabinet.hpp"
#include "core/compression/seven_zip.hpp"
#include "platform/macos/http_client.hpp"
#include "vitreo/case_fold.hpp"
#include "winapi/system/servicing/cbs_install.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace {

// Microsoft .NET Framework 4.8 offline installer, 4.8.4115.0 (the
// dotnet.microsoft.com "net48-offline-installer" link; 121,346,568 bytes).
constexpr std::string_view kInstallerUrl =
    "https://download.microsoft.com/download/f/3/a/f3a6af84-da23-40a5-8d1c-49cc10c8e76f/"
    "NDP48-x86-x64-AllOS-ENU.exe";
constexpr std::string_view kInstallerSha256 =
    "0a3a390c47e639d0f7fc65b21195fee6b7f65b066f80f70c60fab191d14b7e40";
// The installer's Windows 10 (1709+) x64 servicing package, Package_for_
// KB4486153 10.0.1.3106: .NET Framework 4.8 files 4.8.4110.0, NDP Release
// 528049 (345,928,167 bytes).
constexpr std::string_view kPackageMember = "x64-Windows10.0-KB4486153-x64.cab";
constexpr std::string_view kPackageSha256 =
    "dadda2bc2f975cde7d7459c68b721b52e09f0517697ccafd3f5a599ccbf4f768";
constexpr std::string_view kInstalledMark =
    "C:\\Windows\\servicing\\Packages\\Package_for_KB4486153~31bf3856ad364e35~amd64~~10.0.1.3106.mum";

/// The OS packages of a Windows 10 Enterprise x64 desktop (the identity
/// init_defaults.cpp presents, build 19041) that this package names as
/// parents: the edition, .NET 4's optional-component packages, the shared
/// .NET packages (all present on a stock Windows 11 desktop as well:
/// servicing\Packages) and the client feature packages that carry the
/// detection keys (their keys, "NET Framework Setup\OS Integration" v4 and
/// ".NETFramework\v1.0\SBSDisabled", are on a stock desktop). Not: WinPE,
/// Server Core and Server feature packages.
const servicing::OsPackage kDesktopPackages[] = {
    {"Microsoft-Windows-EnterpriseEdition", "10.0.19041.1"},
    {"Microsoft-Windows-NetFx4-OC-Package", "10.0.19041.1"},
    {"Microsoft-Windows-NetFx4-US-OC-Package", "10.0.19041.1"},
    {"Microsoft-Windows-NetFx-Shared-Misc", "10.0.19041.1"},
    {"Microsoft-Windows-NetFx-Shared-MOF-Client", "10.0.19041.1"},
    {"Microsoft-Windows-NetFx-Shared-Perfcounters-Client", "10.0.19041.1"},
    {"Microsoft-Windows-NetFx-Shared-Perfcounters-Extended", "10.0.19041.1"},
    {"Microsoft-Windows-NetFx-Shared-Typelibs", "10.0.19041.1"},
    {"Microsoft-Windows-Client-Features-Package00111", "10.0.19041.1"},
    {"Microsoft-Windows-Client-Features-WOW64-Package0017", "10.0.19041.1"},
};

std::string sha256_hex(std::span<const u8> bytes) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    // CC_LONG is 32 bits: feed large buffers in pieces.
    for (usize at = 0; at < bytes.size();) {
        const usize n = std::min<usize>(bytes.size() - at, 1u << 30);
        CC_SHA256_Update(&ctx, bytes.data() + at, static_cast<CC_LONG>(n));
        at += n;
    }
    u8 digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    static const char* kHex = "0123456789abcdef";
    std::string out;
    for (const u8 b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 15]);
    }
    return out;
}

bool exists(capsule::Vfs& vfs, std::string_view guest_path) {
    const bool was = capsule::Vfs::thread_redirection_disabled();
    capsule::Vfs::set_thread_redirection_disabled(true);
    const bool ok = vfs.stat(guest_path).is_ok();
    capsule::Vfs::set_thread_redirection_disabled(was);
    return ok;
}

std::string host_path(capsule::Vfs& vfs, std::string_view guest_path) {
    const bool was = capsule::Vfs::thread_redirection_disabled();
    capsule::Vfs::set_thread_redirection_disabled(true);
    auto r = vfs.resolve_host_path(guest_path);
    capsule::Vfs::set_thread_redirection_disabled(was);
    return r.is_ok() ? r.value() : std::string{};
}

void delete_tree(capsule::Registry& registry, capsule::RegHandle parent, const std::wstring& name,
                 capsule::RegView view) {
    auto key = registry.open_key(parent, name, false, view);
    if (key.is_err()) return;
    if (auto children = registry.enum_keys(key.value()); children.is_ok()) {
        for (const std::wstring& child : children.value()) delete_tree(registry, key.value(), child, view);
    }
    registry.close_key(key.value());
    (void)registry.delete_key(parent, name, view);
}

/// A .NET 4 presentation that is not Microsoft's (no clr.dll in a
/// Framework tree that exists, or NDP v4 keys without it) is removed before
/// the real component goes in: it could only come from an earlier Vitreo
/// that presented Mono as .NET 4.x.
void remove_stale_presentation(capsule::Vfs& vfs, capsule::Registry& registry) {
    struct Tree {
        const char* dir;
        capsule::RegView view;
    };
    for (const Tree t : {Tree{"C:\\Windows\\Microsoft.NET\\Framework64\\v4.0.30319", capsule::RegView::Native64},
                         Tree{"C:\\Windows\\Microsoft.NET\\Framework\\v4.0.30319", capsule::RegView::Wow32}}) {
        if (exists(vfs, std::string(t.dir) + "\\clr.dll")) continue;
        if (exists(vfs, t.dir)) {
            const std::string host = host_path(vfs, t.dir);
            std::error_code ec;
            if (!host.empty()) std::filesystem::remove_all(host, ec);
            std::fprintf(stderr, "[vitreo] removed a .NET Framework 4 tree that is not Microsoft's: %s\n", t.dir);
        }
        const capsule::RegHandle root = registry.view_root(capsule::HKEY_LOCAL_MACHINE, t.view);
        auto ndp = registry.open_key(root, L"SOFTWARE\\Microsoft\\NET Framework Setup\\NDP", false, t.view);
        if (ndp.is_ok()) {
            delete_tree(registry, ndp.value(), L"v4", t.view);
            delete_tree(registry, ndp.value(), L"v4.0", t.view);
            registry.close_key(ndp.value());
        }
    }
}

/// Take the package's files out of the installer and service them in.
bool install(capsule::Vfs& vfs, capsule::Registry& registry, std::string& why) {
    const auto started = std::chrono::steady_clock::now();
    std::fprintf(stderr, "[vitreo] .NET Framework 4.8 is part of Windows and not in this capsule: fetching "
                         "Microsoft's .NET Framework 4.8 installer from download.microsoft.com\n");
    std::fflush(stderr);
    std::vector<u8> package;
    {
        const auto response = platform::macos::http_request("GET", std::string(kInstallerUrl));
        if (!response.success || response.status_code != 200) {
            why = "the download failed (HTTP status " + std::to_string(response.status_code) + ")";
            return false;
        }
        if (sha256_hex(response.body) != kInstallerSha256) {
            why = "the installer's SHA-256 is not the recorded one";
            return false;
        }
        auto archive = compression::seven_zip::Archive::parse(response.body);
        if (archive.is_err()) {
            why = "the installer carries no readable 7z archive";
            return false;
        }
        auto member = archive.value().extract(kPackageMember);
        if (member.is_err()) {
            why = "the installer has no usable " + std::string(kPackageMember);
            return false;
        }
        package = std::move(member).value();
    }
    if (sha256_hex(package) != kPackageSha256) {
        why = "the servicing package's SHA-256 is not the recorded one";
        return false;
    }

    std::vector<std::vector<u8>> folders;
    servicing::PackageFiles files;
    {
        auto cab = compression::cabinet::Cabinet::parse(package);
        if (cab.is_err()) {
            why = "the servicing package is not a cabinet";
            return false;
        }
        const auto& c = cab.value();
        for (usize i = 0; i < c.folders().size(); ++i) {
            auto data = c.extract_folder(i);
            if (data.is_err()) {
                why = "a folder of the servicing package does not decode";
                return false;
            }
            folders.push_back(std::move(data).value());
        }
        for (const auto& f : c.files()) {
            if (f.spans_cabinets() || f.folder_index >= folders.size()) {
                why = "the servicing package spans cabinets";
                return false;
            }
            auto bytes = compression::cabinet::Cabinet::slice_file(f, folders[f.folder_index]);
            if (bytes.is_err()) {
                why = "a file of the servicing package is truncated";
                return false;
            }
            files.emplace(f.name, bytes.value());
        }
    }
    // The cabinet's own bytes are no longer needed: the files view the
    // decoded folders.
    std::vector<u8>().swap(package);

    auto plan = servicing::plan_install(files, kDesktopPackages, why);
    if (!plan) return false;

    remove_stale_presentation(vfs, registry);
    servicing::InstallReport report;
    const bool ok = servicing::apply_install(*plan, files, vfs, registry, report);
    if (!report.unhandled.empty()) {
        std::string list;
        for (const std::string& u : report.unhandled) list += (list.empty() ? "" : ", ") + u;
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED servicing: KB4486153 installed without running: %s\n",
                     list.c_str());
    }
    if (!ok) {
        why = report.errors.empty() ? "servicing failed" : report.errors.front();
        if (report.errors.size() > 1) why += " (and " + std::to_string(report.errors.size() - 1) + " more)";
        return false;
    }
    const auto seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::fprintf(stderr,
                 "[vitreo] installed Microsoft .NET Framework 4.8 (KB4486153, %zu packages, %zu components, "
                 "%zu files, %zu placements, %zu registry values) in %.1f s\n",
                 plan->packages.size(), report.components, report.files, report.projections,
                 report.registry_values, seconds);
    return true;
}

std::atomic<bool> g_installed{false};
std::atomic<bool> g_failed{false};
std::mutex g_mutex;
thread_local bool t_installing = false;

}  // namespace

bool netfx48_installed(capsule::Vfs& vfs) {
    if (g_installed.load(std::memory_order_acquire)) return true;
    if (!exists(vfs, kInstalledMark)) return false;
    g_installed.store(true, std::memory_order_release);
    return true;
}

bool ensure_netfx48(capsule::Vfs& vfs, capsule::Registry& registry) {
    if (netfx48_installed(vfs)) return true;
    if (t_installing || g_failed.load(std::memory_order_acquire)) return false;
    std::lock_guard lock(g_mutex);
    if (netfx48_installed(vfs)) return true;
    if (g_failed.load()) return false;
    t_installing = true;

    // One install at a time across the capsule's processes.
    const std::string servicing_dir = host_path(vfs, "C:\\Windows\\servicing");
    int lock_fd = -1;
    std::string lock_path;
    if (!servicing_dir.empty()) {
        (void)::mkdir(servicing_dir.c_str(), 0755);
        lock_path = servicing_dir + "/.vitreo-netfx48.lock";
        lock_fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT, 0644);
        if (lock_fd >= 0) (void)::flock(lock_fd, LOCK_EX);
    }
    bool ok = exists(vfs, kInstalledMark);
    std::string why;
    if (!ok) ok = install(vfs, registry, why);
    if (lock_fd >= 0) {
        ::unlink(lock_path.c_str());
        (void)::flock(lock_fd, LOCK_UN);
        ::close(lock_fd);
    }
    t_installing = false;
    if (!ok) {
        g_failed.store(true);
        std::fprintf(stderr, "[vitreo] .NET Framework 4.8 was not installed: %s\n", why.c_str());
        return false;
    }
    g_installed.store(true, std::memory_order_release);
    return true;
}

namespace {
std::atomic<capsule::Registry*> g_registry{nullptr};
}  // namespace

void set_netfx48_registry(capsule::Registry* registry) noexcept { g_registry.store(registry); }

bool ensure_netfx48_for_path(capsule::Vfs& vfs, std::string_view guest_path) {
    std::string p = ascii_to_lower(guest_path);
    for (char& c : p)
        if (c == '/') c = '\\';
    if (p.rfind("c:\\windows\\microsoft.net\\", 0) != 0) return false;
    capsule::Registry* registry = g_registry.load();
    return registry != nullptr && ensure_netfx48(vfs, *registry);
}

bool is_netfx_registry_path(std::wstring_view physical_path) noexcept {
    std::wstring p = ascii_to_lower(physical_path);
    constexpr std::wstring_view kMachine = L"hkey_local_machine\\software\\";
    if (p.rfind(kMachine, 0) != 0) return false;
    std::wstring_view rest = std::wstring_view(p).substr(kMachine.size());
    constexpr std::wstring_view kWow = L"wow6432node\\";
    if (rest.rfind(kWow, 0) == 0) rest.remove_prefix(kWow.size());
    for (const std::wstring_view prefix : {std::wstring_view(L"microsoft\\net framework setup"),
                                           std::wstring_view(L"microsoft\\.netframework")}) {
        if (rest.rfind(prefix, 0) == 0 && (rest.size() == prefix.size() || rest[prefix.size()] == L'\\'))
            return true;
    }
    return false;
}

}  // namespace vitreo::winapi::ntdll
