// SPDX-License-Identifier: LGPL-2.1-only
/// @file guest_app_bundle.cpp
/// @brief Guest bundle Info.plist text and the learned "game" marker.

#include "platform/macos/guest_app_bundle.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <system_error>

namespace vitreo::platform {

namespace {

constexpr std::string_view kGameKeys =
    // Apple: LSApplicationCategoryType public.app-category.games is what
    // makes macOS treat the app as a game; LSSupportsGameMode (macOS 26) and
    // GCSupportsGameMode (macOS 14) make Game Mode available to it.
    "<key>LSApplicationCategoryType</key>"
    "<string>public.app-category.games</string>\n"
    "<key>LSSupportsGameMode</key><true/>\n"
    "<key>GCSupportsGameMode</key><true/>\n";

constexpr std::string_view kDictEnd = "</dict></plist>";

std::string lower_ascii(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

}  // namespace

std::string plist_xml_escape(std::string_view text) {
    std::string escaped;
    escaped.reserve(text.size());
    for (const char ch : text) {
        switch (ch) {
            case '&': escaped += "&amp;"; break;
            case '<': escaped += "&lt;"; break;
            case '>': escaped += "&gt;"; break;
            case '"': escaped += "&quot;"; break;
            case '\'': escaped += "&apos;"; break;
            default: escaped.push_back(ch); break;
        }
    }
    return escaped;
}

std::string guest_bundle_info_plist(const GuestBundlePlist& plist) {
    const std::string name = plist_xml_escape(plist.display_name);
    const std::string executable = plist_xml_escape(plist.executable);
    std::ostringstream out;
    out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
           "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        << "<plist version=\"1.0\"><dict>\n"
        << "<key>CFBundleDisplayName</key><string>" << name << "</string>\n"
        << "<key>CFBundleExecutable</key><string>" << executable
        << "</string>\n"
        << "<key>CFBundleIdentifier</key><string>"
        << plist_xml_escape(plist.identifier) << "</string>\n"
        << (plist.icon_file.empty()
                ? std::string()
                : "<key>CFBundleIconFile</key><string>" +
                      plist_xml_escape(plist.icon_file) + "</string>\n")
        << "<key>CFBundleName</key><string>" << name << "</string>\n"
        // Windows.Devices.Bluetooth reports the host radio, and macOS
        // TCC terminates a process that reaches CoreBluetooth with no
        // declared purpose. Declaring it here is what lets a guest see
        // the real adapter instead of "no radio".
        << "<key>NSBluetoothAlwaysUsageDescription</key><string>" << name
        << " uses Bluetooth to reach devices the Windows application "
           "asks for.</string>\n"
        // Windows audio capture (waveIn, DirectSound capture, WASAPI
        // eCapture) records from the host microphone. macOS TCC asks
        // the user once and terminates a process that opens audio input
        // without a declared purpose.
        << "<key>NSMicrophoneUsageDescription</key><string>" << name
        << " records from the microphone when the Windows application "
           "asks for audio input.</string>\n"
        // Windows has no App Transport Security: WinHTTP, WinInet and
        // crypt32's root auto-update fetch plain http:// URLs, which
        // NSURLSession refuses (-1022) once a bundle declares no exception.
        << "<key>NSAppTransportSecurity</key><dict>"
           "<key>NSAllowsArbitraryLoads</key><true/></dict>\n"
        << "<key>CFBundlePackageType</key><string>APPL</string>\n"
        << "<key>CFBundleVersion</key><string>1</string>\n";
    if (plist.game) {
        out << kGameKeys;
    } else if (plist.accessory) {
        out << "<key>LSUIElement</key><true/>\n";
    }
    out << kDictEnd << "\n";
    return out.str();
}

bool imports_name_graphics_runtime(
    std::span<const std::string> dll_names) noexcept {
    static constexpr std::string_view kRuntimes[] = {
        "d3d8", "d3d9", "d3d10", "d3d10_1", "d3d11", "d3d12", "ddraw"};
    for (const std::string& raw : dll_names) {
        std::string name = lower_ascii(raw);
        if (name.size() > 4 && name.compare(name.size() - 4, 4, ".dll") == 0) {
            name.resize(name.size() - 4);
        }
        for (const std::string_view runtime : kRuntimes) {
            if (name == runtime) return true;
        }
    }
    return false;
}

std::filesystem::path guest_bundle_from_wrapper(
    const std::filesystem::path& wrapper) {
    const std::filesystem::path macos = wrapper.parent_path();
    const std::filesystem::path contents = macos.parent_path();
    const std::filesystem::path bundle = contents.parent_path();
    if (macos.filename() != "MacOS" || contents.filename() != "Contents" ||
        bundle.extension() != ".app") {
        return {};
    }
    return bundle;
}

bool guest_bundle_has_game_marker(const std::filesystem::path& bundle) {
    std::error_code ec;
    return !bundle.empty() &&
           std::filesystem::exists(
               bundle / "Contents" / std::string(kGuestGameMarkerName), ec) &&
           !ec;
}

std::string with_game_mode_keys(std::string_view plist) {
    std::string out(plist);
    // A game is a foreground app: an agent (LSUIElement) bundle is not one
    // Launch Services hands Game Mode to.
    for (const std::string_view agent :
         {std::string_view("<key>LSUIElement</key><true/>\n"),
          std::string_view("<key>LSUIElement</key><true/>")}) {
        for (size_t at = out.find(agent); at != std::string::npos;
             at = out.find(agent)) {
            out.erase(at, agent.size());
        }
    }
    if (out.find("<key>LSApplicationCategoryType</key>") != std::string::npos) {
        return out;
    }
    const size_t end = out.rfind(kDictEnd);
    if (end == std::string::npos) return std::string(plist);
    out.insert(end, kGameKeys);
    return out;
}

void register_guest_bundle(const std::filesystem::path& bundle) {
    const std::string path = bundle.string();
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        kCFAllocatorDefault, reinterpret_cast<const UInt8*>(path.data()),
        static_cast<CFIndex>(path.size()), true);
    if (url == nullptr) return;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    const OSStatus status = LSRegisterURL(url, true);
#pragma clang diagnostic pop
    CFRelease(url);
    if (status != noErr) {
        std::fprintf(stderr, "[vitreo] LSRegisterURL(%s) failed: %d\n",
                     path.c_str(), static_cast<int>(status));
    }
}

bool mark_guest_bundle_as_game(const std::filesystem::path& bundle,
                               bool register_with_launch_services) {
    namespace fs = std::filesystem;
    if (bundle.empty()) return false;
    const fs::path contents = bundle / "Contents";
    std::error_code ec;
    if (!fs::is_directory(contents, ec)) return false;

    const fs::path marker = contents / std::string(kGuestGameMarkerName);
    if (!fs::exists(marker, ec)) {
        std::ofstream file(marker, std::ios::binary | std::ios::trunc);
        if (!file) return false;
        file << "Presented full screen through a GPU swap chain; the next "
                "launch declares this bundle a game.\n";
    }

    // The running process keeps the Info.plist it was launched with; adding
    // the keys (and dropping LSUIElement) now lets Launch Services see them
    // for this run as well. The process's own activation policy is AppKit's
    // and is set by the windowing layer (CocoaBridge::game_presentation_active).
    const fs::path plist_path = contents / "Info.plist";
    std::string text;
    {
        std::ifstream in(plist_path, std::ios::binary);
        if (in) {
            text.assign(std::istreambuf_iterator<char>(in),
                        std::istreambuf_iterator<char>());
        }
    }
    bool changed = false;
    if (!text.empty()) {
        const std::string updated = with_game_mode_keys(text);
        if (updated != text) {
            const fs::path temporary =
                contents / ("Info.plist." +
                            std::to_string(static_cast<int>(::getpid())) +
                            ".game");
            {
                std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
                out << updated;
                out.close();
                if (!out) {
                    (void)fs::remove(temporary, ec);
                    return fs::exists(marker, ec);
                }
            }
            fs::rename(temporary, plist_path, ec);
            if (ec) {
                (void)fs::remove(temporary, ec);
            } else {
                changed = true;
            }
        }
    }
    if (changed && register_with_launch_services) register_guest_bundle(bundle);
    return fs::exists(marker, ec);
}

namespace {
std::atomic<bool> g_noted_game{false};
}

bool guest_is_game() {
    if (g_noted_game.load(std::memory_order_acquire)) return true;
    static const bool declared = [] {
        CFBundleRef bundle = CFBundleGetMainBundle();
        return bundle != nullptr &&
               CFBundleGetValueForInfoDictionaryKey(
                   bundle, CFSTR("LSSupportsGameMode")) == kCFBooleanTrue;
    }();
    return declared;
}

void note_guest_bundle_is_game() {
    if (g_noted_game.exchange(true, std::memory_order_acq_rel)) return;
    const char* wrapper = std::getenv("VITREO_MACOS_APP_WRAPPER");
    if (wrapper == nullptr || wrapper[0] == '\0') return;
    auto* bundle = new std::filesystem::path(guest_bundle_from_wrapper(wrapper));
    if (bundle->empty()) {
        delete bundle;
        return;
    }
    // File I/O and Launch Services off the caller (the AppKit thread).
    dispatch_async_f(
        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), bundle, [](void* ctx) {
            std::unique_ptr<std::filesystem::path> path(
                static_cast<std::filesystem::path*>(ctx));
            const bool marked = mark_guest_bundle_as_game(*path, true);
            std::fprintf(stderr, "[vitreo] game mode: %s %s\n",
                         marked ? "marked" : "could not mark",
                         path->c_str());
        });
}

}  // namespace vitreo::platform
