// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
/// @file mscoree_shim.cpp
/// @brief mscoree.dll shim: locating and binding mscoreei.dll (see header).

#include "winapi/system/mscoree/mscoree_shim.hpp"

#include <array>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::mscoree {

namespace {

#define MSCOREE_EXPORT(ord, name, bytes) ShimExport{ord, name, bytes},
constexpr ShimExport kExportsX86[] = {
#define MSCOREE_EXPORTS_X86
#include "winapi/system/mscoree/mscoree_exports.inc"
#undef MSCOREE_EXPORTS_X86
};
constexpr ShimExport kExportsX64[] = {
#define MSCOREE_EXPORTS_X64
#include "winapi/system/mscoree/mscoree_exports.inc"
#undef MSCOREE_EXPORTS_X64
};
#undef MSCOREE_EXPORT

std::string narrow(const std::u16string& s) {
    std::string out;
    for (char16_t c : s) out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return out;
}

/// A Policy\v4.0 value name is a decimal build number.
std::optional<u32> parse_build(const std::u16string& s) {
    if (s.empty() || s.size() > 9) return std::nullopt;
    u32 v = 0;
    for (char16_t c : s) {
        if (c < u'0' || c > u'9') return std::nullopt;
        v = v * 10 + static_cast<u32>(c - u'0');
    }
    return v;
}

}  // namespace

std::span<const ShimExport> shim_exports(bool is_64bit) {
    if (is_64bit) return {kExportsX64, std::size(kExportsX64)};
    return {kExportsX86, std::size(kExportsX86)};
}

ExportRole export_role(const ShimExport& e) {
    if (e.name[0] == '\0') {
        return e.ordinal == 142 ? ExportRole::GetVersionExW : ExportRole::ForwardByOrdinal;
    }
    if (std::strcmp(e.name, "_CorImageUnloading") == 0) return ExportRole::ImageUnloading;
    if (std::strcmp(e.name, "_CorValidateImage") == 0) return ExportRole::ValidateImage;
    return ExportRole::ForwardByName;
}

std::optional<std::u16string> implementation_path(ShimHost& host) {
    std::u16string root;
    if (auto env = host.environment_variable(u"COMPlus_InstallRoot"); env && !env->empty()) {
        root = *env;
    } else {
        root = host.windows_directory() +
               (host.is_64bit() ? u"\\Microsoft.NET\\Framework64\\" : u"\\Microsoft.NET\\Framework\\");
    }
    if (root.back() != u'\\') root.push_back(u'\\');

    std::optional<u32> best;
    for (const auto& name : host.policy_v4_builds()) {
        if (auto b = parse_build(name); b && (!best || *b > *best)) best = b;
    }
    if (!best) return std::nullopt;
    std::u16string build;
    for (char c : std::to_string(*best)) build.push_back(static_cast<char16_t>(c));
    return root + u"v4.0." + build + u"\\mscoreei.dll";
}

bool microsoft_can_run(const ExeRuntimeFacts& facts) {
    const bool wants_v4 = facts.config_supports_v4 || facts.metadata_version.rfind("v4", 0) == 0;
    // Every binding goes through the .NET 4 shim implementation on Windows 8+.
    return facts.net4_installed && (wants_v4 || facts.built_for_installed);
}

ExeRuntime choose_exe_runtime(const ExeRuntimeFacts& facts) {
    if (microsoft_can_run(facts) || !facts.mono_installed) return ExeRuntime::Microsoft;
    return ExeRuntime::Mono;
}

std::string runtime_needed_line(const ExeRuntimeFacts& facts, bool is_64bit, std::string_view image) {
    if (microsoft_can_run(facts) || facts.mono_installed) return {};
    std::string line = "[vitreo] runtime-needed: mono arch=";
    line += is_64bit ? "x64" : "x86";
    line += " clr=";
    line += facts.metadata_version;
    line += " image=";
    line += image;
    return line;
}

