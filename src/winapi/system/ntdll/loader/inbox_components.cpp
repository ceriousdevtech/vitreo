// SPDX-License-Identifier: LGPL-2.1-only
/// @file inbox_components.cpp
/// @brief On-demand install of Microsoft's own system DLLs (see the header).

#include "winapi/system/ntdll/loader/inbox_components.hpp"

#include "winapi/system/ntdll/loader/burn_bundle.hpp"

#include "capsule/vfs/vfs.hpp"
#include "core/compression/cabinet.hpp"
#include "core/compression/seven_zip.hpp"
#include "core/compression/zip.hpp"
#include "platform/macos/http_client.hpp"
#include "vitreo/case_fold.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>

namespace vitreo::winapi::inline ntdll {

namespace {

// Windows SDK 10.0.28000 installer cabinets ("Redist\D3D\<arch>\
// d3dcompiler_47.dll", file version 10.0.28000.2705). The member names are
// the installer's file keys.
constexpr std::string_view kD3dCompilerX64Url =
    "https://download.microsoft.com/download/38ab8f6d-3676-4860-ae84-3361308b9d7f/"
    "KIT_BUNDLE_WINDOWSSDK_MEDIACREATION/Installers/61d57a7a82309cd161a854a6f4619e52.cab";
constexpr std::string_view kD3dCompilerX86Url =
    "https://download.microsoft.com/download/38ab8f6d-3676-4860-ae84-3361308b9d7f/"
    "KIT_BUNDLE_WINDOWSSDK_MEDIACREATION/Installers/2630bae9681db6a9f6722366f47d055c.cab";

// Debugging Tools for Windows from the same SDK: the cabinets of "X64 Debuggers And
// Tools-x64_en-us.msi" / "X86 Debuggers And Tools-x86_en-us.msi" (Installers/ of
// the SDK layout; the MSIs embed them, and each is also published on its own).
// DbgEng.dll imports DbgModel.dll, so both come from the one cabinet. Cabinet
// SHA-256 as downloaded: x64
// b051f46dc2b82cf0b2a60340c5519c3247adc93f473faf70b3ca2fe3684deed9, x86
// e82c588e6daa5dad0f938d0dde6917b596840eefb8c39d0620a4db05fcde0943; each member is
// checked on its own SHA-256 below.
constexpr std::string_view kDebuggersX64Url =
    "https://download.microsoft.com/download/38ab8f6d-3676-4860-ae84-3361308b9d7f/"
    "KIT_BUNDLE_WINDOWSSDK_MEDIACREATION/Installers/4ac48dbdddbc8ce04721f519b9cf1698.cab";
constexpr std::string_view kDebuggersX86Url =
    "https://download.microsoft.com/download/38ab8f6d-3676-4860-ae84-3361308b9d7f/"
    "KIT_BUNDLE_WINDOWSSDK_MEDIACREATION/Installers/437e52bd67ebe977a8957439db5ecf75.cab";

// Microsoft.ICU.ICU4C.Runtime.win-{x64,x86} 72.1.0.3 (author Microsoft,
// MIT / Unicode licence; "pre-built binaries of MS-ICU", commit 807b1bee):
// the ICU 72 build whose `<name>_72` exports Vitreo's icu.dll forwards to
// (winapi/system/icu). Package SHA-256 at the time of recording: x64
// ad67e8b8b3d519eaf15d4969a32814cf6e34b81d730f4074b424c69a4ea34cf1, x86
// c38fd0a5aca44a65ca5c04b57aca0a9a65cb45122a2a5a7094add27d8c2d2408; each
// member is checked on its own SHA-256 below.
constexpr std::string_view kIcuX64Url =
    "https://api.nuget.org/v3-flatcontainer/microsoft.icu.icu4c.runtime.win-x64/72.1.0.3/"
    "microsoft.icu.icu4c.runtime.win-x64.72.1.0.3.nupkg";
constexpr std::string_view kIcuX86Url =
    "https://api.nuget.org/v3-flatcontainer/microsoft.icu.icu4c.runtime.win-x86/72.1.0.3/"
    "microsoft.icu.icu4c.runtime.win-x86.72.1.0.3.nupkg";

// Microsoft Visual C++ v14 Redistributable (Visual Studio 2015 and later; Learn,
// "Microsoft Visual C++ Redistributable latest supported downloads"): what
// https://aka.ms/vc14/vc_redist.{x64,x86}.exe led to when this was recorded.
constexpr std::string_view kVisualCppVersion = "14.52.37025.0";
constexpr std::string_view kVisualCppX64Url =
    "https://download.visualstudio.microsoft.com/download/pr/"
    "c5d455ba-0384-409f-a5c4-c8faba4b0205/"
    "7ACA0477C32519E54D888102ECF02495C8C05F83D61858A73BF75958DDC29835/VC_redist.x64.exe";
constexpr std::string_view kVisualCppX64Sha256 =
    "7aca0477c32519e54d888102ecf02495c8c05f83d61858a73bf75958ddc29835";
constexpr std::string_view kVisualCppX86Url =
    "https://download.visualstudio.microsoft.com/download/pr/"
    "9b86116f-5f77-4f8f-8eba-bcea3cbdddc6/"
    "067B997E8E2D444EDA6F5ADCE816FCAB23154192C4C04F8EEBB24B01A757F4BF/VC_redist.x86.exe";
constexpr std::string_view kVisualCppX86Sha256 =
    "067b997e8e2d444eda6f5adce816fcab23154192c4c04f8eebb24b01a757f4bf";

constexpr InboxComponent kComponents[] = {
    {"d3dcompiler_47.dll", true, InboxArchive::Cabinet, kD3dCompilerX64Url,
     "fil3585cb2ea5db13cc0838f8d06b5c9679",
     "3e56c1a0867aa04cbca948b3664fcac5d51275865cd044a45a3fd6ce636ee914", "10.0.28000.2705"},
    {"d3dcompiler_47.dll", false, InboxArchive::Cabinet, kD3dCompilerX86Url,
     "fila319f706acfa16d6707473ebf29bdc7f",
     "196e80f5186053e0bb5dbff1f98bc6f1dc1be972c0cca9bec40806c7a8cf5594", "10.0.28000.2705"},
    {"dbgeng.dll", true, InboxArchive::Cabinet, kDebuggersX64Url,
     "fil50e45ae7343b73937f8837dcec2de02d",
     "b32b5624a0e9228edd41c3908886bc2a1900aaf0f97bddadc28f91267aa1a09e", "10.0.28000.2705"},
    {"dbgmodel.dll", true, InboxArchive::Cabinet, kDebuggersX64Url,
     "fil53b434da7d1e8fc3b17882dc73c7399f",
     "4e1d8ac65e2ce72b762617fe02f04036a41441e20e46a2202a7501d4e976053e", "10.0.28000.2705"},
    {"dbgeng.dll", false, InboxArchive::Cabinet, kDebuggersX86Url,
     "fil43ebda97ee0f7a41314ca6f10c58b3a3",
     "95c041f8ccb11a88026b372a0ddea924535ed7665d2b5c1aa9742de3f591be0e", "10.0.28000.2705"},
    {"dbgmodel.dll", false, InboxArchive::Cabinet, kDebuggersX86Url,
     "filebae71519eb8b4d965bd45ea51525f48",
     "8ff65fc04350aed5495f1210e20b390942950bfda672f5821fd42b5604e93b37", "10.0.28000.2705"},
    {"icuuc72.dll", true, InboxArchive::Zip, kIcuX64Url, "runtimes/win-x64/native/icuuc72.dll",
     "f5321b0e75d75eb6de4470239072b4e954857956f394198e016d2a9fd010c041", "72.1.0.3"},
    {"icuin72.dll", true, InboxArchive::Zip, kIcuX64Url, "runtimes/win-x64/native/icuin72.dll",
     "f0724ecc0fc1338b10373ac1352fc03177d955f9f9871a12bc734f1e8807ea95", "72.1.0.3"},
    {"icudt72.dll", true, InboxArchive::Zip, kIcuX64Url, "runtimes/win-x64/native/icudt72.dll",
     "81639a4c9f64823b96efa065563d543d39c15219c74963474ee1b38683b14943", "72.1.0.3"},
    {"icuuc72.dll", false, InboxArchive::Zip, kIcuX86Url, "runtimes/win-x86/native/icuuc72.dll",
     "83423bbf26e49acae4c21f0fccd07c0aa0d5dc9e643276c463a34bc1644f040f", "72.1.0.3"},
    {"icuin72.dll", false, InboxArchive::Zip, kIcuX86Url, "runtimes/win-x86/native/icuin72.dll",
     "1439baacbb87fa45d19ca9710d45ff726036808ccb64b1fc014d305d7a09d92a", "72.1.0.3"},
    {"icudt72.dll", false, InboxArchive::Zip, kIcuX86Url, "runtimes/win-x86/native/icudt72.dll",
     "c128609ac3084761f5640fb49d244e0df52b9fe72c8da3b5c17b6edc24de05e7", "72.1.0.3"},
#include "winapi/system/ntdll/loader/inbox_visual_cpp.inc"
};

std::string sha256_hex(std::span<const u8> bytes) {
    u8 digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest);
    static const char* kHex = "0123456789abcdef";
    std::string out;
    for (const u8 b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 15]);
    }
    return out;
}

