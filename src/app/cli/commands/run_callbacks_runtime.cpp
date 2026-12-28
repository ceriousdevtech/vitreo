// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// CLI-002: guest-call boundaries for CRT initializers, exception filters, COM and modules

#include "winapi/system/dbghelp/dbghelp.hpp"
#include "winapi/system/dbghelp/dbghelp_internal.hpp"
#include "winapi/system/xmllite/xmllite.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "run_internal.hpp"
#include "winapi/ui/comdlg32/comdlg32_guest_ui.hpp"
#include "dll_registry_internal.hpp"
#include "runtime/process/runtime_context.hpp"
#include "runtime/execution/guest_run_loop.hpp"
#include "runtime/execution/exception_dispatch32.hpp"
#include "winapi/msvcrt/runtime/cxx_eh.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "hardware/contracts/bluetooth_host.hpp"
#include "hardware/contracts/now_playing.hpp"
#include "winapi/system/msi/msi_ui.hpp"
#include "winapi/system/shlwapi/shlwapi.hpp"
#include "winapi/system/shlwapi/shlwapi_path_extras.hpp"
#include "winapi/system/shlwapi/shlwapi_path_staples.hpp"
#include "winapi/common/c_specific_handler.hpp"
#include <vitreo/diagnostics.hpp>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace vitreo::cli {

namespace {

/// vulkan-1.dll's layer support (the Khronos loader's layer architecture):
/// manifests from the capsule registry and file system and the process
/// environment, layer DLLs through the module loader, layer code through
/// guest calls.
void install_vulkan_layer_services(cpu::CpuState& cpu, GuestMemory& memory, RuntimeContext& ctx) {
    winapi::VulkanManager::LayerServices services;
    winapi::vulkan_layers::use_registry(services.discovery, ctx.registry);
    services.discovery.env = [&ctx](std::string_view name) -> std::optional<std::string> {
        const auto value = ctx.env_mgr.get_variable(name);
        if (value.is_err()) return std::nullopt;
        return value.value();
    };
    services.discovery.read_file = [&ctx](std::string_view path) -> std::optional<std::string> {
        const auto host = ctx.vfs.resolve_host_path(path);
        if (host.is_err()) return std::nullopt;
        std::ifstream file(host.value(), std::ios::binary);
        if (!file) return std::nullopt;
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    };
    services.discovery.list_directory = [&ctx](std::string_view path) -> std::optional<std::vector<std::string>> {
        const auto entries = ctx.vfs.list_dir(path);
        if (entries.is_err()) return std::nullopt;
        std::vector<std::string> names;
        for (const auto& entry : entries.value()) names.push_back(entry.name);
        return names;
    };
    services.elevated = [&ctx] { return ctx.elevation_state.is_elevated(); };
    services.executable_path = [&ctx] { return std::string(ctx.module_mgr.main_module_path()); };
    services.load_library = [&ctx](std::string_view path, u32 flags) { return ctx.module_mgr.load_library(path, flags); };
    services.get_proc_address = [&ctx](GuestAddr module, std::string_view name) {
        return ctx.module_mgr.get_proc_address(module, name);
    };
    services.free_library = [&ctx](GuestAddr module) { (void)ctx.module_mgr.free_library(module); };
    services.guest_call = [&cpu, &memory, &ctx](GuestAddr function, const u64* args, usize count, bool wide) -> u64 {
        cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
        return run_guest_callback(callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr, function, args, count,
                                  wide);
    };
    ctx.vulkan_mgr.set_layer_services(std::move(services));
}

} // namespace

