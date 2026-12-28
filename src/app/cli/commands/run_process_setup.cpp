// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// CLI-002: configuring the RuntimeContext - process identity, capsule tree, main module

#include "run_internal.hpp"
#include "runtime/process/runtime_context.hpp"
#include "capsule/vfs/host_filesystem.hpp"
#include "core/cpu/jit/jit_code_arena.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/memory/host_memory_floor.hpp"
#include "core/pe/mapper/section_mapper.hpp"
#include "core/pe/parser/manifest_info.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "core/sync/timed_condition.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/input_idle.hpp"
#include "ipc/process_registry.hpp"
#include "ipc/window_activity.hpp"
#include "platform/audio_activity.hpp"
#include "platform/process_sockets.hpp"
#include "runtime/execution/block_decoder.hpp"
#include "winapi/common/timer_resolution.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/thread/hidden_work.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "windowing/cocoa/user_preferences.hpp"
#include "windowing/contracts/pointer_state.hpp"
#include "windowing/resources/resource_walker.hpp"
#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_set>
#include <utility>
#include <malloc/malloc.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

namespace vitreo::cli {

namespace fs = std::filesystem;

std::optional<RunResult> configure_process_context(
    RuntimeContext& ctx, const RunConfig& config, const pe::ParsedPe& pe,
    const std::vector<u8>& pe_data, const std::string& win_exe_path) {
    if (ctx.thread_mgr.main_thread_id() == 0)
        return RunResult{1, 0, "Primary thread identity allocation failed", false};
    ctx.msg_queue.set_primary_thread_id(ctx.thread_mgr.main_thread_id());
    if (!ctx.scm_mgr.set_own_service_arguments_utf16(
            config.guest_service_arguments_utf16)) {
        return RunResult{1, 0, "Invalid encoded service argument", false};
    }
    ctx.sysinfo_mgr.set_windows_10_compatible(
        pe::pe_supports_windows_10(pe_data, pe));
    ctx.sysinfo_mgr.set_windows_81_compatible(
        pe::pe_supports_windows_81(pe_data, pe));
    // Child layered windows need a manifest targeting Windows 8 or later
    // (Learn: Window Features, "Layered Windows").
    ctx.window_mgr.set_child_layered_allowed(
        pe::pe_supports_windows_8(pe_data, pe) ||
        pe::pe_supports_windows_81(pe_data, pe) ||
        pe::pe_supports_windows_10(pe_data, pe));
    // Display modes below 32 bpp are emulated for an image that does not
    // target Windows 8 or later (Learn: EnumDisplaySettings).
    ctx.d3d9_mgr.set_low_color_modes_emulated(
        !(pe::pe_supports_windows_8(pe_data, pe) ||
          pe::pe_supports_windows_81(pe_data, pe) ||
          pe::pe_supports_windows_10(pe_data, pe)));
    // An image linked for a subsystem older than 6.0 sees SM_CXFRAME with
    // the padded border folded in (measured, s1win_display_probe).
    ctx.u32_ext_mgr.set_legacy_frame_metrics(pe.major_subsystem_version < 6);
    // A manifest <dpiAwareness> / <dpiAware> sets the process awareness
    // before any code runs (Learn: Setting the default DPI awareness).
    if (const i64 dpi_ctx = pe::pe_dpi_awareness_context(pe_data, pe); dpi_ctx != 0) {
        ctx.u32_ext_mgr.set_manifest_dpi_awareness_context(dpi_ctx);
    }
    // A Common-Controls 6.0 dependency makes the default activation context
    // give windows comctl32 v6's Button (BCM_* messages).
    ctx.msgsend_mgr.set_common_controls_v6(pe::pe_common_controls_v6(pe_data, pe));
    // Fusion activeCodePage=UTF-8 → GetACP / CP_ACP = 65001 (Win10 1903+).
    if (pe::pe_active_code_page_utf8(pe_data, pe)) {
        winapi::codepage::set_ansi_code_page(winapi::codepage::kCpUtf8);
    } else {
        winapi::codepage::set_ansi_code_page(winapi::codepage::kAnsiCodePage);
    }
    for (const auto& [name, value] : config.guest_environment) {
        ctx.env_mgr.set_variable(name, value);
    }
    // WOW64 view: a 32-bit process sees PROCESSOR_ARCHITECTURE=x86 and the
    // (x86) ProgramFiles whatever block it inherited.
    ctx.env_mgr.apply_process_bitness(pe.is_64bit);

    // Learn WaitForInputIdle: a console application satisfies the wait at
    // once. A waiter that started before this point is woken now.
    if (pe.subsystem == pe::Subsystem::WindowsCui) {
        if (auto* input_idle = ipc::current_process_input_idle()) {
            input_idle->publish(ipc::InputIdleBlock::kConsole);
        }
    }

    windowing::set_preference_program(win_exe_path);

    // Supply the stable executable name before any guest Win32 call can
    // initialize Cocoa. The generated host app bundle owns the Dock label;
    // this establishes the matching process and application-menu identity.
    if (pe.subsystem == pe::Subsystem::WindowsGui) {
        std::string requested_name = config.app_name;
        if (requested_name.empty()) {
            if (const char* inherited_name =
                    std::getenv("VITREO_MACOS_APP_NAME")) {
                requested_name = inherited_name;
            }
        }
        const std::string app_name = select_application_display_name(
            requested_name, {}, win_exe_path);
        if (!app_name.empty()) {
            ctx.cocoa_bridge.set_app_name(app_name);
        }
    }

    if (config.conpty_handles.empty()) {
        // The standard streams this process was really started with. A
        // terminal is its console; a pipe or file the host redirected is that
        // pipe or file to the guest too (Learn GetFileType, GetConsoleMode;
        // freeconsole_probe.expected).
        for (u32 index = 0; index < 3; ++index) {
            struct stat st {};
            if (::isatty(static_cast<int>(index)) || ::fstat(static_cast<int>(index), &st) != 0) continue;
            using Stream = winapi::ConsoleManager::HostStream;
            const Stream kind = S_ISREG(st.st_mode) ? Stream::Disk
                              : (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)) ? Stream::Pipe
                              : Stream::CharDevice;
            ctx.console_mgr.set_host_stream(index, kind);
            // A host file is a file to the guest: GetFileInformationByHandle,
            // GetFileSize, SetFilePointer and the rest answer as that file
            // (std_handle_probe cmd_redirect_file: type 1, gfibh ok).
            if (kind == Stream::Disk) {
                const winapi::Handle h = index == 0
                    ? ctx.console_mgr.console_input_handle()
                    : ctx.console_mgr.console_output_handle(index == 2);
                ctx.file_mgr.adopt_redirected_std_file(h, static_cast<int>(index));
            }
        }
    }