bool file_exists(const std::string& host_path) {
    struct stat st{};
    return ::stat(host_path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

/// Write @p bytes to @p host_path so that no reader ever sees a partial file.
bool write_atomically(const std::string& host_path, std::span<const u8> bytes) {
    const std::string temp = host_path + ".vitreo-partial." + std::to_string(::getpid());
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    usize done = 0;
    while (done < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + done, bytes.size() - done);
        if (n <= 0) break;
        done += static_cast<usize>(n);
    }
    const bool ok = done == bytes.size() && ::fsync(fd) == 0;
    ::close(fd);
    if (!ok || ::rename(temp.c_str(), host_path.c_str()) != 0) {
        ::unlink(temp.c_str());
        return false;
    }
    return true;
}

/// The guest path a component belongs at, '\'-separated, lower-case.
std::string component_path_key(const InboxComponent& c) {
    std::string path = c.directory.empty() ? std::string("c:\\windows\\system32")
                                           : ascii_to_lower(c.directory);
    path += '\\';
    path += c.dll;
    return path;
}

/// One download, opened once for every component taken out of it: a 7z
/// member (the .NET installer's 228 MB cabinet at the end of a 2.5 GB solid
/// folder) is decoded once, not once per component.
class Package {
public:
    explicit Package(std::span<const u8> bytes) : bytes_(bytes) {}

    std::optional<std::vector<u8>> extract(const InboxComponent& component, std::string& why) {
        if (!component.archive_sha256.empty()) {
            if (!download_checked_) {
                download_checked_ = true;
                download_ok_ = sha256_hex(bytes_) == component.archive_sha256;
            }
            if (!download_ok_) {
                why = "the download's SHA-256 is not the recorded one";
                return std::nullopt;
            }
        }
        std::vector<u8> bytes;
        if (component.archive == InboxArchive::Cabinet) {
            auto file = cabinet_member(bytes_, component.member, why);
            if (!file) return std::nullopt;
            bytes = std::move(*file);
        } else if (component.archive == InboxArchive::Zip) {
            auto extracted = compression::zip::extract_member(bytes_, component.member);
            if (extracted.is_err()) {
                why = extracted.error() == Error::NotFound
                          ? "the package has no member " + std::string(component.member)
                          : "the package is not a readable ZIP archive";
                return std::nullopt;
            }
            bytes = std::move(extracted).value();
        } else if (component.archive == InboxArchive::BurnBundle) {
            OpenCabinet* cabinet = bundle_cabinet(component.member, why);
            if (cabinet == nullptr) return std::nullopt;
            auto file = cabinet->file(component.inner_member, why);
            if (!file) return std::nullopt;
            bytes = std::move(*file);
        } else {
            const std::vector<u8>* member = seven_zip_member(component.member, why);
            if (member == nullptr) return std::nullopt;
            if (component.inner_member.empty()) {
                bytes = *member;
            } else {
                auto file = cabinet_member(*member, component.inner_member, why);
                if (!file) return std::nullopt;
                bytes = std::move(*file);
            }
        }
        if (sha256_hex(bytes) != component.sha256) {
            why = "the file's SHA-256 is not the recorded one";
            return std::nullopt;
        }
        return bytes;
    }

private:
    /// A cabinet that several files are taken out of: each folder, the unit
    /// of compression, is decoded once.
    struct OpenCabinet {
        std::vector<u8> bytes;
        std::optional<compression::cabinet::Cabinet> cabinet;
        std::map<u16, std::vector<u8>> folders;

        std::optional<std::vector<u8>> file(std::string_view name, std::string& why) {
            why = "the cabinet has no usable member " + std::string(name);
            const auto* entry = cabinet->find_file(name);
            if (entry == nullptr || entry->spans_cabinets()) return std::nullopt;
            auto folder = folders.find(entry->folder_index);
            if (folder == folders.end()) {
                auto decoded = cabinet->extract_folder(entry->folder_index);
                if (decoded.is_err()) return std::nullopt;
                folder = folders.emplace(entry->folder_index, std::move(decoded).value()).first;
            }
            const auto slice = compression::cabinet::Cabinet::slice_file(*entry, folder->second);
            if (slice.is_err()) return std::nullopt;
            why.clear();
            return std::vector<u8>(slice.value().begin(), slice.value().end());
        }
    };

    /// The cabinet @p name out of the installer's payload: its containers
    /// after the first, which is the user interface.
    OpenCabinet* bundle_cabinet(std::string_view name, std::string& why) {
        if (auto it = cabinets_.find(std::string(name)); it != cabinets_.end()) return &it->second;
        const auto containers = burn_containers(bytes_);
        if (containers.size() < 2) {
            why = "the download is not an installer with cabinets";
            return nullptr;
        }
        for (usize i = 1; i < containers.size(); ++i) {
            auto member = cabinet_member(containers[i], name, why);
            if (!member) continue;
            OpenCabinet opened;
            opened.bytes = std::move(*member);
            auto parsed = compression::cabinet::Cabinet::parse(opened.bytes);
            if (parsed.is_err()) {
                why = "the installer's " + std::string(name) + " is not a cabinet";
                return nullptr;
            }
            opened.cabinet = std::move(parsed).value();
            return &cabinets_.emplace(std::string(name), std::move(opened)).first->second;
        }
        return nullptr;
    }

    static std::optional<std::vector<u8>> cabinet_member(std::span<const u8> cab,
                                                         std::string_view name, std::string& why) {
        auto parsed = compression::cabinet::Cabinet::parse(cab);
        if (parsed.is_err()) {
            why = "the download is not a cabinet";
            return std::nullopt;
        }
        auto extracted = parsed.value().extract_file_by_name(name);
        if (extracted.is_err()) {
            why = "the cabinet has no usable member " + std::string(name);
            return std::nullopt;
        }
        return std::move(extracted).value();
    }

    const std::vector<u8>* seven_zip_member(std::string_view name, std::string& why) {
        if (auto it = members_.find(std::string(name)); it != members_.end()) return &it->second;
        if (!archive_) {
            auto parsed = compression::seven_zip::Archive::parse(bytes_);
            if (parsed.is_err()) {
                why = "the download is not a 7z archive or installer";
                return nullptr;
            }
            archive_ = std::move(parsed).value();
        }
        auto extracted = archive_->extract(name);
        if (extracted.is_err()) {
            why = extracted.error() == Error::NotFound
                      ? "the archive has no member " + std::string(name)
                      : "the archive's member " + std::string(name) + " could not be decoded";
            return nullptr;
        }
        return &members_.emplace(std::string(name), std::move(extracted).value()).first->second;
    }

    std::span<const u8> bytes_;
    bool download_checked_ = false;
    bool download_ok_ = false;
    std::optional<compression::seven_zip::Archive> archive_;
    std::map<std::string, std::vector<u8>> members_;
    std::map<std::string, OpenCabinet> cabinets_;
};

/// "api.nuget.org" of "https://api.nuget.org/v3/...": where a download comes from,
/// for the log.
std::string_view host_of(std::string_view url) {
    if (const usize scheme = url.find("://"); scheme != std::string_view::npos)
        url.remove_prefix(scheme + 3);
    return url.substr(0, url.find('/'));
}

bool install(capsule::Vfs& vfs, const InboxComponent& component, bool is_64bit_process);

}  // namespace