void install_crt_and_exception_callbacks(
    cpu::CpuState& cpu, GuestMemory& memory, RuntimeContext& ctx,
    bool is_64bit) {
    // Wire up _initterm: run each guest void(*)(void) initializer function.
    ctx.crt_init_mgr.set_initterm_callback(
        [&cpu, &memory, &ctx, is_64bit](GuestAddr func_addr) {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            // void (*init_func)(void) -- no args, no return value used
            const cpu::jit::JitCompiler::RunOnceCode once;
            u64 result = run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                            ctx.process_mgr, func_addr, nullptr, 0, is_64bit);
            (void)result;
        }
    );

    // Wire up _initterm_e: run each guest int(*)(void) initializer, return result.
    ctx.crt_init_mgr.set_initterm_e_callback(
        [&cpu, &memory, &ctx, is_64bit](GuestAddr func_addr) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            // int (*init_func)(void) -- no args, return value is error code (0 = success)
            const cpu::jit::JitCompiler::RunOnceCode once;
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, nullptr, 0, is_64bit);
        }
    );

    // Wire up qsort: invoke the guest cdecl comparator with two element pointers.
    ctx.crt_mem_mgr.set_compare_callback(
        [&cpu, &memory, &ctx, is_64bit](GuestAddr compare, GuestAddr lhs,
                                       GuestAddr rhs) -> i32 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            const u64 args[2] = {lhs, rhs};
            const u64 result = run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                                  ctx.process_mgr, compare, args, 2,
                                                  is_64bit);
            return static_cast<i32>(static_cast<u32>(result));
        }
    );

    // Generic guest __cdecl call for CRT contracts that run user callbacks
    // (invalid-parameter handler, signal handlers, atexit tables).
    ctx.crt_mem_mgr.set_guest_caller(
        [&cpu, &memory, &ctx, is_64bit](GuestAddr function, const u64* args,
                                        usize count) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, function, args, count,
                                      is_64bit);
        }
    );

    // x64 __C_specific_handler (ntdll / CRT) runs __except filters and
    // __finally blocks on the thread that is dispatching the exception.
    winapi::set_seh_guest_call(
        [&memory, &ctx](cpu::CpuState& handler_cpu, GuestAddr function, const u64* args,
                        usize count, bool* completed) -> u64 {
            return run_guest_callback(handler_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, function, args, count,
                                      true, completed);
        }
    );

    // x86 msvcrt!__CxxFrameHandler3 runs unwind funclets during RtlUnwind.
    winapi::set_cxx_guest_calls_provider([&cpu, &memory, &ctx]() {
        return cxx_guest_calls_32(active_guest_cpu_or(cpu), memory,
                                  ctx.thunk_registry, ctx.process_mgr, 0);
    });

    // atexit, _onexit and at_quick_exit functions.
    ctx.crt_mem_mgr.set_void_callback(
        [&cpu, &memory, &ctx, is_64bit](GuestAddr func_addr) {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            const cpu::jit::JitCompiler::RunOnceCode once;
            (void)run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                     ctx.process_mgr, func_addr, nullptr, 0,
                                     is_64bit);
        }
    );

    // EH3 __except filters are nested functions: they run with the parent
    // function's EBP so GetExceptionInformation/GetExceptionCode resolve.
    ctx.crt_mem_mgr.set_seh_filter_callback(
        [&cpu, &memory, &ctx](GuestAddr filter, u32 parent_ebp) -> i32 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            callback_cpu.gpr.set32(static_cast<u8>(cpu::RegIndex::RBP),
                                   parent_ebp);
            bool completed_normally = false;
            const u64 result = run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                filter, nullptr, 0, false, &completed_normally);
            // Microsoft Learn (try-except): 0 = EXCEPTION_CONTINUE_SEARCH.
            // run_guest_callback returns 1 on abnormal abort, which is
            // EXCEPTION_EXECUTE_HANDLER and would transfer into __except
            // with a half-built frame.
            if (!completed_normally) return 0;
            return static_cast<i32>(static_cast<u32>(result));
        }
    );

    // UnhandledExceptionFilter invokes the guest top-level filter installed by
    // SetUnhandledExceptionFilter (errhandlingapi). Same run_guest_callback
    // path the SEH dispatchers use after frame ContinueSearch.
    winapi::set_unhandled_exception_filter_invoker(
        [&cpu, &memory, &ctx](GuestAddr filter, GuestAddr exception_pointers,
                              bool is_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            const u64 args[1] = {static_cast<u64>(exception_pointers)};
            bool completed_normally = false;
            const u64 result = run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                filter, args, 1, is_64bit, &completed_normally);
            if (!completed_normally) {
                return 1; // EXCEPTION_EXECUTE_HANDLER
            }
            return result;
        });

    // Windows Installer: this process's custom-action host and its way to the
    // installer service (msi_service.hpp).
    install_script_port(ctx, memory, is_64bit);
    install_msi_process_host(ctx, memory, is_64bit);
    // shlwapi's StrCmpN / StrCmpI family compares with this process's
    // CompareString.
    winapi::set_shlwapi_locale_strings(&ctx.locale_str_mgr);
    // SHCreateStreamOnFileEx opens files through this process's file manager.
    winapi::set_shlwapi_file_manager(&ctx.file_mgr);
    // PathUnExpandEnvStrings reads this process's environment.
    winapi::set_shlwapi_environment(&ctx.env_mgr);
    // PathCompactPath measures text with this process's GDI.
    winapi::set_shlwapi_gdi(&ctx.gdi_mgr);
}