    if (!config.conpty_handles.empty()) {
        // The parent named the pseudoconsole's two pipe ends. Adopt them as
        // this process's console so console output becomes VT in the pipe the
        // parent reads, instead of going to the host stdout where the parent
        // would never see it. Ordered after the inherited pipes are imported:
        // the handles have to exist before anything can write to them.
        unsigned in_h = 0, out_h = 0;
        if (std::sscanf(config.conpty_handles.c_str(), "%u,%u", &in_h, &out_h)
                == 2) {
            ctx.console_mgr.set_handle_writer(
                [&ctx](winapi::Handle h, std::string_view bytes) {
                    return ctx.file_mgr.write_handle_bytes(h, bytes);
                });
            ctx.console_mgr.attach_pseudo_console(
                static_cast<winapi::Handle>(in_h),
                static_cast<winapi::Handle>(out_h));
        } else {
            std::fprintf(stderr,
                         "[conpty] malformed --conpty-handles '%s'\n",
                         config.conpty_handles.c_str());
        }
    }
    if (!config.inherited_pipes.empty() &&
        !ctx.file_mgr.import_inherited_named_pipes(config.inherited_pipes)) {
        return RunResult{1, 0, "Failed to import inherited named-pipe handles", false};
    }
    if (!config.inherited_sync.empty() &&
        !ctx.sync_mgr.import_inherited_handles(config.inherited_sync)) {
        return RunResult{1, 0, "Failed to import inherited sync handles", false};
    }
    if (!config.inherited_mappings.empty() &&
        !ctx.fmm_mgr.import_inherited_handles(config.inherited_mappings)) {
        return RunResult{
            1, 0, "Failed to import inherited file-mapping handles", false};
    }
    if (!config.inherited_jobs.empty() &&
        !ctx.k32_ext_mgr.import_inherited_job_handles(config.inherited_jobs)) {
        return RunResult{
            1, 0, "Failed to import inherited job handles", false};
    }
    // The creator's STARTUPINFO (CreateProcess): GetStartupInfo reports it,
    // and its std handles -- already imported above under the same numeric
    // values -- become this process's GetStdHandle values. Consumed here so a
    // grandchild launched another way does not inherit it.
    if (const char* si_text = std::getenv("VITREO_STARTUP_INFO")) {
        winapi::GuestStartupInfo si{};
        if (winapi::decode_guest_startup_info(si_text, si)) {
            const char* kinds_env = std::getenv("VITREO_STARTUP_STD_KINDS");
            const std::string kinds = kinds_env ? kinds_env : "n,n,n";
            constexpr u32 kStd[3] = {winapi::STD_INPUT_HANDLE,
                                     winapi::STD_OUTPUT_HANDLE,
                                     winapi::STD_ERROR_HANDLE};
            u32* values[3] = {&si.std_input, &si.std_output, &si.std_error};
            for (usize i = 0; i < 3; ++i) {
                const char kind = kinds.size() > i * 2 ? kinds[i * 2] : 'n';
                if (kind == 'n') continue;
                // No standard handle: a DETACHED_PROCESS child ('z'), or a
                // GUI child the creator would hand its console (GUI
                // processes get no console; std_handle_probe gui_inherit
                // from a console parent: h=null).
                if (kind == 'z' ||
                    ((kind == 'i' || kind == 'o' || kind == 'e') &&
                     pe.subsystem == pe::Subsystem::WindowsGui)) {
                    *values[i] = 0;
                    (void)ctx.console_mgr.set_std_handle(kStd[i], 0);
                    continue;
                }
                if (kind == 'i') {
                    *values[i] = ctx.console_mgr.console_input_handle();
                } else if (kind == 'o' || kind == 'e') {
                    // The creator's stdout ('o') or stderr ('e'), whichever
                    // slot of this child it fills.
                    *values[i] = ctx.console_mgr.console_output_handle(kind == 'e');
                }
                (void)ctx.console_mgr.set_std_handle(kStd[i], *values[i]);
            }
            if (const char* text = std::getenv("VITREO_STARTUP_TITLE")) si.title = text;
            // STARTUPINFO.cbReserved2 bytes, hex (createprocess side).
            if (const char* hex = std::getenv("VITREO_STARTUP_RESERVED2")) {
                const auto nibble = [](char c) -> int {
                    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
                };
                for (usize k = 0; hex[k] != '\0' && hex[k + 1] != '\0'; k += 2) {
                    const int hi = nibble(hex[k]), lo = nibble(hex[k + 1]);
                    if (hi < 0 || lo < 0) { si.reserved2.clear(); break; }
                    si.reserved2.push_back(static_cast<u8>(hi * 16 + lo));
                }
            }
            winapi::guest_startup_info() = si;
            // STARTF_TITLEISAPPID: lpTitle is this process's AppUserModelID
            // and its explicit process identity (window_propstore_probe).
            constexpr u32 kStartfTitleIsAppId = 0x00001000u;
            const char* title = std::getenv("VITREO_STARTUP_TITLE");
            if ((si.flags & kStartfTitleIsAppId) != 0 && title && title[0] != '\0') {
                const std::vector<u16> wide = winapi::utf8_to_utf16(title);
                ctx.shell_mgr.set_explicit_app_user_model_id(
                    std::u16string(wide.begin(), wide.end()));
            }
        }
        ::unsetenv("VITREO_STARTUP_TITLE");
        ::unsetenv("VITREO_STARTUP_RESERVED2");
        ::unsetenv("VITREO_STARTUP_INFO");
        ::unsetenv("VITREO_STARTUP_STD_KINDS");
    }

