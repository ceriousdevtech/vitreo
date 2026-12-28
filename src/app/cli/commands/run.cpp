// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// CLI-002 / CLI-005: execute_pe - guest process launch orchestrator

#include "winapi/core/host_code_layout.hpp"
#include "app/cli/commands/run_host_prewarm.hpp"
#include "winapi/system/ntdll/io/compat_capture.hpp"
#include "runtime/diagnostics/api_capture.hpp"
#include "winapi/common/sxs/sxs_actctx_data.hpp"
#include "core/pe/imports/api_set_namespace.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "core/pe/parser/manifest_info.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "winapi/kernel32/system/processor_topology.hpp"
#include "core/pe/loader/wow64_side.hpp"
#include "core/cpu/interpreter/interpreter.hpp"
#include "core/math/host_fenv.hpp"
#include "runtime/diagnostics/hang_dump.hpp"
#include "winapi/system/ntdll/thread/thread_context.hpp"
#include "run.hpp"
#include "run_internal.hpp"
#include "app/cli/app_cli_switches.hpp"
#include "core/base/diag_switches.hpp"
#include "capsule/vfs/image_mount_store.hpp"
#include "runtime/process/runtime_context.hpp"
#include "runtime/execution/tier1_helpers.hpp"
#include "runtime/execution/inherited_handles.hpp"
#include "core/cpu/jit/linear_fault.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/ipc_gate.hpp"
#include "core/cpu/state/context32_record.hpp"
#include "core/cpu/state/context64_record.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/process_registry.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "ipc/process_session.hpp"
#include "platform/scoped_environment.hpp"
#include "dll_registry.hpp"
#include "external_app_mapping.hpp"
#include "import_setup.hpp"
#include "runtime/execution/guest_run_loop.hpp"
#if defined(VITREO_ARCH_ARM64)
#include "runtime/execution/translation_image_runtime.hpp"
#endif
#include "guest_thread_context.hpp"

#include "core/pe/parser/pe_parser.hpp"
#include "core/pe/mapper/section_mapper.hpp"
#include "core/pe/mapper/image_placement.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/pe/loader/load_config.hpp"
#include "winapi/kernel32/system/kuser_shared_data.hpp"
#include "winapi/msvcrt/guest_accel.hpp"
#include "core/cpu/seh/seh32.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/pe/loader/cor_image.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/memory/guest_memory.hpp"
#include <atomic>
#include <vitreo/diagnostics.hpp>
#include <vitreo/wait_trace.hpp>

#include <algorithm>
#include <filesystem>
#include <cstdio>
#include <cctype>
#include <span>
#include <vector>
#include <mutex>
#include <optional>
#include <sys/resource.h>
#include <unistd.h>
#include "core/base/status_log.hpp"

extern "C" void vitreo_hostcall_dump(const char* reason);

namespace vitreo::cli {

namespace {

// A Windows process can own far more kernel handles than macOS's default
// per-process soft limit of 256 file descriptors. Vitreo backs pipes, files,
// sockets, and shared sections with host descriptors, and guest child
// processes inherit this limit. Raise it before any guest-visible resource or
// child is created, while respecting a finite host hard limit.
void raise_host_file_descriptor_limit() {
    constexpr rlim_t kTarget = 8192;
    rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0 ||
        limit.rlim_cur >= kTarget) {
        return;
    }

    const rlim_t target = limit.rlim_max == RLIM_INFINITY
        ? kTarget
        : std::min(kTarget, limit.rlim_max);
    if (target <= limit.rlim_cur) return;