namespace {

/// combase (WinRT delegates, Bluetooth, Now Playing) and oleaut32 guest calls.
void install_combase_and_oleaut32_callbacks(
    cpu::CpuState& cpu, GuestMemory& memory, RuntimeContext& ctx) {
    // Wire up dynamic module entrypoints (DllMain) for LoadLibrary/FreeLibrary.
    // This is used by ModuleManager when it maps real PE-backed DLLs from VFS.
    // WinRT completion delegates (IAsyncOperation::put_Completed) are guest
    // code, and Windows.Devices.Bluetooth reports the real host radio.
    ctx.combase_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            bool completed_normally = false;
            const u64 result = run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                func_addr, args, arg_count, is_mod_64bit, &completed_normally);
            if (!completed_normally) {
                std::fprintf(stderr,
                    "[combase] WinRT delegate at 0x%llx terminated abnormally\n",
                    static_cast<unsigned long long>(func_addr));
                return 0;
            }
            return result;
        });
    static std::unique_ptr<vitreo::hardware::BluetoothHost> bluetooth_host =
        vitreo::hardware::make_platform_bluetooth_host();
    ctx.combase_mgr.set_bluetooth_host(bluetooth_host.get());
    static std::unique_ptr<vitreo::hardware::NowPlayingHost> now_playing_host =
        vitreo::hardware::make_platform_now_playing_host();
    ctx.combase_mgr.set_now_playing_host(now_playing_host.get());

    // oleaut32 calls guest COM objects: IUnknown::AddRef/Release for
    // SAFEARRAY / VARIANT interface elements and IDispatch coercions.
    ctx.oleaut32_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            bool completed_normally = false;
            const u64 result = run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                func_addr, args, arg_count, is_mod_64bit, &completed_normally);
            if (!completed_normally) {
                std::fprintf(stderr,
                    "[oleaut32] COM callback at 0x%llx terminated abnormally\n",
                    static_cast<unsigned long long>(func_addr));
                return 0;
            }
            return result;
        });

    // DispCallFunc / ITypeInfo::Invoke need the whole return-register state
    // (EDX:EAX, ST(0), XMM0) and the x86 stdcall pop count.
    ctx.oleaut32_mgr.set_guest_call_ex(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit,
                              bool pop_st0) {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            GuestCallbackReturnState state;
            state.want_st0 = pop_st0;
            bool completed_normally = false;
            (void)run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                func_addr, args, arg_count, is_mod_64bit, &completed_normally,
                GuestCallbackKind::Nested, 0, 0, &state);
            winapi::OleAut32Manager::GuestCallResult out;
            out.rax = state.rax;
            out.rdx = state.rdx;
            out.xmm0 = state.xmm0_low;
            out.st0 = state.st0;
            out.callee_popped = state.callee_popped;
            out.completed = completed_normally;
            if (!completed_normally) {
                std::fprintf(stderr,
                    "[oleaut32] DispCallFunc target 0x%llx terminated abnormally\n",
                    static_cast<unsigned long long>(func_addr));
            }
            return out;
        });
}