    return std::nullopt;
}

void ensure_capsule_directory_skeleton(RuntimeContext& ctx) {
    // Ensure standard Windows directory structure exists in the capsule.
    // This handles capsules created before directory bootstrapping was added.
    std::string c_root = ctx.capsule_root() + "/drives/c";
    std::error_code ec;
    for (const char* dir : {
        "/Windows",
        "/Windows/System32",
        "/Windows/SysWOW64",
        "/Windows/Fonts",
        "/Windows/Temp",
        "/Windows/Installer",  // the Windows Installer's cache and custom-action temp folder
        "/Program Files",
        "/Program Files/Common Files",
        "/Program Files (x86)",
        "/Program Files (x86)/Common Files",
        "/ProgramData",
        "/ProgramData/Microsoft/Windows/Start Menu",
        "/ProgramData/Microsoft/Windows/Start Menu/Programs",
        "/ProgramData/Microsoft/Windows/Start Menu/Programs/Startup",
        // Shell folders -- installers place shortcuts here; must match the
        // guest paths in HKCU\...\Explorer\Shell Folders (init_defaults).
        "/Windows/Desktop",
        "/Windows/Start Menu",
        "/Windows/Start Menu/Programs",
        "/Windows/Start Menu/Programs/Startup",
        "/Users",
        "/Users/Public",
        "/Users/Public/Desktop",
        "/Users/Default",
        "/Users/Default/Desktop",
        "/Users/Default/Documents",
        "/Users/Default/Downloads",
        "/Users/Default/Start Menu",
        "/Users/Default/Start Menu/Programs",
        "/Users/Default/Start Menu/Programs/Startup",
        "/Users/Default/AppData",
        "/Users/Default/AppData/Local",
        "/Users/Default/AppData/Local/Temp",
        "/Users/Default/AppData/Roaming",
        "/Users/Default/AppData/LocalLow",
        // The rest of a Windows 10 profile: SHGetKnownFolderPath /
        // SHGetFolderPathW verify that a folder is present unless the
        // caller passes *_FLAG_DONT_VERIFY (shell_paths_probe.expected),
        // and these exist on every freshly created profile.
        "/Users/Default/Music",
        "/Users/Default/Pictures",
        "/Users/Default/Videos",
        "/Users/Default/Saved Games",
        "/Users/Default/Contacts",
        "/Users/Default/Favorites",
        "/Users/Default/Links",
        "/Users/Default/Searches",
        "/Users/Default/3D Objects",
        "/Users/Default/AppData/Roaming/Microsoft/Windows/Start Menu/Programs/Startup",
        "/Users/Default/AppData/Roaming/Microsoft/Windows/Start Menu/Programs/Administrative Tools",
        "/Users/Default/AppData/Roaming/Microsoft/Windows/Recent",
        "/Users/Default/AppData/Roaming/Microsoft/Windows/SendTo",
        "/Users/Default/AppData/Roaming/Microsoft/Windows/Templates",
        "/Users/Default/AppData/Roaming/Microsoft/Windows/Network Shortcuts",
        "/Users/Default/AppData/Roaming/Microsoft/Windows/Printer Shortcuts",
        "/Users/Default/AppData/Roaming/Microsoft/Windows/Libraries",
        "/Users/Default/AppData/Local/Microsoft/Windows/INetCache",
        "/Users/Default/AppData/Local/Microsoft/Windows/INetCookies",
        "/Users/Default/AppData/Local/Microsoft/Windows/History",
        "/Users/Default/AppData/Local/Microsoft/Windows/Burn/Burn",
        "/Users/Default/AppData/Local/Programs",
        "/Users/Public/Documents",
        "/Users/Public/Downloads",
        "/Users/Public/Music",
        "/Users/Public/Pictures",
        "/Users/Public/Videos",
        "/Users/Public/Libraries",
        "/ProgramData/Microsoft/Windows/Start Menu/Programs/Startup",
        "/ProgramData/Microsoft/Windows/Start Menu/Programs/Administrative Tools",
        "/ProgramData/Microsoft/Windows/Templates",
        "/Windows/Fonts",
        "/Windows/SysWOW64",
        "/Windows/resources",
        "/Program Files/Common Files",
        "/Program Files (x86)/Common Files",
        "/Vitreo/Apps",
        // The DNS configuration parser requires this file. When
        // the Tcpip registry watch succeeds but hosts is missing, DNS
        // configuration never completes: it needs both the registry config
        // and the hosts file unless the watch itself failed.
        "/Windows/System32/drivers/etc",
    }) {
        fs::create_directories(c_root + dir, ec);
    }
    const fs::path hosts_path =
        c_root + "/Windows/System32/drivers/etc/hosts";
    if (!fs::exists(hosts_path, ec)) {
        std::ofstream hosts(hosts_path);
        if (hosts) {
            hosts << "# Vitreo capsule hosts file.\n"
                     "#\n"
                     "127.0.0.1       localhost\n"
                     "::1             localhost\n";
        }
    }
}

