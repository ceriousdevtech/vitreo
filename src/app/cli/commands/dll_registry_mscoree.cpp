// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// DLL registry part: mscoree.dll, the OS .NET runtime shim
// (winapi/system/mscoree/mscoree_shim.hpp).

#include "dll_registry_mscoree_internal.hpp"
#include "winapi/system/ntdll/loader/inbox_netfx.hpp"

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/pe/loader/cor_image.hpp"
#include "winapi/system/mscoree/mscoree_shim.hpp"

#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::cli {

namespace {

using winapi::mscoree::ExportRole;
using winapi::mscoree::MscoreeShim;
using winapi::mscoree::ShimExport;
using mscoree_detail::GuestShimHost;
using mscoree_detail::mono_install_root;
using mscoree_detail::read_capsule_file;
using mscoree_detail::to_utf8;

constexpr const char* kCleanupCallback = "VitreoShimImplCleanupCallback";
constexpr const char* kRuntimeStringCallback = "VitreoShimImplRuntimeStringCallback";

/// _CorExeMain for an EXE no Microsoft runtime in the capsule can run, when
/// Mono is installed: mono_main(argc, {"mono", <image>, <arguments>...}) in
/// this process, then ExitProcess with its result. False: not Mono's to run.
bool run_exe_on_mono(RuntimeContext& ctx, GuestShimHost& host, bool is64) {
    const std::string image(ctx.module_mgr.main_module_path());
    if (image.empty()) return false;
    const auto file = read_capsule_file(ctx.vfs, image);
    if (!file) return false;
    const auto cor = pe::read_cor_image(*file);
    if (!cor) return false;

    winapi::mscoree::ExeRuntimeFacts facts;
    facts.metadata_version = cor->metadata_version;
    if (const auto config = read_capsule_file(ctx.vfs, image + ".config")) {
        facts.config_supports_v4 = winapi::mscoree::config_supports_v4(
            std::string_view(reinterpret_cast<const char*>(config->data()), config->size()));
    }
    const auto implementation = winapi::mscoree::implementation_path(host);
    facts.net4_installed = implementation && ctx.vfs.stat(to_utf8(*implementation)).is_ok();
    {
        std::u16string version(facts.metadata_version.begin(), facts.metadata_version.end());
        const std::u16string dir = host.windows_directory() +
            (is64 ? u"\\Microsoft.NET\\Framework64\\" : u"\\Microsoft.NET\\Framework\\") + version;
        facts.built_for_installed = ctx.vfs.stat(to_utf8(dir + u"\\mscorwks.dll")).is_ok() ||
                                    ctx.vfs.stat(to_utf8(dir + u"\\clr.dll")).is_ok();
    }
    const auto mono_root = mono_install_root(ctx, is64);
    std::u16string runtime;
    if (mono_root) {
        runtime = std::u16string(mono_root->begin(), mono_root->end()) + u"bin\\mono-2.0-sgen.dll";
        facts.mono_installed = ctx.vfs.stat(to_utf8(runtime)).is_ok();
    }
    if (winapi::mscoree::choose_exe_runtime(facts) != winapi::mscoree::ExeRuntime::Mono) {
        // Nothing here runs the image: say so in the fixed form a supervisor
        // reads, then let Microsoft's shim report the failure as Windows does.
        if (const std::string line = winapi::mscoree::runtime_needed_line(facts, is64, image); !line.empty()) {
            std::fprintf(stderr, "%s\n", line.c_str());
            std::fflush(stderr);
        }
        return false;
    }

    const u64 module = host.load_library(runtime);
    const u64 mono_main = module == 0 ? 0 : host.get_proc_address(module, "mono_main");
    if (mono_main == 0) {
        std::fprintf(stderr, "[vitreo] mscoree: Mono is registered at %s but mono_main could not be bound; "
                             "leaving the image to the .NET Framework shim\n", to_utf8(runtime).c_str());
        return false;
    }
    std::fprintf(stderr, "[vitreo] mscoree: no Microsoft .NET runtime in this capsule runs %s (%s); starting it on Mono\n",
                 image.c_str(), facts.metadata_version.c_str());
    mscoree_detail::put_mono_bin_on_path(host, std::u16string(mono_root->begin(), mono_root->end()));

    // Vitreo's browser engine for Mono's Windows Forms, when it is installed
    // beside Mono (src/dotnet/mono-webkit): Mono.WebBrowser.Manager loads the
    // assembly "mono-webkit" when MONO_BROWSER_ENGINE is "webkit", and
    // MONO_PATH is where Mono looks for it. An engine the user chose wins.
    {
        const std::u16string engine_dir = std::u16string(mono_root->begin(), mono_root->end()) + u"lib\\mono\\vitreo";
        if (ctx.vfs.stat(to_utf8(engine_dir + u"\\mono-webkit.dll")).is_ok() &&
            !host.environment_variable(u"MONO_BROWSER_ENGINE")) {
            host.set_environment_variable(u"MONO_BROWSER_ENGINE", u"webkit");
            std::u16string path = engine_dir;
            if (const auto existing = host.environment_variable(u"MONO_PATH"); existing && !existing->empty()) {
                path += u";" + *existing;
            }
            host.set_environment_variable(u"MONO_PATH", path);
        }
    }

    std::vector<std::u16string> parsed;
    const std::u16string image_w = [&] {
        std::u16string w;
        for (unsigned char c : image) w.push_back(static_cast<char16_t>(c));  // replaced below when non-ASCII
        return w;
    }();
    ctx.shell_mgr.command_line_to_argv(host.command_line(), image_w, parsed);
    std::vector<std::string> args{"mono", image};
    for (usize i = 1; i < parsed.size(); ++i) args.push_back(to_utf8(parsed[i]));
    const u64 result = host.call_main(mono_main, args);
    host.exit_process(static_cast<u32>(result));
    return true;
}

/// Continue at @p target exactly as if the caller had called it: the stack
/// (return address, arguments) and every register are left as the export
/// received them -- the in-box shim's tail jump into mscoreei.
void tail_transfer(winapi::Marshaler& m, u64 target) {
    cpu::CpuState* cpu = m.cpu();
    cpu->rip = target;
    cpu->thunk_control_transfer = true;
}

/// The shim object, created on first use so its callback addresses (internal
/// entries of this same DLL) are already published.
struct ShimSlot {
    std::once_flag once;
    std::unique_ptr<MscoreeShim> shim;
};

MscoreeShim& shim_of(RuntimeContext& ctx, ShimSlot& slot) {
    std::call_once(slot.once, [&] {
        auto cleanup = ctx.thunk_registry.get_thunk_address("mscoree.dll", kCleanupCallback, true);
        auto runtime_string = ctx.thunk_registry.get_thunk_address("mscoree.dll", kRuntimeStringCallback, true);
        slot.shim = std::make_unique<MscoreeShim>(cleanup.is_ok() ? cleanup.value() : 0,
                                                  runtime_string.is_ok() ? runtime_string.value() : 0);
    });
    return *slot.shim;
}

}  // namespace