/// IP Helper, FDI (cabinet) and SetupAPI guest calls.
void install_network_and_setup_callbacks(
    cpu::CpuState& cpu, GuestMemory& memory, RuntimeContext& ctx) {
    // IP Helper: NotifyIpInterfaceChange's initial notification runs the
    // guest callback on the registering thread; later changes run it on
    // guest worker threads the thread manager creates.
    ctx.iphlpapi_mgr.set_guest_callbacks(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            bool completed_normally = false;
            const u64 result = run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                func_addr, args, arg_count, is_mod_64bit, &completed_normally);
            if (!completed_normally) {
                std::fprintf(stderr,
                    "[iphlpapi] notification callback at 0x%llx terminated abnormally\n",
                    static_cast<unsigned long long>(func_addr));
                return 0;
            }
            return result;
        },
        &ctx.thread_mgr);

    // GetAddrInfoExW completion routines run on a system thread, or on the
    // thread that cancels the request.
    ctx.ws2_mgr.set_lookup_routine_runner(
        [&cpu, &memory, &ctx](GuestAddr routine, u32 error, GuestAddr overlapped, bool is_64bit,
                              bool here) {
            if (here) {
                const u64 args[] = {error, 0, overlapped};
                (void)run_guest_callback(active_guest_cpu_or(cpu), memory, ctx.thunk_registry,
                                         ctx.process_mgr, routine, args, 3, is_64bit);
                return;
            }
            u32 tid = 0;
            const winapi::Handle thread = ctx.thread_mgr.create_thread(0, routine, error, 0, &tid);
            if (thread == 0 || thread == winapi::INVALID_HANDLE) {
                std::fprintf(stderr,
                             "[ws2_32] no thread for a GetAddrInfoExW completion routine\n");
                return;
            }
            if (auto* guest_thread = ctx.thread_mgr.get_thread(tid)) guest_thread->launched = true;
            ctx.thread_mgr.run_async(tid, routine, error, 0, overlapped, 3);
            ctx.thread_mgr.close_thread_handle(thread);
        });

    // Tree*NamedSecurityInfo report progress through FN_PROGRESS, which x86
    // advapi32 calls __stdcall (file_security_tree_walk_probe);
    // run_guest_callback restores the full CPU state either way.
    ctx.sec_stubs.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            bool completed_normally = false;
            const u64 result = run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                func_addr, args, arg_count, is_mod_64bit, &completed_normally);
            return completed_normally ? result : 0;
        });

    // FDI drives the caller: FDICopy invokes its open/read/write/close/seek
    // and notification callbacks, all of which are DIAMONDAPI (__cdecl).
    // run_guest_callback saves and restores the full CPU state, so it is safe
    // for either convention.
    ctx.cabinet_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            bool completed_normally = false;
            const u64 result = run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                func_addr, args, arg_count, is_mod_64bit, &completed_normally);
            if (!completed_normally) {
                std::fprintf(stderr,
                    "[cabinet] FDI callback at 0x%llx terminated abnormally\n",
                    static_cast<unsigned long long>(func_addr));
                return 0;
            }
            return result;
        });

    // dbghelp's SymEnumerateModules callbacks (CALLBACK).
    winapi::set_dbghelp_guest_call(
        [&cpu, &memory, &ctx](u64 func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            bool completed_normally = false;
            const u64 result = run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                static_cast<GuestAddr>(func_addr), args, arg_count, is_mod_64bit, &completed_normally);
            return completed_normally ? result : 0;
        });

    // dbghelp's file helpers (MakeSureDirectoryPathExists, SearchTreeForFile,
    // FindExecutableImage, ...) work through the guest's kernel32 exports.
    winapi::set_dbghelp_export_lookup([&ctx](const char* dll, const char* name) -> GuestAddr {
        auto address = ctx.thunk_registry.get_thunk_address(dll, name);
        return address.is_ok() ? address.value() : 0;
    });

    // XmlLite calls the caller's streams, resolver and IMalloc (COM, stdcall
    // on x86) and keeps its objects in COM task memory.
    winapi::xmllite::set_xmllite_runtime(winapi::xmllite::XmlLiteRuntime{
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            bool completed_normally = false;
            const u64 result = run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                func_addr, args, arg_count, is_mod_64bit, &completed_normally);
            return completed_normally ? result : 0x80004005ull;  // E_FAIL
        },
        [&ctx](u64 size) { return ctx.com_task_memory_mgr.allocate(size); },
        [&ctx](GuestAddr p) { ctx.com_task_memory_mgr.free(p); }});

    // SetupAPI's PSP_FILE_CALLBACKs (queue commits, SetupIterateCabinet)
    // are WINAPI; run_guest_callback serves either convention. Their
    // notification records go in a guest ring reserved on first use.
    ctx.setupapi_services.call =
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            bool completed_normally = false;
            const u64 result = run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                func_addr, args, arg_count, is_mod_64bit, &completed_normally);
            if (!completed_normally) {
                std::fprintf(stderr,
                    "[setupapi] file callback at 0x%llx terminated abnormally\n",
                    static_cast<unsigned long long>(func_addr));
                return 0;
            }
            return result;
        };
    ctx.system_program_call = ctx.setupapi_services.call;
    ctx.setupapi_services.reserve = [&ctx](u32 size) -> GuestAddr {
        constexpr u32 kCommitReserve = 0x3000;  // MEM_COMMIT | MEM_RESERVE
        constexpr u32 kReadWrite = 0x04;        // PAGE_READWRITE
        return static_cast<GuestAddr>(
            ctx.vmm.virtual_alloc(0, size, kCommitReserve, kReadWrite));
    };
}