namespace {

using Clock = std::chrono::steady_clock;

/// Gives back what a program behind a game no longer uses. Starting up runs far
/// more code than sitting in the background does, and the memory its
/// translations and their records took is memory the game waits for.
class BehindGame {
public:
    /// Every poll. True once the game has been in front long enough to say
    /// that somebody is playing it.
    bool note(bool behind) {
        using namespace std::chrono_literals;
        using cpu::jit::JitCodeArena;
        const auto now = std::chrono::steady_clock::now();
        if (!behind) {
            if (m_stage != Stage::Waiting) JitCodeArena::set_behind_game(false);
            m_stage = Stage::Waiting;
            m_until.reset();
            return false;
        }
        if (!m_until) m_until = now + 10s;
        switch (m_stage) {
        case Stage::Waiting:
            if (now < *m_until) return false;
            JitCodeArena::set_behind_game(true);
            m_before = JitCodeArena::arena_bytes_used();
            // What runs in this time is what the program does back there.
            m_until = now + 20s;
            m_stage = Stage::Watching;
            break;
        case Stage::Watching:
            if (now < *m_until) break;
            m_until = now + 60s;
            m_stage = Stage::Giving;
            [[fallthrough]];
        case Stage::Giving:
            if (JitCodeArena::give_back_step(8) && now < *m_until) break;
            m_stage = Stage::Given;
            if (const usize after = JitCodeArena::arena_bytes_used(); after < m_before) {
                cpu::jit::JitCompiler::drop_dead_link_records();
                (void)malloc_zone_pressure_relief(nullptr, 0);
                std::fprintf(stderr,
                             "[jit] behind a game: translated code %zuMB -> %zuMB\n",
                             m_before >> 20, after >> 20);
            }
            break;
        case Stage::Given:
            break;
        }
        return true;
    }

private:
    enum class Stage : u8 { Waiting, Watching, Giving, Given };
    Stage m_stage{Stage::Waiting};
    std::optional<std::chrono::steady_clock::time_point> m_until;
    usize m_before{0};
};

/// Holds the threads of a helper process behind a game to what
/// winapi::HiddenWorkLimit gives them.
class HiddenWork {
public:
    /// Every poll. @p for_nobody: nobody waits for what this process draws, and
    /// it has no window of its own. @p relatives: the processes it may do that
    /// work for. Returns when to call again if the next poll is too late.
    std::optional<Clock::time_point> poll(Clock::time_point now, bool for_nobody,
                                          std::span<const u32> relatives) {
        using Limit = winapi::HiddenWorkLimit;
        const bool limited = for_nobody && !serves(now, relatives);
        if (limited != m_limited) {
            m_limited = limited;
            m_limit.reset();
            m_again.reset();
            m_reported = false;
            m_looked = now;
            m_computed = process_cpu_time();
            if (!limited) winapi::ThreadSuspendRegistry::instance().end_rests();
        }
        if (!limited) return std::nullopt;
        // What all threads together have used is one call to ask for. No single
        // one of them can have used up its share before that has.
        const auto computed = process_cpu_time();
        if (!m_again && m_looked != now &&
            (computed - m_computed) * Limit::kShare < now - m_looked) {
            return std::nullopt;
        }
        m_looked = now;
        m_computed = computed;
        std::vector<Limit::Thread> used;
        for (const auto& thread : winapi::ThreadManager::process_thread_cpu_times()) {
            used.push_back({thread.thread_id, thread.cpu});
        }
        m_again = m_limit.look(now, used, [this](u32 thread, Clock::time_point until) {
            winapi::ThreadSuspendRegistry::instance().request_rest(thread, until);
            if (std::exchange(m_reported, true)) return;
            std::fprintf(stderr,
                         "[behind-game] pid %d: thread %u computes for nobody; it gets 1/%d "
                         "of a core\n", ::getpid(), thread, Limit::kShare);
        });
        return m_again;
    }

private:
    [[nodiscard]] static std::chrono::nanoseconds process_cpu_time() {
        timespec used{};
        (void)::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &used);
        return std::chrono::seconds(used.tv_sec) + std::chrono::nanoseconds(used.tv_nsec);
    }