    limit.rlim_cur = target;
    (void)::setrlimit(RLIMIT_NOFILE, &limit);
}


// execute_pe phases. Each is a run of statements lifted from execute_pe in
// its original order; every object whose lifetime is observable (memory,
// RuntimeContext, the remote-memory server, the app mapping) stays a local
// of execute_pe and is passed in by reference.

// Phase: host-process preparation that precedes argument validation.
void prepare_host_process() {
    raise_host_file_descriptor_limit();

    // Load-phase accounting touches several hot WinAPI/JIT paths and emits a
    // heartbeat from every guest process. Keep normal Release execution free
    // of that diagnostic work; tracing and performance-window runs opt in.
    if (switches::app_cli::load_phase.read_now() ||
        std::getenv("VITREO_TRACE") != nullptr ||
        std::getenv("VITREO_PERF_WINDOW") != nullptr) {
        diagnostics::phase_clock_start();
    }
}

// Step 0.5: create the capsule skeleton and scope named objects to it.
void prepare_capsule_root(const std::string& capsule_root) {
    {
        // Make sure the capsule directory exists so `--capsule <name>`
        // implicitly creates the capsule on first use.
        std::error_code ec;
        std::filesystem::create_directories(capsule_root + "/drives/c", ec);
        std::filesystem::create_directories(capsule_root + "/registry", ec);
    }
    // Named Windows kernel objects are visible across processes in one
    // capsule, but must never collide with the same guest-visible name in a
    // different capsule. ProcessSession children inherit this environment
    // entry before deriving POSIX shm and AF_UNIX resource names.
    ::setenv("VITREO_IPC_SCOPE", capsule_root.c_str(), 1);
}

// Step 1: read the PE bytes, note an IL-only executable, and drop the
// launch snapshot.
std::optional<RunResult> load_pe_bytes(const RunConfig& config,
                                       const std::string& capsule_root,
                                       const std::string& resolved_path,
                                       bool pe_from_image,
                                       std::vector<u8>& pe_data,
                                       bool& il_only_exe) {
    auto read_result = pe_from_image
        ? read_image_file_bytes(capsule_root, config.pe_path, pe_data)
        : read_file_bytes(resolved_path, pe_data);
    if (!read_result.success) {
        return read_result;
    }
    // A managed executable (COR20 header). An IL-only one is started at
    // mscoree!_CorExeMain, not at its own entry, is not relocated or bound,
    // and an AnyCPU (PE32, no 32BITREQUIRED) one is a 64-bit process whose
    // image is mapped as PE32+ (core/pe/loader/cor_image.hpp).
    il_only_exe = pe::is_il_only(pe::read_cor_image(pe_data));
    if (il_only_exe) {
        (void)pe::rewrite_il_only_pe32_as_pe32plus(pe_data);
    }

    // If we were spawned by ProcessSession, the host
    // path is a private snapshot copy under TMPDIR named "vitreo_launch_*.exe".
    // Now that the bytes are buffered in `pe_data`, the snapshot is no longer
    // needed on disk; remove it so we do not leave per-launch artefacts behind.
    {
        auto slash = resolved_path.find_last_of('/');
        std::string base = (slash == std::string::npos)
                               ? resolved_path
                               : resolved_path.substr(slash + 1);
        if (base.rfind("vitreo_launch_", 0) == 0 &&
            !switches::app_cli::keep_launch.read_now()) {
            (void)::unlink(resolved_path.c_str());
        } else if (base.rfind("vitreo_launch_", 0) == 0) {
            VITREO_TRACE("[vitreo] KEEP_LAUNCH: preserving snapshot %s\n",
                         resolved_path.c_str());
        }
    }

    if (config.verbose) {
        VITREO_TRACE( "[vitreo] Loaded %zu bytes from %s\n",
                     pe_data.size(), config.pe_path.c_str());
    }
    return std::nullopt;
}

void trace_parsed_pe(const RunConfig& config, const pe::ParsedPe& pe) {
    if (config.verbose) {
        VITREO_TRACE( "[vitreo] PE parsed: %s, image_base=0x%llx, "
                     "entry_rva=0x%x, sections=%zu\n",
                     pe.is_64bit ? "PE32+" : "PE32",
                     static_cast<unsigned long long>(pe.image_base),
                     pe.entry_point_rva,
                     pe.sections.size());
    }
}

// Step 3: the fixed system pages every process has.
std::optional<RunResult> install_system_pages(GuestMemory& memory,
                                              const pe::ParsedPe& pe) {
    if (!winapi::install_kuser_shared_data(memory, pe.is_64bit)) {
        return RunResult{1, 0, "Failed to map KUSER_SHARED_DATA", false};
    }
    if (!pe.is_64bit && !pe::install_wow64_gate(memory)) {
        return RunResult{1, 0, "Failed to map the WoW64 service gate", false};
    }
    return std::nullopt;
}

std::optional<RunResult> check_image_placement(
    const pe::ParsedPe& pe, const pe::ImagePlacement& placement) {
    if (!placement.ok()) {
        char detail[256];
        std::snprintf(detail, sizeof(detail),
                      "Cannot load image at 0x%llx (SizeOfImage 0x%x): %s",
                      static_cast<unsigned long long>(pe.image_base),
                      pe.size_of_image, placement.failure);
        return RunResult{1, 0, detail, false};
    }
    if (placement.relocated) {
        std::fprintf(stderr,
                     "[native32] image rebased off host-owned memory: "
                     "0x%llx -> 0x%llx\n",
                     static_cast<unsigned long long>(pe.image_base),
                     static_cast<unsigned long long>(placement.base));
    }
    return std::nullopt;
}

void retry_map_off_host_memory(GuestMemory& memory, const pe::ParsedPe& pe,
                               const std::vector<u8>& pe_data,
                               const pe::ImagePlacement& placement,
                               Result<pe::MappedImage, pe::MapError>& map_result) {
    // Host occupancy above 4 GiB is only discovered when a mapping meets it
    // (malloc's large-allocation zone can sit exactly at 0x1'0000'0000, a
    // common x64 ImageBase). The failed attempt records the occupant as a
    // reserved hole and leaves nothing mapped, so a relocatable image is
    // placed again, clear of it, as the Windows loader relocates an image
    // whose preferred base is unavailable.
    if (map_result.is_err() &&
        map_result.error() == pe::MapError::MemoryMapFailed &&
        pe.has_relocations()) {
        const auto retry = pe::select_image_base(memory, pe);
        if (retry.ok() && retry.base != placement.base) {
            std::fprintf(stderr,
                         "[loader] image base 0x%llx is host-owned; "
                         "relocating to 0x%llx\n",
                         static_cast<unsigned long long>(placement.base),
                         static_cast<unsigned long long>(retry.base));
            map_result = pe::map_pe(memory, pe, std::span<const u8>(pe_data),
                                    retry.base);
        }
    }
}

void trace_mapped_image(const RunConfig& config, const pe::MappedImage& image) {
    if (config.verbose) {
        VITREO_TRACE( "[vitreo] Mapped at base=0x%llx, "
                     "entry=0x%llx, size=0x%x, sections=%zu\n",
                     static_cast<unsigned long long>(image.base_address),
                     static_cast<unsigned long long>(image.entry_point),
                     image.image_size,
                     image.sections.size());
    }
}

// Step 5: log the guest command line and deliver scoped environment.
void announce_guest_command_line(const std::string& guest_cmdline) {
    ipc::ipc_log("startup cmdline: %s", guest_cmdline.c_str());
    // Name the process in its own log (with logging on: status_log.hpp): a
    // tree of identical host binaries (--type=... children) is otherwise only
    // told apart by ps while it lives, and a crashed child's type is what a
    // crash log needs first. One line, bounded. The IPC log above has it
    // always.
    VITREO_LOG("[process] guest cmdline: %.600s%s\n",
                 guest_cmdline.c_str(),
                 guest_cmdline.size() > 600 ? " ..." : "");
    // VITREO_SCOPED_ENV=<substring>=><VAR>=<VALUE>[,<VAR>=<VALUE>...]:
    // diagnostics only. A whole guest process tree inherits one environment,
    // so a measurement knob meant for one process has no other way to reach
    // only it. Most knobs are read during static initialisation, so
    // main() has already re-executed a matching process with the values in its
    // environment (reexec_for_scoped_environment); what is reported here is
    // what each knob could see, and a value that arrived too late says so.
    // platform/scoped_environment.hpp. Nothing about any guest is named in the
    // source.
    platform::deliver_scoped_environment_for_guest(guest_cmdline, stderr);
}

void install_gamepad_and_device_change(RuntimeContext& ctx) {
    ctx.gamepad_host=hardware::make_platform_gamepad_host();
    ctx.u32_ext_mgr.set_gamepad_foreground_state(ctx.gamepad_foreground);
    ctx.gamepad_catalog=std::make_shared<winapi::GamepadHidCatalog>(ctx.gamepad_host);
    ctx.file_mgr.set_gamepad_catalog(ctx.gamepad_catalog);
    ctx.u32_ext_mgr.set_gamepad_catalog(ctx.gamepad_catalog);
    // A controller connected after the guest started is announced the way
    // Windows announces it (WM_DEVICECHANGE, CM_Register_Notification).
    ctx.device_change_hub=std::make_shared<winapi::DeviceChangeHub>(ctx.gamepad_catalog);
    ctx.device_change_hub->set_guest_services({
        [&ctx](GuestAddr callback,const std::array<u64,5>& args) {
            return ctx.thread_mgr.start_detached_callback(callback,args);
        },
        [&ctx](usize bytes) {
            return static_cast<GuestAddr>(ctx.heap_mgr.heap_alloc(
                ctx.heap_mgr.get_process_heap(),0x8 /*HEAP_ZERO_MEMORY*/,bytes));
        },
        [&ctx](GuestAddr block) {
            (void)ctx.heap_mgr.heap_free(ctx.heap_mgr.get_process_heap(),0,block);
        }});
    ctx.u32_ext_mgr.set_device_change_hub(ctx.device_change_hub);
    ctx.gamepad_host->set_connection_listener(
        [hub=std::weak_ptr<winapi::DeviceChangeHub>(ctx.device_change_hub)] {
            if(const auto live=hub.lock()) live->wake();
        });
    ctx.device_change_hub->start();
}

void set_guest_current_directory(RuntimeContext& ctx, const RunConfig& config,
                                 const std::string& win_exe_path) {
    // Set VFS current working directory to the exe's directory
    {
        std::string child_cwd = config.guest_cwd;
        if (child_cwd.empty()) {
            child_cwd = win_exe_path;
            auto last_sep = child_cwd.find_last_of("\\/");
            if (last_sep != std::string::npos) {
                child_cwd = child_cwd.substr(0, last_sep);
            } else {
                child_cwd = "C:\\";
            }
        }
        ctx.vfs.set_cwd(child_cwd);
        ctx.k32_ext_mgr.set_current_directory(child_cwd);
        VITREO_TRACE("[vitreo] CWD: %s\n", child_cwd.c_str());
    }
}

void open_image_sections_for_imports(const RunConfig& config,
                                     GuestMemory& memory,
                                     const pe::MappedImage& image) {
    if (config.verbose) {
        VITREO_TRACE( "[vitreo] All WinAPI managers instantiated\n");
    }

    // The Windows loader patches the IAT while pages are writable. Some DLLs
    // (e.g. StdUtils.dll) place the IAT in a section that would otherwise be
    // mapped read-only (like .rdata). Temporarily make sections RW for import
    // patching, then restore the intended final protections.
    for (const auto& s : image.sections) {
        (void)memory.protect_region(s.guest_address, s.size, MemoryProtection::ReadWrite);
    }
}

// Step 5b: Control Flow Guard pointers of the main image.
std::optional<RunResult> initialize_main_image_guard_cf(
    GuestMemory& memory, RuntimeContext& ctx, const pe::ParsedPe& pe,
    const pe::MappedImage& image) {
    // The load configuration belongs to every mapped image, including the
    // process executable. Initialize its CFG pointer variables after the
    // Vitreo CFG gateways have been registered and before imports, TLS
    // callbacks, or the entry point can execute.
    {
        const auto check = ctx.thunk_registry.get_thunk_address(
            "vitreo-cfg.dll", "__guard_check_icall");
        const auto dispatch = ctx.thunk_registry.get_thunk_address(
            "vitreo-cfg.dll", "__guard_dispatch_icall");
        // Prefer the guest-code stubs: a CFG-compiled image routes every
        // indirect call through the check pointer, and a host thunk target
        // costs a full dispatch round trip per call where a guest `ret` stays
        // inside generated code. The thunks remain the fallback.
        const auto stubs = pe::install_guard_cf_stubs(
            memory, pe.is_64bit ? ctx.thunk_registry.thunk_base() +
                                      winapi::kX64GuardCfStubOffset
                                : pe::kGuardCfStubDefaultBase);
        const GuestAddr check_target =
            stubs.check != 0 ? stubs.check : check.value_or(0);
        const GuestAddr dispatch_target =
            stubs.dispatch != 0 ? stubs.dispatch : dispatch.value_or(0);
        if (check.is_err() || dispatch.is_err() ||
            !pe::initialize_load_config_guard_cf(
                memory, pe, image.base_address,
                check_target, dispatch_target)) {
            return RunResult{1, 0,
                "Invalid PE load-config Control Flow Guard pointers", false};
        }
        VITREO_TRACE(
            "[vitreo] Main-image GuardCF initialized: check=0x%llx "
            "dispatch=0x%llx\n",
            static_cast<unsigned long long>(check_target),
            static_cast<unsigned long long>(dispatch_target));
    }
    return std::nullopt;
}

void install_runtime_thunks(const RunConfig& config, GuestMemory& memory,
                            RuntimeContext& ctx, const pe::ParsedPe& pe) {
    // Name thunk addresses in hang dumps. Without this every parked thread
    // reads as a bare 0x7d0…, and "which Win32 call is the process waiting in"
    // takes a second run to answer.
    diagnostics::set_hang_dump_symbolizer(
        [&ctx](u64 addr) -> std::string {
            std::string name = ctx.thunk_registry.resolve_name(
                static_cast<GuestAddr>(addr));
            if (!name.empty()) return name;
            // Code in a loaded image: module+RVA, so a return-address chain
            // through several DLLs reads without a separate module map.
            const auto at = ctx.module_mgr.module_for_address(static_cast<GuestAddr>(addr));
            if (at.info == nullptr) return {};
            char rva[24];
            std::snprintf(rva, sizeof rva, "+0x%x", at.rva);
            return at.info->name + rva;
        });
    // Where the threads of a wait recording (vitreo/wait_trace.hpp) started.
    diagnostics::wait_trace::set_symbolizer([&ctx](u64 addr) -> std::string {
        const auto at = ctx.module_mgr.module_for_address(static_cast<GuestAddr>(addr));
        if (at.info == nullptr) return {};
        char rva[24];
        std::snprintf(rva, sizeof rva, "+0x%x", at.rva);
        return at.info->name + rva;
    });
    // Callers in the compatibility captures (VITREO_CAPTURE_OPENS): the
    // caller's module+rva; a caller inside the thunk slab names the export.
    winapi::capture::set_symbolizer(
        [&ctx](u64 addr) -> std::string {
            const auto at = ctx.module_mgr.module_for_address(static_cast<GuestAddr>(addr));
            if (at.info == nullptr) return {};
            char rva[24];
            std::snprintf(rva, sizeof rva, "+0x%x", at.rva);
            return at.info->name + rva;
        });
    // x64 guest accelerators are reached through guest-facing resolution, not
    // a patched sled (guest_accel.hpp): register them before the synthetic
    // modules' export veneers are written and before Step 6 binds imports.
    if (pe.is_64bit) {
        (void)winapi::install_guest_x64_accelerators(memory,
                                                     ctx.thunk_registry);
    }
    ctx.module_mgr.materialize_synthetic_modules();
    ctx.module_mgr.load_startup_module_dependencies();

    map_thunk_region(memory, ctx, pe);

    if (config.verbose) {
        VITREO_TRACE( "[vitreo] ThunkRegistry: %zu DLLs, %zu functions, "
                     "thunk region [0x%llx..0x%llx)\n",
                     ctx.thunk_registry.dll_count(),
                     ctx.thunk_registry.function_count(),
                     static_cast<unsigned long long>(ctx.thunk_registry.thunk_base()),
                     static_cast<unsigned long long>(ctx.thunk_registry.thunk_end()));
    }
}

// Step 6: bind imports, or start an IL-only image at _CorExeMain.
std::optional<RunResult> resolve_process_start(
    const RunConfig& config, RuntimeContext& ctx, GuestMemory& memory,
    const pe::ParsedPe& pe, const std::vector<u8>& pe_data,
    const pe::MappedImage& image, bool il_only_exe, GuestAddr& process_start) {
    if (il_only_exe) {
        // The loader binds nothing in an IL-only image; it loads mscoree.dll
        // and starts the process at _CorExeMain (Learn _CorValidateImage:
        // "regardless of the entry point specified in the executable").
        auto cor_exe_main =
            ctx.thunk_registry.get_thunk_address("mscoree.dll", "_CorExeMain");
        if (cor_exe_main.is_err() ||
            ctx.module_mgr.load_library("mscoree.dll") == 0) {
            return RunResult{1, 0, "mscoree.dll!_CorExeMain unavailable", false};
        }
        process_start = cor_exe_main.value();
    } else {
        auto import_result = setup_imports(
            ctx, memory, pe, std::span<const u8>(pe_data),
            image.base_address, config.verbose);
        if (!import_result.success) {
            return import_result;
        }
    }
    return std::nullopt;
}

void seal_and_register_main_image(GuestMemory& memory, const pe::ParsedPe& pe,
                                  const std::vector<u8>& pe_data,
                                  const pe::MappedImage& image) {
    for (const auto& s : image.sections) {
        (void)memory.protect_region(s.guest_address, s.size, s.protection);
    }
    // The loader's own writes (relocations, imports, load config) are done:
    // from here on the image's pages are clean until the guest changes them.
    memory.images().register_image(GuestImageIdentity{
        image.base_address, image.base_address + image.image_size,
        GuestImageRegistry::identity_from_file(
            std::span<const u8>(pe_data), pe.size_of_headers, pe.image_base),
        pe.image_base});
    pe::register_load_config_volatile_metadata(memory, pe, image.base_address,
                                               static_cast<u32>(image.image_size));
}

// Step 7.
void init_primary_cpu(cpu::CpuState& cpu, RuntimeContext& ctx,
                      const pe::ParsedPe& pe, GuestAddr process_start) {
    if (pe.is_64bit) {
        cpu.init_long_mode();
    } else {
        cpu.init_protected_mode();
    }
    winapi::seed_windows_initial_cpu_state(cpu);
    // The guest's FP state is the one just seeded. Host start-up code on this
    // thread (framework initializers, Vitreo's own setup) can leave sticky
    // host FP exception flags set, and the first guest FSTSW/STMXCSR would
    // report them as its own (measured: CoreFoundation/IOKit left
    // FE_INEXACT set on the main thread). Threads Vitreo creates for guest
    // threads start with them clear.
    math::clear_host_fp_exceptions();
    cpu.rip = process_start;
    if (auto* main_thread =
            ctx.thread_mgr.get_thread(ctx.thread_mgr.main_thread_id())) {
        main_thread->start_address = process_start;
    }
    // CreateThread(dwStackSize = 0) takes the EXE's stack reserve/commit.
    ctx.thread_mgr.set_default_stack(pe.stack_reserve, pe.stack_commit);
}

// Where the outer thread-start registration sits below the primary stack's
// base; the inner one and the entry frame are below it.
constexpr u64 kX86StartFrameOuterBelowBase = 0x10;

bool install_primary_start_frames(GuestMemory& memory, const cpu::CpuState& cpu,
                                  const RunConfig& config) {
    return cpu::install_seh32_thread_start_frames(
               memory, cpu.seg.fs_desc.base,
               static_cast<u32>(config.stack_base - kX86StartFrameOuterBelowBase))
        .is_ok();
}

// Step 8: the primary thread's stack, guard page and entry frame.
std::optional<RunResult> allocate_primary_stack(
    const RunConfig& config, RuntimeContext& ctx, GuestMemory& memory,
    const pe::ParsedPe& pe, cpu::CpuState& cpu, u64& stack_bottom,
    u64& deallocation_stack) {
    const u64 effective_stack_size =
        (pe.is_64bit && config.stack_size < (4ULL * 1024ULL * 1024ULL))
            ? (4ULL * 1024ULL * 1024ULL)
            : config.stack_size;

    stack_bottom = config.stack_base - effective_stack_size;
    const u64 stack_slack = pe.is_64bit ? 0x20000ULL : 0ULL;
    const u64 mapped_stack_bottom = stack_bottom - stack_slack;
    const u64 mapped_stack_size = effective_stack_size + stack_slack;
    const u64 stack_allocation = ctx.vmm.virtual_alloc(
        mapped_stack_bottom, mapped_stack_size,
        winapi::MEM_RESERVE | winapi::MEM_COMMIT,
        winapi::PAGE_READWRITE);

    if (stack_allocation != mapped_stack_bottom) {
        return RunResult{1, 0, "Failed to allocate stack memory", false};
    }

    // Stack overflow guard for the main thread, the same measured 16 KiB the
    // worker threads get (guest_thread_context.cpp,
    // tools/oracle_probe/stack_overflow_probe.c). The x64 slack below
    // StackLimit used to be RW all the way down, so a runaway recursion in
    // JIT'd code -- which never checks StackLimit -- ran through it into
    // unmapped memory, and exception dispatch had nowhere left to write its
    // frame: no handler ran, and the guest's crash reporting never happened.
    // With the guard, the fault arrives with room to spare and dispatch turns
    // it into STATUS_STACK_OVERFLOW. StackLimit itself is unchanged.
    deallocation_stack = 0;
    if (pe.is_64bit) {
        constexpr u64 kStackOverflowGuardBytes = 0x4000;
        u32 old_protect = 0;
        if (ctx.vmm.virtual_protect(mapped_stack_bottom,
                                    kStackOverflowGuardBytes,
                                    winapi::PAGE_NOACCESS, &old_protect)) {
            deallocation_stack = mapped_stack_bottom;
        }
    }

    // Stack pointer starts at top of stack (grows downward)
    u64 stack_top;
    if (pe.is_64bit) {
        // x64: reserve shadow space + return address, then align.
        // The x64 ABI requires RSP to be 16-byte aligned before a CALL.
        // The CALL pushes an 8-byte return address, so at function entry
        // RSP ≡ 8 (mod 16). We simulate this by aligning to 16 first
        // (representing the caller's RSP) then subtracting 8.
        stack_top = config.stack_base - 0x28;
        stack_top &= ~0xFULL;               // 16-byte align (caller's RSP)
        stack_top -= 8;                      // after CALL: RSP ≡ 8 (mod 16)
    } else {
        // x86: the return address, below the two registrations the thread
        // starts with (installed once the TEB exists).
        stack_top = config.stack_base - kX86StartFrameOuterBelowBase -
                    cpu::SEH32_THREAD_START_INNER_BELOW_OUTER - 0x04;
        stack_top &= ~0x3ULL;               // 4-byte align
    }
    cpu.set_sp(stack_top);

    // Seed the entry frame with a sentinel so a normal return from the
    // process entrypoint terminates the process cleanly.
    if (pe.is_64bit) {
        (void)memory.write_u64(stack_top, PROCESS_RETURN_SENTINEL);
    } else {
        (void)memory.write_u32(stack_top, static_cast<u32>(PROCESS_RETURN_SENTINEL));
    }
    return std::nullopt;
}

// Step 8b.
void fill_teb_config(pe::TebConfig& teb_config, const RunConfig& config,
                     RuntimeContext& ctx, const pe::ParsedPe& pe,
                     const pe::MappedImage& image,
                     const std::string& win_exe_path,
                     const std::string& guest_cmdline, u64 stack_bottom,
                     u64 deallocation_stack, std::span<const u8> pe_data) {
    teb_config.stack_base   = config.stack_base;
    teb_config.stack_bottom = stack_bottom;
    teb_config.deallocation_stack = deallocation_stack;
    teb_config.image_base   = image.base_address;
    teb_config.process_id = ctx.process_mgr.get_current_process_id();
    teb_config.thread_id = ctx.thread_mgr.main_thread_id();
    teb_config.is_64bit     = pe.is_64bit;
    // The count GetSystemInfo reports: a 32-bit process sees at most the 32
    // processors its affinity mask can name.
    teb_config.number_of_processors = std::min<u32>(
        winapi::processor_topology::processor_count(), pe.is_64bit ? 64u : 32u);
    teb_config.image_path   = win_exe_path;
    teb_config.command_line = guest_cmdline;
    teb_config.command_line_va = ctx.env_mgr.cmdline_w_addr();
    teb_config.command_line_bytes = ctx.env_mgr.cmdline_w_bytes();

    // What the creator's STARTUPINFO leaves in the process parameters.
    const winapi::GuestStartupInfo& startup = winapi::guest_startup_info();
    teb_config.window_title = startup.title;
    // Every Vitreo process is on the interactive desktop; a creator that
    // names one (STARTUPINFO.lpDesktop) is passed through.
    const char* desktop = std::getenv("VITREO_STARTUP_DESKTOP");
    teb_config.desktop_info =
        desktop != nullptr && desktop[0] != '\0' ? desktop : "Winsta0\\Default";
    const u32 values[9] = {startup.x, startup.y, startup.x_size, startup.y_size,
                           startup.x_count_chars, startup.y_count_chars,
                           startup.fill_attribute, startup.flags, startup.show_window};
    for (usize i = 0; i < 9; ++i) teb_config.startup_values[i] = values[i];
    teb_config.runtime_data = startup.reserved2;
    teb_config.app_manifest_present = pe::pe_has_manifest(pe_data, pe);
    // The interactive console session, as ProcessIdToSessionId and
    // WTSGetActiveConsoleSessionId report it.
    teb_config.session_id = 1;
    teb_config.image_relocated = image.base_address != pe.image_base;
}

void list_teb_loaded_modules(pe::TebConfig& teb_config, RuntimeContext& ctx,
                             const pe::MappedImage& image, bool il_only_exe) {
    for (const GuestAddr module_base : ctx.module_mgr.get_all_module_handles()) {
        const auto* module = ctx.module_mgr.get_module_info_by_handle(module_base);
        if (module != nullptr) {
            pe::TebModuleInfo entry = winapi::ModuleManager::loader_entry_info(*module);
            entry.is_executable = module_base == image.base_address;
            // An IL-only executable's loader entry is NULL (cor_loader_probe).
            entry.entry_point = entry.is_executable && module->entry_point == 0
                ? (il_only_exe ? 0 : image.entry_point)
                : module->entry_point;
            teb_config.loaded_modules.push_back(entry);
        }
    }
}

std::optional<RunResult> setup_wow64_native_side(
    GuestMemory& memory, RuntimeContext& ctx, cpu::CpuState& cpu,
    const pe::ParsedPe& pe, const pe::MappedImage& image,
    const pe::TebConfig& teb_config, const pe::TebInfo& teb_info,
    const std::string& win_exe_path) {
    // The 64-bit side of a 32-bit process (core/pe/loader/wow64_side.hpp):
    // a 64-bit PEB whose loader list holds the image and the 64-bit ntdll,
    // and the initial thread's 64-bit TEB.
    if (!pe.is_64bit) {
        std::vector<pe::TebModuleInfo> native_modules;
        for (const auto& module : teb_config.loaded_modules) {
            if (module.is_executable) native_modules.push_back(module);
        }
        if (const auto ntdll = ctx.module_mgr.map_wow64_native_ntdll();
            ntdll.base != 0) {
            pe::TebModuleInfo entry;
            entry.base_address = ntdll.base;
            entry.path = "C:\\Windows\\System32\\ntdll.dll";
            entry.size_of_image = ntdll.size;
            native_modules.push_back(entry);
        }
        const u64 peb64 = pe::create_wow64_peb(
            memory, teb_info.peb_address, image.base_address, win_exe_path,
            native_modules);
        const u64 teb64 = peb64 == 0 ? 0
            : pe::create_wow64_teb(memory, teb_info.teb_address,
                                   teb_config.process_id, teb_config.thread_id);
        if (teb64 == 0) {
            return RunResult{1, 0, "Failed to set up the WoW64 64-bit TEB/PEB", false};
        }
        pe::apply_wow64_thread_state(cpu, teb64);
    }
    return std::nullopt;
}

void trace_primary_thread(const RunConfig& config, const pe::ParsedPe& pe,
                          const cpu::CpuState& cpu, const pe::TebInfo& teb_info) {
    if (config.verbose) {
        VITREO_TRACE( "[vitreo] TEB at 0x%llx, PEB at 0x%llx, %s base set\n",
                     static_cast<unsigned long long>(teb_info.teb_address),
                     static_cast<unsigned long long>(teb_info.peb_address),
                     pe.is_64bit ? "GS" : "FS");
    }

    if (config.verbose) {
        VITREO_TRACE( "[vitreo] CPU: RIP=0x%llx, RSP=0x%llx\n",
                     static_cast<unsigned long long>(cpu.rip),
                     static_cast<unsigned long long>(cpu.sp()));
    }
}

/// Map @p bytes as a read-only section view the process holds no handle to
/// (how Windows presents the API set schema and the activation context data:
/// region Type MEM_MAPPED, Protect PAGE_READONLY, data at the allocation
/// base). Returns 0 when it cannot be mapped.
GuestAddr map_readonly_system_section(RuntimeContext& ctx, GuestMemory& memory,
                                      const std::vector<u8>& bytes) {
    constexpr u32 kPageReadWrite = 0x04;
    constexpr u32 kFileMapWrite = 0x0002, kFileMapRead = 0x0004;
    if (bytes.empty()) return 0;
    const winapi::Handle section = ctx.fmm_mgr.create_file_mapping(
        winapi::FILE_MAPPING_INVALID_FILE, kPageReadWrite, bytes.size(), {});
    if (section == winapi::NULL_HANDLE) return 0;
    GuestAddr view = 0;
    const GuestAddr writable = ctx.fmm_mgr.map_view_of_file(section, kFileMapWrite, 0, 0);
    if (writable != 0) {
        (void)memory.write_bytes(writable, bytes.data(), bytes.size());
        (void)ctx.fmm_mgr.unmap_view_of_file(writable);
        view = ctx.fmm_mgr.map_view_of_file(section, kFileMapRead, 0, 0);
    }
    // The view keeps the section alive.
    (void)ctx.handle_table.close(section);
    return view;
}

/// The three read-only tables Windows hands every process through its PEB:
/// ApiSetMap (api_set_schema_probe), ActivationContextData for an image
/// with a manifest, and SystemDefaultActivationContextData
/// (actctx_data_probe).
void map_process_system_tables(RuntimeContext& ctx, GuestMemory& memory, GuestAddr peb,
                               bool is_64bit) {
    const auto set = [&](u32 offset64, u32 offset32, GuestAddr value) {
        if (value == 0) return;
        if (is_64bit) (void)memory.write_u64(peb + offset64, value);
        else (void)memory.write_u32(peb + offset32, static_cast<u32>(value));
    };
    set(0x68, 0x38, map_readonly_system_section(ctx, memory, pe::build_api_set_namespace()));
    set(0x2F8, 0x1F8, map_readonly_system_section(
                          ctx, memory, ctx.k32_ext_mgr.process_default_activation_context_data()));
    const winapi::sxs::ContextData system_default =
        winapi::sxs::system_default_context(is_64bit ? "amd64" : "x86");
    winapi::sxs::ActCtxDataRequest request;
    request.context = &system_default;
    // Spelled as Windows spells it here ("...\\WinSxs\\").
    request.application_dir = "C:\\Windows\\WinSxs\\";
    request.system_default = true;
    set(0x308, 0x200, map_readonly_system_section(
                          ctx, memory, winapi::sxs::build_activation_context_data(request)));
}

void bind_main_thread_to_managers(RuntimeContext& ctx, GuestMemory& memory,
                                  const pe::ParsedPe& pe,
                                  const pe::TebInfo& teb_info) {
    ctx.module_mgr.set_main_peb(static_cast<GuestAddr>(teb_info.peb_address));
    // PEB->ProcessParameters->Environment is the process's environment block.
    ctx.env_mgr.bind_process_parameters(
        static_cast<GuestAddr>(teb_info.peb_address), pe.is_64bit);
    map_process_system_tables(ctx, memory, static_cast<GuestAddr>(teb_info.peb_address),
                              pe.is_64bit);
    // PEB->LoaderLock (x64 +0x110, x86 +0xA0) is the loader lock itself.
    const GuestAddr loader_cs =
        pe.is_64bit
            ? static_cast<GuestAddr>(
                  memory.read_u64(teb_info.peb_address + 0x110).value_or(0))
            : static_cast<GuestAddr>(
                  memory.read_u32(teb_info.peb_address + 0xA0).value_or(0));
    ctx.cs_mgr.note_bitness(pe.is_64bit);
    (void)ctx.module_mgr.loader_mutex().bind_guest_section(ctx.cs_mgr, loader_cs);
    // PEB->ProcessHeap must equal GetProcessHeap() (heap_contract_probe peb_eq).
    ctx.heap_mgr.bind_peb(teb_info.peb_address, pe.is_64bit);
    (void)ctx.heap_mgr.get_process_heap();
    ctx.tls_mgr.register_teb(memory,
                             static_cast<GuestAddr>(teb_info.teb_address),
                             pe.is_64bit);
}

bool primary_thread_starts_suspended() {
    const char* value =
        std::getenv("VITREO_PRIMARY_THREAD_SUSPENDED");
    return value != nullptr && std::strcmp(value, "1") == 0;
}

// The primary thread as another process's Get/SetThreadContext sees it.
struct PrimaryThreadControl {
    RuntimeContext& ctx;
    GuestMemory& memory;
    cpu::CpuState& cpu;
    const bool is_64bit;
    const u64 peb_address;
    std::mutex primary_context_mutex;
    std::optional<cpu::CpuState> primary_context;
    // Set once the primary thread runs: another process's Get/SetThreadContext
    // then reads and writes the live (or parked) main thread.
    std::atomic<bool> primary_running{false};
    // The register file the primary thread starts from once released: what
    // GetThreadContext reports between the resume and the thread publishing
    // itself to the suspend registry (it has run no instruction yet).
    cpu::CpuState primary_start_state{};
    GuestAddr rtl_user_thread_start = 0;
};

cpu::CpuState reported_primary_start(const PrimaryThreadControl& primary) {
    const cpu::CpuState& cpu = primary.cpu;
    const bool is_64bit = primary.is_64bit;
    const u64 peb_address = primary.peb_address;
    const GuestAddr rtl_user_thread_start = primary.rtl_user_thread_start;
    cpu::CpuState state = cpu;
    for (u8 reg = 0; reg < 16; ++reg) {
        if (reg != static_cast<u8>(cpu::RegIndex::RSP)) state.gpr.set64(reg, 0);
    }
    state.rip = rtl_user_thread_start;
    if (is_64bit) {
        state.gpr.set64(static_cast<u8>(cpu::RegIndex::RCX), cpu.rip);
        state.gpr.set64(static_cast<u8>(cpu::RegIndex::RDX), peb_address);
    } else {
        state.gpr.set32(static_cast<u8>(cpu::RegIndex::RAX),
                        static_cast<u32>(cpu.rip));
        state.gpr.set32(static_cast<u8>(cpu::RegIndex::RBX),
                        static_cast<u32>(peb_address));
        // The x86 start stack is the one before the entry's return slot
        // (ESP = 0 mod 16, suspended_child_context_probe START sp_rem).
        state.set_sp(cpu.sp() + 4);
    }
    state.flags.rflags = 0x200;
    return state;
}

u32 serve_primary_context(PrimaryThreadControl& primary, bool set,
                          GuestAddr record, bool record_64bit) {
    RuntimeContext& ctx = primary.ctx;
    GuestMemory& memory = primary.memory;
    const bool is_64bit = primary.is_64bit;
    const GuestAddr rtl_user_thread_start = primary.rtl_user_thread_start;
    std::mutex& primary_context_mutex = primary.primary_context_mutex;
    std::optional<cpu::CpuState>& primary_context = primary.primary_context;
    std::atomic<bool>& primary_running = primary.primary_running;
    const cpu::CpuState& primary_start_state = primary.primary_start_state;
    constexpr u32 STATUS_SUCCESS = 0x00000000u;
    constexpr u32 STATUS_ACCESS_VIOLATION = 0xC0000005u;
    constexpr u32 STATUS_NOT_SUPPORTED = 0xC00000BBu;
    constexpr u32 STATUS_INVALID_PARAMETER = 0xC000000Du;
    // A 32-bit (WOW64) caller cannot address a 64-bit thread's
    // context: Windows fails it with ERROR_INVALID_PARAMETER for
    // every ContextFlags (wow64_cross_context_probe).
    if (!record_64bit && is_64bit) return STATUS_INVALID_PARAMETER;
    if (record_64bit != is_64bit || rtl_user_thread_start == 0) {
        std::fprintf(stderr,
                     "[vitreo] UNIMPLEMENTED kernel32!%sThreadContext: "
                     "%s-bit CONTEXT for a %s-bit primary thread\n",
                     set ? "Set" : "Get", record_64bit ? "64" : "32",
                     is_64bit ? "64" : "32");
        return STATUS_NOT_SUPPORTED;
    }
    std::lock_guard lock(primary_context_mutex);
    const bool running = primary_running.load(std::memory_order_acquire);
    const u32 main_tid = ctx.thread_mgr.main_thread_id();
    cpu::CpuState state;
    if (running) {
        // Learn GetThreadContext: valid for any thread the handle
        // grants THREAD_GET_CONTEXT; a running thread's snapshot is
        // its current register file (parked or live).
        if (main_tid == 0 ||
            !winapi::ThreadSuspendRegistry::instance().capture(main_tid, state)) {
            // Released but not yet running guest code (it publishes
            // its register file when it starts): Windows reports
            // the context it starts from. Only a thread that has
            // ended has none.
            const winapi::GuestThread* main_thread =
                main_tid != 0 ? ctx.thread_mgr.get_thread(main_tid) : nullptr;
            if (main_thread != nullptr && main_thread->terminated) {
                return 0xC0000008u;  // STATUS_INVALID_HANDLE
            }
            if (set) {
                static std::once_flag once;
                std::call_once(once, [] {
                    std::fprintf(stderr,
                                 "[vitreo] UNIMPLEMENTED kernel32!SetThreadContext: "
                                 "another process's primary thread between "
                                 "its resume and its first instruction\n");
                });
                return 0xC0000008u;
            }
            state = primary_start_state;
        }
    } else {
        state = primary_context.value_or(reported_primary_start(primary));
    }
    if (!set) {
        if (is_64bit) {
            const auto flags = memory.read_u32(
                record + cpu::kContext64FlagsOffset);
            if (!flags.is_ok() ||
                cpu::store_context64(memory, record, state,
                                     flags.value()) !=
                    cpu::Context64Status::Ok) {
                return STATUS_ACCESS_VIOLATION;
            }
            // EFlags as the thread holds it (store_context64 forces
            // bit 1, which a thread that has not run does not have).
            if ((flags.value() & 0x1u) != 0 &&
                !memory.write_u32(record + 0x44,
                                  static_cast<u32>(state.flags.rflags))
                     .is_ok()) {
                return STATUS_ACCESS_VIOLATION;
            }
            return STATUS_SUCCESS;
        }
        const auto flags = memory.read_u32(record);
        return flags.is_ok() &&
                       cpu::store_context32(memory, record, state,
                                            flags.value()) ==
                           cpu::Context32Status::Ok
                   ? STATUS_SUCCESS
                   : STATUS_ACCESS_VIOLATION;
    }
    if (is_64bit) {
        const auto status = cpu::load_context64(
            memory, record, state, /*restoring_current_thread=*/false);
        if (status == cpu::Context64Status::DebugRegistersUnsupported) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED kernel32!SetThreadContext: "
                         "DR7 arms a hardware breakpoint; no "
                         "debug-register support\n");
            return STATUS_NOT_SUPPORTED;
        }
        if (status != cpu::Context64Status::Ok) {
            return STATUS_ACCESS_VIOLATION;
        }
        // Learn SetThreadContext: privileged EFlags bits are silently
        // corrected; measured mask (value & 0x00210FD5) | 0x200.
        const u32 flags = memory.read_u32(
            record + cpu::kContext64FlagsOffset).value_or(0);
        if ((flags & 0x1u) != 0) {
            state.flags.rflags =
                (memory.read_u32(record + 0x44).value_or(0) &
                 0x00210FD5u) | 0x200u;
        }
    } else {
        const auto status = cpu::load_context32(memory, record, state);
        if (status == cpu::Context32Status::DebugRegistersUnsupported) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED kernel32!SetThreadContext: "
                         "DR7 arms a hardware breakpoint; no "
                         "debug-register support\n");
            return STATUS_NOT_SUPPORTED;
        }
        if (status != cpu::Context32Status::Ok) {
            return STATUS_ACCESS_VIOLATION;
        }
    }
    if (running) {
        return winapi::ThreadSuspendRegistry::instance().apply(main_tid, state)
                   ? STATUS_SUCCESS
                   : 0xC0000008u;
    }
    primary_context = state;
    return STATUS_SUCCESS;
}