/// DllMain / TLS-callback guest calls for the module loader.
void install_module_loader_callback(
    cpu::CpuState& cpu, GuestMemory& memory, RuntimeContext& ctx) {
    ctx.module_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            // Windows guarantees that the current thread's static-TLS vector
            // is populated before a TLS callback or DllMain runs.  Synchronize
            // the actual callback CPU's TEB here as the final loader boundary;
            // helper and newly-created guest threads can become active while a
            // dynamic DLL load is concurrently publishing a new TLS index.
            const GuestAddr callback_teb = is_mod_64bit
                ? static_cast<GuestAddr>(callback_cpu.seg.gs_desc.base)
                : static_cast<GuestAddr>(callback_cpu.seg.fs_desc.base);
            ctx.module_mgr.register_thread_teb(
                callback_teb, is_mod_64bit ? 64u : 32u);
            if (std::getenv("VITREO_TLS_DIAG") != nullptr) {
                GuestAddr tls_array = 0;
                if (is_mod_64bit) {
                    tls_array = static_cast<GuestAddr>(
                        memory.read_u64(callback_teb + 0x58).value_or(0));
                } else {
                    tls_array = static_cast<GuestAddr>(
                        memory.read_u32(callback_teb + 0x2C).value_or(0));
                }
                std::fprintf(stderr,
                    "[loader-tls-diag] callback=0x%llx teb=0x%llx array=0x%llx",
                    static_cast<unsigned long long>(func_addr),
                    static_cast<unsigned long long>(callback_teb),
                    static_cast<unsigned long long>(tls_array));
                for (const auto& slot : ctx.module_mgr.dll_tls_slots()) {
                    if (slot.bitness != (is_mod_64bit ? 64u : 32u) ||
                        tls_array == 0) {
                        continue;
                    }
                    const GuestAddr slot_addr = tls_array +
                        static_cast<GuestAddr>(slot.slot_index) *
                            (is_mod_64bit ? 8u : 4u);
                    const u64 value = is_mod_64bit
                        ? memory.read_u64(slot_addr).value_or(0)
                        : static_cast<u64>(
                              memory.read_u32(slot_addr).value_or(0));
                    std::fprintf(stderr, " slot%u=0x%llx", slot.slot_index,
                        static_cast<unsigned long long>(value));
                }
                std::fprintf(stderr, "\n");
            }
            bool completed_normally = false;
            // The loader's frame around an initializer takes what it raises
            // (seh_callback_unhandled_probe dllmain: LoadLibrary NULL, 1114).
            const CallbackExceptionPolicyScope loader_frame(
                CallbackExceptionPolicy::Swallow);
            u64 result = run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                            ctx.process_mgr, func_addr, args, arg_count,
                                            is_mod_64bit, &completed_normally);
            if (!completed_normally) {
                std::fprintf(stderr,
                    "[loader] guest module callback at 0x%llx terminated abnormally; treating it as failure\n",
                    static_cast<unsigned long long>(func_addr));
                return 0;
            }
            return result;
        }
    );
}