    /// A process may work for somebody without drawing anything: a server has a
    /// network connection, a download or a conversion reads and writes files.
    /// What redraws a page does neither. The sound of a page is computed in the
    /// page's process and played by another one.
    bool serves(Clock::time_point now, std::span<const u32> relatives) {
        constexpr auto kPeriod = std::chrono::seconds(10);
        constexpr u64 kBytesAPeriod = u64{1} << 20;
        // Sound is to begin and to go on without a gap.
        if (now >= m_listened + std::chrono::seconds(1)) {
            m_listened = now;
            if (std::any_of(relatives.begin(), relatives.end(), [](u32 pid) {
                    return platform::audio_output_running(static_cast<int>(pid));
                })) {
                m_heard = now;
            }
        }
        if (m_heard && now < *m_heard + kPeriod) return true;
        if (now < m_asked + kPeriod) return m_serves;
        const u64 bytes = capsule::HostFileSystem::bytes_moved();
        // The first reading says nothing yet.
        m_serves = m_asked == Clock::time_point{} || bytes - m_bytes >= kBytesAPeriod ||
                   platform::has_network_socket(::getpid());
        m_bytes = bytes;
        m_asked = now;
        return m_serves;
    }

    winapi::HiddenWorkLimit m_limit;
    bool m_limited{false};
    bool m_reported{false};
    std::optional<Clock::time_point> m_again;
    Clock::time_point m_looked{};
    std::chrono::nanoseconds m_computed{0};
    bool m_serves{true};
    u64 m_bytes{0};
    Clock::time_point m_asked{};
    Clock::time_point m_listened{};
    std::optional<Clock::time_point> m_heard;
};