bool config_supports_v4(std::string_view xml) {
    constexpr std::string_view kElement = "<supportedRuntime";
    usize at = 0;
    while (at < xml.size()) {
        if (xml.compare(at, 4, "<!--") == 0) {
            const usize end = xml.find("-->", at + 4);
            if (end == std::string_view::npos) return false;
            at = end + 3;
            continue;
        }
        if (xml.compare(at, kElement.size(), kElement) == 0) {
            const usize close = xml.find('>', at);
            const std::string_view element = xml.substr(at, close == std::string_view::npos ? xml.size() - at : close - at);
            usize v = element.find("version");
            while (v != std::string_view::npos) {
                usize q = v + 7;
                while (q < element.size() && (element[q] == ' ' || element[q] == '\t' || element[q] == '\r' || element[q] == '\n')) ++q;
                if (q < element.size() && element[q] == '=') {
                    ++q;
                    while (q < element.size() && (element[q] == ' ' || element[q] == '\t')) ++q;
                    if (q + 2 < element.size() && (element[q] == '"' || element[q] == '\'') &&
                        (element[q + 1] == 'v' || element[q + 1] == 'V') && element[q + 2] == '4') {
                        return true;
                    }
                }
                v = element.find("version", v + 7);
            }
            at += kElement.size();
            continue;
        }
        ++at;
    }
    return false;
}

MscoreeShim::State MscoreeShim::state() const {
    std::lock_guard lock(mutex_);
    return state_;
}

void MscoreeShim::on_cleanup() {
    std::lock_guard lock(mutex_);
    state_ = State::CleanedUp;
    targets_.clear();
}

void MscoreeShim::on_runtime_string(std::u16string value) {
    std::lock_guard lock(mutex_);
    runtime_string_ = std::move(value);
}

void MscoreeShim::bind(ShimHost& host) {
    const auto path = implementation_path(host);
    if (!path) {
        std::fprintf(stderr,
                     "[vitreo] mscoree: no .NET Framework 4 is installed in this capsule "
                     "(HKLM\\SOFTWARE\\Microsoft\\.NETFramework\\Policy\\v4.0 names no build); "
                     "managed code cannot run (CLR_E_SHIM_RUNTIMEEXPORT)\n");
        state_ = State::Failed;
        return;
    }
    const u64 impl = host.load_library(*path);
    if (impl == 0) {
        std::fprintf(stderr, "[vitreo] mscoree: cannot load the shim implementation %s; "
                     "managed code cannot run (CLR_E_SHIM_RUNTIMEEXPORT)\n", narrow(*path).c_str());
        state_ = State::Failed;
        return;
    }
    const u64 register_cb = host.get_proc_address(impl, "RegisterShimImplCallback");
    const u64 register_cleanup = host.get_proc_address(impl, "RegisterShimImplCleanupCallback");
    const u64 set_instance = host.get_proc_address(impl, "SetShellShimInstance");
    if (register_cb == 0 && register_cleanup == 0) {
        std::fprintf(stderr, "[vitreo] mscoree: %s exports neither RegisterShimImplCallback nor "
                     "RegisterShimImplCleanupCallback; unloading it\n", narrow(*path).c_str());
        host.free_library(impl);
        state_ = State::Failed;
        return;
    }
    if (set_instance != 0) (void)host.call(set_instance, {host.shim_instance()});
    // Bound before the callbacks are registered: mscoreei may call back.
    impl_ = impl;
    state_ = State::Bound;
    if (register_cb != 0) {
        (void)host.call(register_cb, {cleanup_cb_, runtime_string_cb_});
    } else {
        (void)host.call(register_cleanup, {cleanup_cb_});
    }
}

u64 MscoreeShim::forward_target(ShimHost& host, const ShimExport& e) {
    std::lock_guard lock(mutex_);
    if (state_ == State::Unbound) bind(host);
    if (state_ != State::Bound) return 0;
    if (auto it = targets_.find(e.ordinal); it != targets_.end()) return it->second;
    u64 target = 0;
    switch (export_role(e)) {
        case ExportRole::ForwardByName:
            target = host.get_proc_address(impl_, e.name);
            break;
        case ExportRole::ForwardByOrdinal:
            target = host.get_proc_address_ordinal(impl_, e.ordinal);
            break;
        default:
            return 0;
    }
    targets_[e.ordinal] = target;
    return target;
}

}  // namespace vitreo::winapi::mscoree