/// DirectDraw, DirectWrite, GLU, GDI, DirectInput, DirectSound, VfW, AVIFile and oledlg guest calls.
void install_graphics_and_media_callbacks(
    cpu::CpuState& cpu, GuestMemory& memory, RuntimeContext& ctx) {
    // DirectDraw enumeration callbacks (EnumDisplayModes) run guest code.
    ctx.ddraw_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args,
                                      arg_count, is_mod_64bit, nullptr);
        }
    );

    // DirectWrite font fallback synchronously calls the guest-owned
    // IDWriteTextAnalysisSource to obtain text and locale ranges.
    ctx.dwrite_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args,
                                      arg_count, is_mod_64bit, nullptr);
        }
    );

    // A GLU quadric's GLU_ERROR callback, void CALLBACK fn(GLenum).
    ctx.glu32_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args,
                                      arg_count, is_mod_64bit, nullptr);
        }
    );

    // EnumFontFamiliesEx calls the guest's FONTENUMPROC per face.
    ctx.gdi_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args,
                                      arg_count, is_mod_64bit, nullptr);
        }
    );

    // DirectInput EnumDevices invokes LPDIENUMDEVICESCALLBACKA/W.
    ctx.com_mgr.set_direct_input_manager(&ctx.dinput_mgr);
    ctx.dinput_mgr.set_module_loader([&ctx](std::string_view dll) {
        (void)ctx.module_mgr.ensure_static_import_module(dll);
    });
    ctx.dinput_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args,
                                      arg_count, is_mod_64bit, nullptr);
        }
    );

    ctx.dsound_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func, const u64* args,
                              usize count, bool x64) -> u64 {
            return run_guest_callback(active_guest_cpu_or(cpu), memory,
                ctx.thunk_registry, ctx.process_mgr, func, args, count, x64, nullptr);
        });

    ctx.msvfw32_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args,
                                      arg_count, is_mod_64bit, nullptr);
        }
    );

    ctx.avifil32_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args,
                                      arg_count, is_mod_64bit, nullptr);
        }
    );

    // comdlg32's guest-HWND dialogs (Find / Replace, the hooked Font
    // dialog) call user32/gdi32/kernel32 exports and run the caller's hooks.
    winapi::set_comdlg32_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args,
                                      arg_count, is_mod_64bit, nullptr);
        }
    );

    // oledlg calls user32/kernel32/ole32 through their guest exports and
    // runs the caller's LPFNOLEUIHOOK.
    ctx.oledlg_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args,
                              usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args,
                                      arg_count, is_mod_64bit, nullptr);
        }
    );
}

/// dnsapi, MSI UI, kernel32 extensions, file ops, locale, oleaut32 Invoke and COM marshaling guest calls.
void install_system_api_callbacks(
    cpu::CpuState& cpu, GuestMemory& memory, RuntimeContext& ctx) {
    ctx.dnsapi_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args, arg_count, is_mod_64bit);
        }
    );
    // DnsQueryEx completion routines run on a guest thread; DnsQuery answers
    // the computer's own name and reads the guest's hosts file.
    ctx.dnsapi_mgr.set_thread_manager(&ctx.thread_mgr);
    ctx.dnsapi_mgr.set_host_name_provider([&ctx] { return ctx.sysinfo_mgr.get_dns_host_name(); });
    ctx.dnsapi_mgr.set_hosts_file_reader([&ctx]() -> std::optional<std::string> {
        auto root = ctx.env_mgr.get_variable("SystemRoot");
        const std::string path = (root.is_ok() ? root.value() : std::string("C:\\Windows")) +
                                 "\\System32\\drivers\\etc\\hosts";
        auto opened = ctx.vfs.open(path, capsule::AccessMode::Read, capsule::ShareMode::All,
                                   capsule::CreationDisposition::OpenExisting);
        if (opened.is_err()) return std::nullopt;
        std::string text;
        std::array<u8, 4096> chunk{};
        for (;;) {
            auto n = ctx.vfs.read(opened.value(), std::span<u8>(chunk.data(), chunk.size()));
            if (n.is_err() || n.value() == 0) break;
            text.append(reinterpret_cast<const char*>(chunk.data()), n.value());
        }
        (void)ctx.vfs.close(opened.value());
        return text;
    });

    // MsiSetExternalUI(Record) handlers are guest callbacks (msi_ui.hpp).
    winapi::msi::set_ui_guest(ctx.msi_mgr, winapi::msi::make_guest_call_ui(memory,
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args, arg_count, is_mod_64bit);
        }));

    ctx.k32_ext_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args, arg_count, is_mod_64bit);
        }
    );
    ctx.file_ops_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args, arg_count, is_mod_64bit);
        }
    );

    // EnumSystemLocalesA/W/Ex invoke the guest LOCALE_ENUMPROC(Ex) callback.
    ctx.locale_str_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args, arg_count, is_mod_64bit);
        }
    );

    // ITypeInfo::Invoke calls through guest COM vtables (e.g. _NewEnum).
    ctx.oleaut32_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args, arg_count, is_mod_64bit);
        }
    );

    // CoMarshalInterThreadInterfaceInStream / CoGetInterfaceAndReleaseStream
    // AddRef/QI/Release the guest interface being handed across threads.
    ctx.com_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args, arg_count, is_mod_64bit);
        }
    );

    // WinINet INTERNET_STATUS_CALLBACKs (WINAPI), raised on the calling thread.
    ctx.wininet_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args, arg_count, is_mod_64bit);
        }
    );
}