/// Tells the processes behind this game whether it hides the pointer
/// (ipc::draws_for_nobody). Some games hide and show it with every frame.
class PointerNews {
public:
    void poll(bool front_game) {
        constexpr u32 kPollsHidden = 4;
        m_hidden_polls = windowing::pointer_hidden() ? std::min(m_hidden_polls + 1, kPollsHidden) : 0;
        const bool hidden = m_hidden_polls == kPollsHidden;
        if (!front_game) {
            m_told.reset();
        } else if (hidden != m_told) {
            const auto foreground = ipc::hwnd_registry_foreground();
            if (!foreground) return;
            windowing::tell_pointer_hidden(hidden);
            ipc::hwnd_registry_set_pointer_hidden(*foreground, hidden);
            m_told = hidden;
        }
    }

private:
    u32 m_hidden_polls{0};
    std::optional<bool> m_told;
};

// Keeps this process's scheduling in step with its windows. The registry's
// generation moves with every window change; a process that ends moves
// nothing, so the full answer is also refreshed now and then.
void start_window_activity_monitor() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            (void)pthread_setname_np("vitreo-window-activity");
            (void)pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
            constexpr auto kPoll = std::chrono::milliseconds(250);
            constexpr u32 kRefreshPolls = 20;
            std::optional<u64> seen;
            bool seen_audible = false;
            ipc::WindowStanding standing;
            BehindGame behind;
            HiddenWork hidden_work;
            PointerNews pointer;
            auto next_poll = Clock::now();
            for (u32 polls = 0;; ++polls) {
                const auto generation = ipc::hwnd_registry_scene_generation();
                const bool audible = platform::audio_output_running();
                if (polls % kRefreshPolls == 0 || generation != seen ||
                    audible != seen_audible) {
                    seen = generation;
                    seen_audible = audible;
                    standing = ipc::current_window_standing(audible);
                    winapi::ThreadManager::set_window_activity(standing.activity);
                    winapi::timer_resolution_set_out_of_sight(
                        standing.activity == ipc::WindowActivity::Background);
                    cpu::jit::JitCodeArena::note_window_standing(
                        standing.activity == ipc::WindowActivity::High,
                        standing.front_game);
                }
                pointer.poll(standing.front_game);
                const bool settled_behind = behind.note(standing.behind_game);
                const bool for_nobody = settled_behind && standing.draws_for_nobody;
                winapi::ThreadManager::set_draws_for_nobody(for_nobody);
                // Between them the pages behind a game held a gigabyte.
                set_decode_memo_out_of_sight(
                    settled_behind ||
                    ((standing.activity == ipc::WindowActivity::Low ||
                      standing.activity == ipc::WindowActivity::Background) &&
                     memory::host_memory_readings().pressure !=
                         memory::HostMemoryPressure::normal));
                next_poll = Clock::now() + kPoll;
                const bool helper = for_nobody && !standing.shows_window;
                for (auto turn_over = hidden_work.poll(Clock::now(), helper, standing.relatives);
                     turn_over && *turn_over < next_poll;
                     turn_over = hidden_work.poll(Clock::now(), helper, standing.relatives)) {
                    suspend_on_time(*turn_over);
                }
                suspend_on_time(next_poll);
            }
        }).detach();
    });
}

} // namespace