void register_mscoree_dll(RuntimeContext& ctx, bool guest_is_64bit) {
    auto slot = std::make_shared<ShimSlot>();
    winapi::DllExports exports;
    for (const ShimExport& e : winapi::mscoree::shim_exports(guest_is_64bit)) {
        const u16 bytes = guest_is_64bit ? 0 : e.x86_stdcall_bytes;
        winapi::ApiHandler handler;
        switch (winapi::mscoree::export_role(e)) {
            case ExportRole::ImageUnloading:
                // VOID _CorImageUnloading(PVOID): the in-box shim's body is `ret`.
                handler = [](winapi::Marshaler&) {};
                break;
            case ExportRole::ValidateImage:
                // The loader-side work Learn describes (PE32 -> PE32+, entry
                // at _CorExeMain) is done by Vitreo's loader itself (see
                // core/pe/loader/cor_image.hpp); a guest calling the export
                // directly is not served.
                handler = [](winapi::Marshaler& m) {
                    static std::once_flag logged;
                    std::call_once(logged, [] {
                        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mscoree!_CorValidateImage: guest call\n");
                    });
                    m.set_return(winapi::mscoree::E_FAIL_HR);
                };
                break;
            case ExportRole::GetVersionExW:
                handler = [&ctx](winapi::Marshaler& m) {
                    auto target = ctx.thunk_registry.get_thunk_address("kernel32.dll", "GetVersionExW");
                    if (target.is_err()) {
                        m.set_return(0);
                        return;
                    }
                    tail_transfer(m, target.value());
                };
                break;
            case ExportRole::ForwardByName:
            case ExportRole::ForwardByOrdinal:
                handler = [&ctx, slot, e](winapi::Marshaler& m) {
                    // .NET Framework 4.8 is part of Windows: the shim binds
                    // Microsoft's mscoreei.dll, installed on first use
                    // (winapi/system/ntdll/loader/inbox_netfx.hpp).
                    (void)winapi::ensure_netfx48(ctx.vfs, ctx.registry);
                    MscoreeShim& shim = shim_of(ctx, *slot);
                    GuestShimHost host(ctx, m.memory(), m.cpu_is_64bit());
                    if (std::string_view(e.name) == "_CorExeMain" &&
                        run_exe_on_mono(ctx, host, m.cpu_is_64bit())) {
                        return;
                    }
                    const u64 target = shim.forward_target(host, e);
                    if (target == 0) {
                        m.set_return(winapi::mscoree::CLR_E_SHIM_RUNTIMEEXPORT);
                        return;
                    }
                    tail_transfer(m, target);
                };
                break;
        }
        exports.entries.push_back(winapi::ExportEntry{e.name, e.ordinal, std::move(handler), bytes});
    }

    // The callbacks the shim registers with mscoreei (measured from the
    // in-box shim: void WINAPI(void) and void WINAPI(LPCWSTR)). Internal:
    // absent from the export table, reachable only by the addresses passed.
    winapi::ExportEntry cleanup{kCleanupCallback, 0, [&ctx, slot](winapi::Marshaler&) {
        shim_of(ctx, *slot).on_cleanup();
    }, 0};
    cleanup.internal = true;
    exports.entries.push_back(std::move(cleanup));
    winapi::ExportEntry runtime_string{kRuntimeStringCallback, 0, [&ctx, slot](winapi::Marshaler& m) {
        const GuestAddr at = m.arg_ptr(0);
        std::u16string value;
        for (usize i = 0; at != 0 && i < 32768; ++i) {
            const u16 c = m.memory().read_u16(at + i * 2).value_or(0);
            if (c == 0) break;
            value.push_back(static_cast<char16_t>(c));
        }
        shim_of(ctx, *slot).on_runtime_string(std::move(value));
    }, 4};
    runtime_string.internal = true;
    exports.entries.push_back(std::move(runtime_string));

    (void)ctx.thunk_registry.register_dll("mscoree.dll", std::move(exports));
}

}  // namespace vitreo::cli