const InboxComponent* find_inbox_component(std::string_view dll_name, bool is_64bit) noexcept {
    const std::string name = ascii_to_lower(dll_name);
    for (const InboxComponent& component : kComponents) {
        if (component.directory.empty() && component.dll == name &&
            component.is_64bit == is_64bit)
            return &component;
    }
    return nullptr;
}

const InboxComponent* find_inbox_component_at_path(std::string_view guest_path) noexcept {
    std::string key = ascii_to_lower(guest_path);
    std::replace(key.begin(), key.end(), '/', '\\');
    for (const InboxComponent& component : kComponents) {
        if (!component.directory.empty() && component_path_key(component) == key)
            return &component;
    }
    return nullptr;
}

std::vector<const InboxComponent*> inbox_package_components(const InboxComponent& component) {
    std::vector<const InboxComponent*> out;
    for (const InboxComponent& c : kComponents) {
        if (c.url != component.url) continue;
        // A file with its own directory has one place whatever the process;
        // a system-directory file only in the system directory of its bitness.
        if (!c.directory.empty() || c.is_64bit == component.is_64bit) out.push_back(&c);
    }
    return out;
}

std::optional<std::vector<u8>> extract_inbox_component(const InboxComponent& component,
                                                       std::span<const u8> archive,
                                                       std::string& why) {
    Package package(archive);
    return package.extract(component, why);
}