void register_main_module(
    RuntimeContext& ctx, GuestMemory& memory, const RunConfig& config,
    const pe::ParsedPe& pe, const std::vector<u8>& pe_data,
    const pe::MappedImage& image, const std::string& win_exe_path,
    std::optional<ipc::ProcessRegistration>& process_registration) {
    // Register the main executable so GetModuleFileNameW returns a valid
    // Windows path and expose the file inside the capsule so CreateFileW /
    // GetFileAttributesW can find it.
    {
        ctx.module_mgr.set_main_module(
            image.base_address,
            win_exe_path,
            pe.data_directories[pe::DIR_EXCEPTION].VirtualAddress,
            pe.data_directories[pe::DIR_EXCEPTION].Size);
        if (pe.data_directories[pe::DIR_TLS].Size != 0) {
            ctx.module_mgr.set_main_module_tls(
                pe.data_directories[pe::DIR_TLS].VirtualAddress,
                pe.is_64bit ? 64u : 32u);
        }
        ctx.module_mgr.register_main_module_exports(
            image.base_address,
            win_exe_path,
            image.base_address + image.image_size,
            pe.is_64bit ? 64u : 32u,
            std::span<const u8>(pe_data));
        ctx.file_ops_mgr.set_module_manager(&ctx.module_mgr);
        ctx.resource_mgr.set_module_manager(&ctx.module_mgr);

        // Expose the image filename to NtdllExtManager so
        // NtQuerySystemInformation(SystemProcessInformation) lists the
        // current process by its actual name instead of a placeholder.
        {
            std::string image_name = win_exe_path;
            auto sep = image_name.find_last_of("\\/");
            if (sep != std::string::npos) image_name = image_name.substr(sep + 1);
            ctx.ntdll_ext_mgr.set_main_image_name(image_name);
            const std::string process_capsule = ctx.capsule_root();
            auto snapshot_provider = [process_capsule] {
                return ipc::list_processes(process_capsule);
            };
            u32 parent_client = config.guest_parent_process_id;
            if (parent_client == 0) {
                const u32 host_parent = static_cast<u32>(::getppid());
                const auto initial_processes = snapshot_provider();
                const auto parent = std::find_if(
                    initial_processes.begin(), initial_processes.end(),
                    [host_parent](const ipc::ProcessSnapshotEntry& process) {
                        return process.host_pid == host_parent;
                    });
                if (parent != initial_processes.end()) parent_client = parent->pid;
            }
            ctx.ntdll_mgr.set_current_parent_process_id(parent_client);
            process_registration.emplace(
                ctx.capsule_root(), image_name, win_exe_path,
                ctx.thread_mgr.main_thread_id(), ipc::guest_process_id(),
                parent_client);
            start_window_activity_monitor();
            ctx.k32_ext_mgr.set_capsule_root(ctx.capsule_root());
            ctx.k32_ext_mgr.set_process_snapshot_provider(snapshot_provider);
            ctx.process_mgr.set_process_snapshot_provider(snapshot_provider);
            ctx.process_mgr.set_guest_metadata_resolver(
                [&ctx](const std::string& windows_image_path) {
                    return ctx.k32_ext_mgr.guest_process_metadata_for(windows_image_path);
                });
            ctx.iphlpapi_mgr.set_pid_allowlist_provider(
                [snapshot_provider]() -> std::unordered_set<u32> {
                    std::unordered_set<u32> pids;
                    for (const auto& proc : snapshot_provider()) {
                        pids.insert(proc.host_pid != 0 ? proc.host_pid : proc.pid);
                    }
                    return pids;
                });
        }

        VITREO_TRACE( "[vitreo] Main module: %s\n", win_exe_path.c_str());
    }

    // Wire PE resource directory info into the dialog manager
    if (pe.num_data_directories > pe::DIR_RESOURCE &&
        pe.data_directories[pe::DIR_RESOURCE].VirtualAddress != 0) {
        ctx.dialog_mgr.set_resource_info(
            image.base_address,
            pe.data_directories[pe::DIR_RESOURCE].VirtualAddress,
            pe.data_directories[pe::DIR_RESOURCE].Size);

        ctx.resource_mgr.set_resource_info(
            image.base_address,
            pe.data_directories[pe::DIR_RESOURCE].VirtualAddress,
            pe.data_directories[pe::DIR_RESOURCE].Size);

        ctx.k32_ext_mgr.set_resource_info(
            image.base_address,
            pe.data_directories[pe::DIR_RESOURCE].VirtualAddress,
            pe.data_directories[pe::DIR_RESOURCE].Size);

        ctx.u32_ext_mgr.set_resource_info(
            image.base_address,
            pe.data_directories[pe::DIR_RESOURCE].VirtualAddress,
            pe.data_directories[pe::DIR_RESOURCE].Size);

        ctx.winmm_mgr.set_resource_info(
            image.base_address,
            pe.data_directories[pe::DIR_RESOURCE].VirtualAddress,
            pe.data_directories[pe::DIR_RESOURCE].Size);

        if (config.verbose) {
            VITREO_TRACE( "[vitreo] Resource dir: RVA=0x%x, size=0x%x\n",
                         pe.data_directories[pe::DIR_RESOURCE].VirtualAddress,
                         pe.data_directories[pe::DIR_RESOURCE].Size);
        }

        // Extract the PE application icon and set it as the macOS dock icon
        auto ico_blob = windowing::extract_app_icon(
            memory, image.base_address,
            pe.data_directories[pe::DIR_RESOURCE].VirtualAddress,
            pe.data_directories[pe::DIR_RESOURCE].Size);
        if (!ico_blob.empty()) {
            ctx.cocoa_bridge.set_app_icon(ico_blob);
        }
    }
}

} // namespace vitreo::cli