std::optional<RunResult> publish_and_wait_for_initial_resume(
    ipc::RemoteMemoryServer& remote_memory_server, RuntimeContext& ctx,
    bool primary_thread_suspended, bool is_64bit, u64 peb_address,
    const pe::MappedImage& image) {
    if (!remote_memory_server.start(primary_thread_suspended)) {
        return RunResult{
            1, 0, "Failed to start guest process memory endpoint", false};
    }
    // A real handle duplicated from the process pseudo-handle can be
    // inherited by a child, which queries this process through that handle.
    if (auto* self = ipc::track_process(::getpid())) {
        self->client_id.store(ipc::guest_process_id());
        self->parent_client_id.store(
            static_cast<u32>(ctx.ntdll_mgr.current_parent_process_id()));
        self->publish_guest_metadata(
            {is_64bit, peb_address, image.base_address, true});
    }
    remote_memory_server.wait_for_initial_resume();
    return std::nullopt;
}

void adopt_primary_start_context(ipc::RemoteMemoryServer& remote_memory_server,
                                 PrimaryThreadControl& primary) {
    RuntimeContext& ctx = primary.ctx;
    cpu::CpuState& cpu = primary.cpu;
    std::optional<cpu::CpuState>& primary_context = primary.primary_context;
    cpu::CpuState& primary_start_state = primary.primary_start_state;
    std::atomic<bool>& primary_running = primary.primary_running;
    // The parent changed where the primary thread starts. A context equal
    // to the reported start state is the ordinary start and keeps it.
    std::lock_guard lock(primary.primary_context_mutex);
    if (primary_context.has_value()) {
        const cpu::CpuState reported = reported_primary_start(primary);
        const bool unchanged =
            primary_context->rip == reported.rip &&
            primary_context->sp() == reported.sp() &&
            primary_context->gpr.get64(static_cast<u8>(cpu::RegIndex::RCX)) ==
                reported.gpr.get64(static_cast<u8>(cpu::RegIndex::RCX)) &&
            primary_context->gpr.get64(static_cast<u8>(cpu::RegIndex::RAX)) ==
                reported.gpr.get64(static_cast<u8>(cpu::RegIndex::RAX));
        if (!unchanged) {
            cpu = *primary_context;
            ipc::ipc_log("primary thread starts at SetThreadContext rip=0x%llx",
                         static_cast<unsigned long long>(cpu.rip));
        }
    }
    // From here the handler serves the running main thread, and another
    // process's SuspendThread / ResumeThread park and release it.
    primary_start_state = cpu;
    primary_start_state.materialize_lazy_flags();
    primary_running.store(true, std::memory_order_release);
    remote_memory_server.set_primary_running_suspend_handler(
        [&ctx](bool suspend) {
            const u32 main_tid = ctx.thread_mgr.main_thread_id();
            if (main_tid == 0) return false;
            auto& registry = winapi::ThreadSuspendRegistry::instance();
            if (suspend) return registry.request_suspend(main_tid);
            registry.request_resume(main_tid);
            return true;
        });
}