bool ensure_inbox_component(capsule::Vfs& vfs, std::string_view dll_name, bool is_64bit) {
    const InboxComponent* component = find_inbox_component(dll_name, is_64bit);
    return component != nullptr && install(vfs, *component, is_64bit);
}

bool ensure_inbox_component_at_path(capsule::Vfs& vfs, std::string_view guest_path,
                                    bool is_64bit_process) {
    const InboxComponent* component = find_inbox_component_at_path(guest_path);
    return component != nullptr && install(vfs, *component, is_64bit_process);
}

namespace {

/// Host directory of a component (created when missing), or empty.
std::string host_directory_of(capsule::Vfs& vfs, const InboxComponent& c) {
    const std::string guest_dir =
        c.directory.empty() ? std::string("C:\\Windows\\System32") : std::string(c.directory);
    // The directory is resolved, not the file: the file does not exist yet.
    const auto resolved = vfs.resolve_host_path(guest_dir);
    if (resolved.is_err()) return {};
    std::string directory = resolved.value();
    while (!directory.empty() && directory.back() == '/') directory.pop_back();
    for (usize i = 1; i <= directory.size(); ++i) {
        if (i == directory.size() || directory[i] == '/')
            (void)::mkdir(directory.substr(0, i).c_str(), 0755);
    }
    return directory;
}

bool install(capsule::Vfs& vfs, const InboxComponent& component, bool is_64bit_process) {
    const char* arch = component.is_64bit ? "x64" : "x86";
    const std::string directory = host_directory_of(vfs, component);
    if (directory.empty()) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "[vitreo] %s (%s) was not installed: its directory has no "
                                 "host location in this capsule\n",
                         std::string(component.dll).c_str(), arch);
        }
        return false;
    }
    const std::string host_path = directory + "/" + std::string(component.dll);
    if (file_exists(host_path)) return true;

    static std::mutex mutex;
    static std::set<const InboxComponent*> failed;
    std::lock_guard lock(mutex);
    if (failed.count(&component) != 0) return false;

    // One download at a time across the processes of a capsule: a browser
    // starts several helpers that all want the file at once.
    const std::string lock_path = host_path + ".vitreo-lock";
    const int lock_fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT, 0644);
    if (lock_fd >= 0) (void)::flock(lock_fd, LOCK_EX);
    const auto unlock = [&] {
        if (lock_fd < 0) return;
        // Removed while still held, so the directory keeps no trace of it; a
        // process already waiting on it re-checks for the file.
        ::unlink(lock_path.c_str());
        (void)::flock(lock_fd, LOCK_UN);
        ::close(lock_fd);
    };
    if (file_exists(host_path)) {   // another process installed it meanwhile
        unlock();
        return true;
    }

    std::fprintf(stderr, "[vitreo] %s (%s) is not in this capsule: fetching Microsoft's copy "
                         "from %s\n",
                 std::string(component.dll).c_str(), arch,
                 std::string(host_of(component.url)).c_str());
    std::string why;
    std::optional<std::vector<u8>> file;
    const auto response = platform::macos::http_request("GET", std::string(component.url));
    const bool downloaded = response.success && response.status_code == 200;
    std::optional<Package> package;
    if (!downloaded) {
        why = "the download failed (HTTP status " + std::to_string(response.status_code) + ")";
    } else {
        package.emplace(response.body);
        file = package->extract(component, why);
    }
    if (file && !write_atomically(host_path, *file)) {
        why = "its directory could not be written";
        file.reset();
    }
    // The package's other components: an ICU library loads its siblings
    // next, and the .NET installer holds both bitnesses, so install them
    // from this download instead of fetching it again.
    if (file) {
        for (const InboxComponent* sibling : inbox_package_components(component)) {
            if (sibling == &component) continue;
            // The system directory this process sees holds its own bitness only.
            if (sibling->directory.empty() && sibling->is_64bit != is_64bit_process) continue;
            const char* sibling_arch = sibling->is_64bit ? "x64" : "x86";
            const std::string sibling_dir = host_directory_of(vfs, *sibling);
            if (sibling_dir.empty()) continue;
            const std::string sibling_path = sibling_dir + "/" + std::string(sibling->dll);
            if (file_exists(sibling_path)) continue;
            std::string sibling_why;
            auto bytes = package->extract(*sibling, sibling_why);
            if (bytes && !write_atomically(sibling_path, *bytes)) {
                sibling_why = "its directory could not be written";
                bytes.reset();
            }
            if (!bytes) {
                std::fprintf(stderr, "[vitreo] %s (%s) was not installed: %s\n",
                             std::string(sibling->dll).c_str(), sibling_arch, sibling_why.c_str());
                continue;
            }
            std::fprintf(stderr, "[vitreo] installed Microsoft %s %s (%s) into %s\n",
                         std::string(sibling->dll).c_str(), std::string(sibling->version).c_str(),
                         sibling_arch,
                         sibling->directory.empty() ? "the capsule's system directory"
                                                    : std::string(sibling->directory).c_str());
        }
    }
    unlock();
    if (!file) {
        // A download that failed leaves every component of the package
        // without a source for the rest of this process.
        if (!downloaded) {
            for (const InboxComponent* c : inbox_package_components(component)) failed.insert(c);
        } else {
            failed.insert(&component);
        }
        std::fprintf(stderr, "[vitreo] %s (%s) was not installed: %s\n",
                     std::string(component.dll).c_str(), arch, why.c_str());
        return false;
    }
    std::fprintf(stderr, "[vitreo] installed Microsoft %s %s (%s) into %s\n",
                 std::string(component.dll).c_str(), std::string(component.version).c_str(), arch,
                 component.directory.empty() ? "the capsule's system directory"
                                             : std::string(component.directory).c_str());
    return true;
}

}  // namespace

}  // namespace vitreo::winapi::ntdll