/// Service control manager: dispatcher wait and ServiceMain thread start.
void install_service_control_callbacks(
    GuestMemory& memory, RuntimeContext& ctx) {
    // StartServiceCtrlDispatcher keeps the calling guest thread as the control
    // dispatcher. Windows creates a separate thread for ServiceMain, so use
    // the normal guest-thread boundary and wait for that thread to finish.
    ctx.scm_mgr.set_service_dispatch_wait([&ctx] {
        if (ctx.sync_mgr.shutdown_flag()->load(std::memory_order_acquire)) return false;
        ctx.sync_mgr.sleep(10);
        return !ctx.sync_mgr.shutdown_flag()->load(std::memory_order_acquire);
    });

    ctx.scm_mgr.set_service_thread_call(
        [&ctx, &memory](
            GuestAddr func_addr,
            const std::vector<std::wstring>& service_arguments,
            bool wide, bool is_mod_64bit) -> bool {
            if (service_arguments.empty() ||
                service_arguments.size() >
                    static_cast<usize>(std::numeric_limits<u32>::max())) {
                return false;
            }

            const u64 pointer_size = is_mod_64bit ? 8u : 4u;
            const u64 character_size = wide ? 2u : 1u;
            u64 allocation_size =
                static_cast<u64>(service_arguments.size()) * pointer_size;
            for (const auto& argument : service_arguments) {
                const u64 units = static_cast<u64>(argument.size()) + 1u;
                if (units >
                    (std::numeric_limits<u64>::max() - allocation_size) /
                        character_size) {
                    return false;
                }
                allocation_size += units * character_size;
            }

            const GuestAddr argument_block = ctx.vmm.virtual_alloc(
                0, allocation_size, 0x3000 /*MEM_COMMIT|MEM_RESERVE*/,
                0x04 /*PAGE_READWRITE*/);
            if (argument_block == 0) return false;

            GuestAddr string_at = argument_block +
                static_cast<GuestAddr>(
                    service_arguments.size() * pointer_size);
            bool wrote_arguments = true;
            for (usize index = 0; index < service_arguments.size(); ++index) {
                const GuestAddr pointer_at = argument_block +
                    static_cast<GuestAddr>(index * pointer_size);
                wrote_arguments =
                    (is_mod_64bit
                         ? memory.write_u64(pointer_at, string_at).is_ok()
                         : memory.write_u32(
                               pointer_at, static_cast<u32>(string_at)).is_ok());
                if (!wrote_arguments) break;

                for (const wchar_t ch : service_arguments[index]) {
                    if (wide) {
                        wrote_arguments = memory.write_u16(
                            string_at, static_cast<u16>(ch)).is_ok();
                        string_at += 2;
                    } else {
                        const u8 byte = ch <= 0xFF
                            ? static_cast<u8>(ch)
                            : static_cast<u8>('?');
                        wrote_arguments =
                            memory.write_u8(string_at++, byte).is_ok();
                    }
                    if (!wrote_arguments) break;
                }
                if (!wrote_arguments) break;
                wrote_arguments = wide
                    ? memory.write_u16(string_at, 0).is_ok()
                    : memory.write_u8(string_at, 0).is_ok();
                string_at += character_size;
                if (!wrote_arguments) break;
            }
            if (!wrote_arguments) {
                (void)ctx.vmm.virtual_free(
                    argument_block, 0, 0x8000 /*MEM_RELEASE*/);
                return false;
            }

            u32 tid = 0;
            const winapi::Handle thread = ctx.thread_mgr.create_thread(
                0, func_addr,
                static_cast<u64>(service_arguments.size()), 0, &tid,
                argument_block);
            if (thread == winapi::INVALID_HANDLE || thread == 0) {
                (void)ctx.vmm.virtual_free(
                    argument_block, 0, 0x8000 /*MEM_RELEASE*/);
                return false;
            }

            if (auto* guest_thread = ctx.thread_mgr.get_thread(tid)) {
                guest_thread->launched = true;
            } else {
                (void)ctx.handle_table.close(thread);
                (void)ctx.vmm.virtual_free(
                    argument_block, 0, 0x8000 /*MEM_RELEASE*/);
                return false;
            }

            ctx.thread_mgr.run_async(
                tid, func_addr, static_cast<u64>(service_arguments.size()),
                argument_block, 0, 2);
            const u32 wait = ctx.sync_mgr.wait_for_single_object(
                thread, winapi::INFINITE_WAIT);
            (void)ctx.handle_table.close(thread);
            (void)ctx.vmm.virtual_free(
                argument_block, 0, 0x8000 /*MEM_RELEASE*/);
            return wait == winapi::WAIT_OBJECT_0;
        }
    );
}