// Step 8c.
void install_guest_callbacks(const RunConfig& config, cpu::CpuState& cpu,
                             GuestMemory& memory, RuntimeContext& ctx,
                             bool is_64bit, u64 peb_address) {
    install_window_message_callbacks(cpu, memory, ctx, is_64bit, peb_address);
    install_thread_callbacks(memory, ctx, is_64bit, peb_address);
    install_media_callbacks(cpu, memory, ctx, is_64bit, peb_address);
    install_crt_and_exception_callbacks(cpu, memory, ctx, is_64bit);
    install_module_and_com_callbacks(cpu, memory, ctx);

    if (config.verbose) {
        VITREO_TRACE( "[vitreo] WndProc callback configured\n");
    }
}

// Step 9: the guest-exit record.
void report_guest_exit(const RunConfig& config, RuntimeContext& ctx,
                       const cpu::CpuState& cpu, const RunResult& result) {
    ipc::ipc_log(
        "guest execution finished image='%s' exit_code=0x%08x success=%d "
        "instructions=%llu rip=0x%llx process_exited=%d",
        config.pe_path.c_str(), static_cast<u32>(result.exit_code),
        result.success ? 1 : 0,
        static_cast<unsigned long long>(result.instructions_executed),
        static_cast<unsigned long long>(cpu.rip),
        ctx.process_mgr.has_exited() ? 1 : 0);
    cpu::dump_opcode_counts();
    VITREO_LOG(
        "[vitreo] guest-exit pid=%d image='%s' exit_code=0x%08x success=%d "
        "instructions=%llu rip=0x%llx process_exited=%d\n",
        static_cast<int>(::getpid()), config.pe_path.c_str(),
        static_cast<u32>(result.exit_code), result.success ? 1 : 0,
        static_cast<unsigned long long>(result.instructions_executed),
        static_cast<unsigned long long>(cpu.rip),
        ctx.process_mgr.has_exited() ? 1 : 0);
    if (!result.success && !result.error_message.empty()) {
        // Keep a bounded, single-line diagnostic even when child teardown
        // prevents the caller from printing the command result.
        char reason[512];
        const usize length = std::min(sizeof(reason), result.error_message.size());
        for (usize index = 0; index < length; ++index) {
            const auto byte = static_cast<unsigned char>(result.error_message[index]);
            reason[index] = byte < 0x20 || byte == 0x7f ? ' ' : result.error_message[index];
        }
        std::fprintf(stderr, "[vitreo] guest-failure pid=%d reason=%.*s\n",
                     static_cast<int>(::getpid()), static_cast<int>(length), reason);
    }
    cpu::jit::dump_stack_proof_stats();
    std::fflush(stderr);

    // VITREO_DUMP_ON_EXIT=1 dumps the hostcall ring whenever a guest process
    // finishes. A child that exits *cleanly* leaves no crash artifact, so
    // there is otherwise nothing to explain why its main() returned -- which is
    // exactly the situation for a browser service that abandons its IPC
    // channel.
    if (switches::diag::dump_on_exit.read_now()) {
        vitreo_hostcall_dump("guest-exit");
    }
}