/// comctl32 subclass, dialog procedure, window procedure, user32_ext and message-send guest calls.
void install_window_callbacks(
    cpu::CpuState& cpu, GuestMemory& memory, RuntimeContext& ctx) {
    // comctl32 subclass callbacks use the same guest callback boundary as
    // normal window procedures, with the SUBCLASSPROC six-argument signature.
    ctx.comctl32_mgr.set_guest_call(
        [&cpu, &memory, &ctx](
            GuestAddr func_addr, const u64* args, usize arg_count,
            bool is_mod_64bit
        ) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(
                callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                func_addr, args, arg_count, is_mod_64bit);
        }
    );

    // The predefined dialog window procedure calls a dialog's DLGPROC.
    ctx.dwp_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr,
                                      func_addr, args, arg_count, is_mod_64bit);
        });
    // A dialog's own window procedure is the predefined dialog procedure
    // around its DLGPROC (DWLP_DLGPROC); every other one is guest code.
    ctx.comctl32_mgr.set_window_procedure_call(
        [&cpu, &memory, &ctx](windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam, GuestAddr proc,
                              bool is_64bit) -> u64 {
            if (const auto* win = ctx.hwnd_mgr.find(hwnd);
                win != nullptr && win->is_dialog && win->dlgproc != 0 && proc == win->dlgproc) {
                ctx.dwp_mgr.set_is_64bit(is_64bit);
                return ctx.dwp_mgr.predefined_dialog_procedure(hwnd, msg, wParam, lParam, proc);
            }
            const u64 args[4] = {static_cast<u64>(hwnd), msg, wParam, lParam};
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry, ctx.process_mgr, proc, args, 4,
                                      is_64bit);
        });

    // GWLP_WNDPROC of a dialog is DefDlgProc as the guest resolves it.
    static winapi::ModuleManager* s_dialog_modules = nullptr;
    s_dialog_modules = &ctx.module_mgr;
    winapi::set_predefined_dialog_wndproc_resolver([](bool ansi) -> u64 {
        if (s_dialog_modules == nullptr) return 0;
        const GuestAddr user32 = s_dialog_modules->get_module_handle("user32.dll");
        if (user32 == 0) return 0;
        return static_cast<u64>(s_dialog_modules->get_proc_address(user32, ansi ? "DefDlgProcA" : "DefDlgProcW"));
    });

    ctx.u32_ext_mgr.set_dialog_procedure(
        [&ctx](windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam, GuestAddr dlgproc, bool is_64bit) -> u64 {
            ctx.dwp_mgr.set_is_64bit(is_64bit);
            return ctx.dwp_mgr.dialog_procedure(hwnd, msg, wParam, lParam, dlgproc);
        });

    // Wire up user32_ext guest callbacks (EnumWindows, etc.)
    ctx.u32_ext_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args, arg_count, is_mod_64bit);
        }
    );
    ctx.msgsend_mgr.set_guest_call(
        [&cpu, &memory, &ctx](GuestAddr func_addr, const u64* args, usize arg_count, bool is_mod_64bit) -> u64 {
            cpu::CpuState& callback_cpu = active_guest_cpu_or(cpu);
            return run_guest_callback(callback_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, func_addr, args, arg_count, is_mod_64bit);
        }
    );
}

} // namespace

void install_module_and_com_callbacks(
    cpu::CpuState& cpu, GuestMemory& memory, RuntimeContext& ctx) {
    install_combase_and_oleaut32_callbacks(cpu, memory, ctx);
    install_network_and_setup_callbacks(cpu, memory, ctx);
    install_vulkan_layer_services(cpu, memory, ctx);
    install_module_loader_callback(cpu, memory, ctx);
    install_graphics_and_media_callbacks(cpu, memory, ctx);
    install_system_api_callbacks(cpu, memory, ctx);
    install_service_control_callbacks(memory, ctx);
    install_window_callbacks(cpu, memory, ctx);
}

} // namespace vitreo::cli