void complete_run_result(RunResult& result, RuntimeContext& ctx,
                         const RunConfig& config, bool process_elevated,
                         std::string& elevation_credential) {
    // Propagate chain-load request (if any) so the caller can re-invoke
    if (ctx.process_mgr.has_pending_launch()) {
        auto [path, args] = ctx.process_mgr.take_pending_launch();
        result.pending_launch_path = std::move(path);
        result.pending_launch_args = std::move(args);
        VITREO_TRACE("[vitreo] Chain-load pending: '%s'\n",
                     result.pending_launch_path.c_str());
    }

    result.process_elevated = process_elevated;
    result.elevation_credential = std::move(elevation_credential);
    result.token_context = config.token_context;
}

std::string capsule_name_for(const RunConfig& config) {
    return config.capsule_name.empty()
               ? std::string("default")
               : config.capsule_name;
}

// Step 4: relocate the main image unless it is IL-only.
std::optional<RunResult> relocate_main_image(
    const RunConfig& config, GuestMemory& memory, const pe::ParsedPe& pe,
    const std::vector<u8>& pe_data, const pe::MappedImage& image,
    const pe::ImagePlacement& placement, bool il_only_exe) {
    if (il_only_exe) {
        // Not relocated: no code in the image runs (cor_loader_probe).
    } else if (auto failure = apply_main_image_relocations(
            config, memory, pe, pe_data, image, placement)) {
        return *failure;
    }
    return std::nullopt;
}

// Step 5b: register every DLL and bind FLS to kernel32!ExitThread.
void register_runtime_dlls(RuntimeContext& ctx, GuestMemory& memory,
                           const pe::ParsedPe& pe) {
    register_all_dlls(ctx, memory, pe.is_64bit);
    ctx.fls_mgr.bind_runtime(memory, ctx.vmm,
        ctx.thunk_registry.get_thunk_address("kernel32.dll", "ExitThread").value());
}

GuestAddr rtl_user_thread_start_of(RuntimeContext& ctx) {
    const GuestAddr ntdll_base = ctx.module_mgr.get_module_handle("ntdll.dll");
    return ntdll_base != 0
        ? ctx.module_mgr.get_proc_address(ntdll_base, "RtlUserThreadStart")
        : 0;
}

void install_primary_context_handler(
    ipc::RemoteMemoryServer& remote_memory_server,
    PrimaryThreadControl& primary) {
    remote_memory_server.set_primary_context_handler(
        [&primary](bool set, GuestAddr record, bool record_64bit) -> u32 {
            return serve_primary_context(primary, set, record, record_64bit);
        });
}

} // namespace

// =============================================================================
// Helpers
// =============================================================================

// =============================================================================
// execute_pe Implementation
// =============================================================================

RunResult execute_pe(const RunConfig& request) {
    RunConfig config = request;
    prepare_host_process();

    // -------------------------------------------------------------------------
    // Step 0: Validate configuration
    // -------------------------------------------------------------------------
    if (config.pe_path.empty()) {
        return RunResult{1, 0, "No PE file path specified", false};
    }

    // -------------------------------------------------------------------------
    // Step 0.5: Resolve Windows paths to host capsule paths
    // -------------------------------------------------------------------------
    // If the user passes a Windows-style path (e.g. "C:\Program Files\App\app.exe"),
    // translate it to the corresponding host path inside the selected capsule.
    const std::string capsule_name = capsule_name_for(config);
    std::error_code capsule_error;
    const std::string capsule_root = std::filesystem::absolute(
        capsule_root_for(capsule_name), capsule_error).string();
    if (capsule_error) {
        return RunResult{1, 0, "Cannot resolve capsule root: " + capsule_error.message(), false};
    }
    prepare_capsule_root(capsule_root);
    HostPrewarm host_prewarm;
    host_prewarm.start();
    {
        // Compatibility captures read <capsule>/vitreo-capture.conf so every
        // process in the capsule captures whatever environment it inherited,
        // and filter on the guest image name as well as the host name.
        const std::string& pe = config.pe_path;
        const usize slash = pe.find_last_of("\\/");
        winapi::capture::configure(
            capsule_root, slash == std::string::npos ? pe : pe.substr(slash + 1));
    }

    bool pe_from_image = false;
    const std::string resolved_path =
        resolve_pe_host_path(config.pe_path, capsule_root, pe_from_image);

    // An .msi or .msp is a Windows Installer package, not a PE. Explorer
    // opens those with msiexec; do that before the PE loader rejects them.
    if (auto installer = run_installer_package(
            config, capsule_root, capsule_name, resolved_path, pe_from_image)) {
        return *installer;
    }

    // -------------------------------------------------------------------------
    // Step 1: Read PE file from disk
    // -------------------------------------------------------------------------
    std::vector<u8> pe_data;
    bool il_only_exe = false;
    if (auto failure = load_pe_bytes(config, capsule_root, resolved_path,
                                     pe_from_image, pe_data, il_only_exe)) {
        return *failure;
    }

    // -------------------------------------------------------------------------
    // Step 2: Parse PE headers
    // -------------------------------------------------------------------------
    auto parse_result = pe::parse_pe(std::span<const u8>(pe_data));
    if (parse_result.is_err()) {
        return RunResult{1, 0,
            std::string("PE parse error: ") +
                pe::parse_error_message(parse_result.error()),
            false};
    }

    const auto& pe = parse_result.value();
    std::string elevation_credential = config.elevation_credential;
    bool process_elevated =
        config.token_context ==
        ipc::WorkerTokenContext::LocalSystemService;
    if (auto failure = resolve_launch_elevation(
            config, pe, pe_data, resolved_path, elevation_credential,
            process_elevated)) {
        return *failure;
    }

    trace_parsed_pe(config, pe);

    // -------------------------------------------------------------------------
    // Step 3: Set up guest memory and map PE sections
    // -------------------------------------------------------------------------
    // Windows always enables data execution prevention in 64-bit processes.
    GuestMemory memory(pe.is_64bit);
    cpu::jit::LinearReservationRegistration linear_fault_registration;

    configure_guest_memory_model(memory, linear_fault_registration, pe);
    if (config.stack_base == pe::PRIMARY_TEB_ADDRESS) {
        config.stack_base = pe::primary_teb_address(pe);
        pe::set_primary_peb_address(config.stack_base + pe::PRIMARY_PEB_OFFSET);
    }

    if (auto failure = install_system_pages(memory, pe)) {
        return *failure;
    }

    // Under identity mapping the executable's preferred ImageBase may belong to
    // the host process (the main thread stack is immovable), so a relocatable
    // image is rebased rather than refused. With no reserved holes recorded --
    // every translated run -- this returns the PE's own ImageBase unchanged.
    // A relocatable 64-bit executable is moved the way Windows' ASLR moves
    // it (pe::aslr_main_image_base); an IL-only image runs no code of its own
    // and stays put.
    auto placement = pe::select_image_base(
        memory, pe, il_only_exe ? GuestAddr{0} : pe::aslr_main_image_base(pe));
    if (auto failure = check_image_placement(pe, placement)) {
        return *failure;
    }
    // "Relocated" from here on means away from the base the file names.
    placement.relocated = placement.base != pe.image_base;

    auto map_result =
        pe::map_pe(memory, pe, std::span<const u8>(pe_data), placement.base);
    retry_map_off_host_memory(memory, pe, pe_data, placement, map_result);
    if (map_result.is_err()) {
        return RunResult{1, 0,
            std::string("Section mapping error: ") +
                pe::map_error_message(map_result.error()),
            false};
    }

    const auto& image = map_result.value();
    trace_mapped_image(config, image);

    // -------------------------------------------------------------------------
    // Step 4: Apply relocations (if needed)
    // -------------------------------------------------------------------------
    if (auto failure = relocate_main_image(config, memory, pe, pe_data, image,
                                           placement, il_only_exe)) {
        return *failure;
    }

    // -------------------------------------------------------------------------
    // Step 5: Instantiate all WinAPI managers
    // -------------------------------------------------------------------------
    // Compute the Windows-side exe path so GetCommandLineW returns a proper
    // Windows path (e.g. "C:\Program Files\MyApp\Setup.exe") instead of a
    // host path.  The guest command line must look like a native Windows
    // invocation.
    //
    // If the exe already lives inside a capsule drive tree, derive the
    // Windows path directly (no copy needed). Otherwise copy it into
    // C:\Vitreo\Apps so every Win32 API can resolve it through the VFS.
    std::string win_exe_path;
    // Owns the C:\Vitreo\Apps entry that publishes an external executable's
    // host directory to the guest. Declared here because the guest command
    // line, the module manager, and every later VFS lookup must all agree on
    // the name it chose.
    ExternalAppMapping app_mapping;
    if (auto failure = resolve_windows_exe_path(
            config, capsule_root, capsule_name, resolved_path,
            pe_from_image, win_exe_path, app_mapping)) {
        return *failure;
    }
    {
        // The capture's image name is the Windows one ("app.exe"), not the
        // spawn snapshot's "vitreo_launch_*.exe" a CreateProcess child loads.
        const usize slash = win_exe_path.find_last_of("\\/");
        winapi::capture::set_guest_image_name(
            slash == std::string::npos ? win_exe_path : win_exe_path.substr(slash + 1));
        diagnostics::api_capture_install_cpuid_observer();
    }

    // A CreateProcess-spawned child carries the full Windows command line
    // verbatim, because a browser subprocess needs its exact argv. Otherwise
    // reconstruct a "exe-path [args]" line from the resolved Windows exe path.
    std::string guest_cmdline = guest_command_line(config, win_exe_path);
    // Diagnostic: append arguments to matching guest command lines (both
    // switches must be set; the match keeps the append off unrelated children).
    if (const char* add = switches::app_cli::guest_cmdline_append.c_str()) {
        const char* match = switches::app_cli::guest_cmdline_append_match.c_str();
        if (add[0] != '\0' && match != nullptr && match[0] != '\0' &&
            guest_cmdline.find(match) != std::string::npos) {
            guest_cmdline += ' ';
            guest_cmdline += add;
        }
    }
    // The same from <capsule>/vitreo-capture.conf (cmdline_append[_match]),
    // which reaches children whose parent strips VITREO_* from the environment.
    guest_cmdline = winapi::capture::apply_cmdline_append(std::move(guest_cmdline));
    announce_guest_command_line(guest_cmdline);
    const bool console_attached = pe.subsystem == pe::Subsystem::WindowsCui;
    const auto inherited_handles = runtime::inherited_handle_values(
        config.inherited_pipes, config.inherited_sync, config.inherited_mappings,
        config.inherited_jobs);
    if (!inherited_handles) {
        return RunResult{1, 0, "Invalid inherited handle values", false};
    }
    RuntimeContext ctx(memory, guest_cmdline, capsule_name, pe.is_64bit,
                       pe.is_large_address_aware(), console_attached,
                       config.process_session, process_elevated,
                       elevation_credential,
                       config.token_context,
                       config.elevation_authorizer, *inherited_handles,
                       capsule_root);
#if defined(VITREO_ARCH_ARM64)
    struct TranslationImageWorkerScope {
        ~TranslationImageWorkerScope() { stop_translation_image_workers(); }
    } translation_image_workers;
    // Ends before the context does, like the scope above.
    const Tier1Helpers tier1_helpers(memory, ctx.thunk_registry);
#endif
    install_gamepad_and_device_change(ctx);
    if (auto failure = configure_process_context(
            ctx, config, pe, pe_data, win_exe_path)) {
        return *failure;
    }

    ensure_capsule_directory_skeleton(ctx);
    set_guest_current_directory(ctx, config, win_exe_path);

    std::optional<ipc::ProcessRegistration> process_registration;

    register_main_module(ctx, memory, config, pe, pe_data, image,
                         win_exe_path, process_registration);
    open_image_sections_for_imports(config, memory, image);

    // -------------------------------------------------------------------------
    // Step 5b: Register all DLLs in ThunkRegistry
    // -------------------------------------------------------------------------
    register_runtime_dlls(ctx, memory, pe);

    if (auto failure = initialize_main_image_guard_cf(memory, ctx, pe, image)) {
        return *failure;
    }

    install_runtime_thunks(config, memory, ctx, pe);

    // -------------------------------------------------------------------------
    // Step 6: Resolve and patch imports
    // -------------------------------------------------------------------------
    GuestAddr process_start = image.entry_point;
    if (auto failure = resolve_process_start(config, ctx, memory, pe, pe_data,
                                             image, il_only_exe, process_start)) {
        return *failure;
    }

    seal_and_register_main_image(memory, pe, pe_data, image);

    // Windows CREATE_SUSPENDED exposes a fully initialized process address
    // space -- image, ntdll, TEB/PEB -- before the primary thread runs. A parent
    // writes PEB.pShimData via WriteProcessMemory while the child is still
    // suspended. Build that state first, then publish
    // the remote-memory endpoint and wait for ResumeThread.

    // -------------------------------------------------------------------------
    // Step 7: Set up CPU state
    // -------------------------------------------------------------------------
    cpu::CpuState cpu;
    init_primary_cpu(cpu, ctx, pe, process_start);

    // -------------------------------------------------------------------------
    // Step 8: Allocate stack in guest memory
    // -------------------------------------------------------------------------
    u64 stack_bottom = 0;
    u64 deallocation_stack = 0;
    if (auto failure = allocate_primary_stack(config, ctx, memory, pe, cpu,
                                              stack_bottom, deallocation_stack)) {
        return *failure;
    }

    // -------------------------------------------------------------------------
    // Step 8b: Set up Thread Environment Block (TEB)
    // -------------------------------------------------------------------------
    pe::TebConfig teb_config;
    fill_teb_config(teb_config, config, ctx, pe, image, win_exe_path,
                    guest_cmdline, stack_bottom, deallocation_stack,
                    std::span<const u8>(pe_data));
    list_teb_loaded_modules(teb_config, ctx, image, il_only_exe);
    // The image is mapped and nothing reads the file's bytes from here on.
    // They are private memory of the file's size, and this frame lives as
    // long as the guest.
    std::vector<u8>().swap(pe_data);

    auto teb_result = pe::setup_teb(memory, cpu, teb_config);
    if (teb_result.is_err()) {
        return RunResult{1, 0, "Failed to set up TEB/PEB", false};
    }
    if (!pe.is_64bit && !install_primary_start_frames(memory, cpu, config))
        return RunResult{1, 0, "Failed to set up the thread-start frames", false};

    const auto& teb_info = teb_result.value();

    if (auto failure = setup_wow64_native_side(memory, ctx, cpu, pe, image,
                                               teb_config, teb_info,
                                               win_exe_path)) {
        return *failure;
    }

    trace_primary_thread(config, pe, cpu, teb_info);

    // -------------------------------------------------------------------------
    // Step 8b2: Set up Thread Local Storage (TLS) from PE directory
    // -------------------------------------------------------------------------
    u64 pe_tls_callbacks_addr = 0; // VA of null-terminated TLS callback array
    if (auto failure = setup_main_image_tls(
            config, memory, ctx.module_mgr, pe, image, teb_info,
            win_exe_path, pe_tls_callbacks_addr)) {
        return *failure;
    }

    bind_main_thread_to_managers(ctx, memory, pe, teb_info);

    // CREATE_SUSPENDED boundary: PE/modules/TEB/PEB are mapped; primary thread
    // has not executed. Brokers may now Read/WriteProcessMemory / VirtualAllocEx
    // (including PEB.pShimData zeroing) before ResumeThread.
    const bool primary_thread_suspended = primary_thread_starts_suspended();
    const bool is_64bit = pe.is_64bit;
    const u64 peb_address = teb_info.peb_address;
    std::optional<GuestThreadContext> com_rpc_thread_context;
    bool com_rpc_jit_initialized = false;
    ipc::RemoteMemoryServer remote_memory_server(
        memory, ctx.vmm, &ctx.sync_mgr, &ctx.fmm_mgr, &ctx.handle_table,
        &ctx.file_mgr, &ctx.k32_ext_mgr);
    install_remote_memory_handlers(
        remote_memory_server, ctx, memory, is_64bit, peb_address,
        com_rpc_thread_context, com_rpc_jit_initialized);
    // Get/SetThreadContext from the parent while CREATE_SUSPENDED holds the
    // primary thread. Windows reports it at ntdll!RtlUserThreadStart with the
    // image entry in RCX/EAX and the PEB in RDX/EBX, on its initial stack
    // (thread_lifecycle_probe SUSPENDED_START); a context set now is where
    // the thread starts once resumed, after loader initialization.
    PrimaryThreadControl primary{ctx, memory, cpu, is_64bit, peb_address};
    primary.rtl_user_thread_start = rtl_user_thread_start_of(ctx);
    install_primary_context_handler(remote_memory_server, primary);
    if (auto failure = publish_and_wait_for_initial_resume(
            remote_memory_server, ctx, primary_thread_suspended, is_64bit,
            peb_address, image)) {
        return *failure;
    }
    adopt_primary_start_context(remote_memory_server, primary);

    // -------------------------------------------------------------------------
    // Step 8c: Set up wndproc callback for DispatchMessageW
    // -------------------------------------------------------------------------
    install_guest_callbacks(config, cpu, memory, ctx, is_64bit, peb_address);

    // -------------------------------------------------------------------------
    // Step 9: Run interpreter with thunk dispatch
    // -------------------------------------------------------------------------
    // The emitter's environment is the translation store key's from here on:
    // stop re-reading it per emission site (switches::freeze_emitter_environment).
    switches::freeze_emitter_environment();
    RunResult result = run_guest_primary_thread(
        config, ctx, memory, cpu, image, is_64bit, pe_tls_callbacks_addr,
        win_exe_path);
    report_guest_exit(config, ctx, cpu, result);

    shut_down_guest_process(ctx, result, config, app_mapping);
    complete_run_result(result, ctx, config, process_elevated,
                        elevation_credential);
    return result;
}

} // namespace vitreo::cli
