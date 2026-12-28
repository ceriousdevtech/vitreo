// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_export_locking.cpp
/// @brief Classification and lock-wrapping of every registered stdio export.
///
/// The only place that wraps handlers in StdioArenaScope and StdioStateLock.

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/kernel32/process/process.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <string_view>
#include <utility>

namespace vitreo::winapi::crt_stdio_internal {

namespace {
/// Whether a call owns the stream it works on for its duration, as measured
/// for the UCRT by tools/oracle_probe/crt_lock_file_probe.c. fflush depends on
/// the stream.
bool export_owns_its_stream(std::string_view name) {
    if (name.ends_with("_nolock")) return false;
    constexpr std::string_view lock_free[] = {
        "feof", "ferror", "_filbuf", "_flsbuf", "_get_stream_buffer_pointers", "fflush"};
    return std::find(std::begin(lock_free), std::end(lock_free), name) == std::end(lock_free);
}
}  // namespace

/// Wrap every registered entry in the stdio lock domain.
void lock_crt_stdio_exports(DllExports& exports, const StdioContext& ctx,
                            std::shared_ptr<StdioArena> arena) {
    CrtStdioManager& mgr = ctx.mgr;
    CrtMemoryManager& memory_manager = ctx.memory_manager;
    CrtDataBlock& crt_data = ctx.crt_data;
    const auto standard_stream_index = [&crt_data](GuestAddr stream) -> i32 {
        return stdio_standard_stream_index(crt_data, stream);
    };

    // Keep the synchronization at the table owner rather than relying on each
    // individual thunk to remember which shared CRT structures it touches.
    // This also covers descriptor aliases created by fopen and consumed by
    // the low-I/O exports.
    for (auto& entry : exports.entries) {
        if (entry.name.starts_with("__vitreo_")) entry.internal = true;
        // Compute the binding once from the SDK stdio/io prototypes. The
        // common UCRT options parameter occupies two argument slots on x86.
        std::string_view api(entry.name);
        i32 fixed_index = -1;
        i32 file_argument = -1;
        bool common_options = false;
        constexpr std::string_view fd_apis[] = {
            "_read", "_write", "_close", "_setmode", "_dup", "_dup2",
            "_isatty", "_fstat", "_fstat32", "_fstat64", "_fstat64i32",
            "_fstat32i64", "_fstati64", "_lseek", "_lseeki64", "_tell",
            "_telli64", "_filelength", "_filelengthi64", "_locking",
            "_chsize", "_commit", "_fdopen"};
        const bool descriptor_argument =
            std::find(std::begin(fd_apis), std::end(fd_apis), api) != std::end(fd_apis);
        if (!descriptor_argument) {
            if (api.starts_with("__stdio_common_vf")) {
                common_options = true;
                file_argument = 1;
            } else {
                while (api.starts_with('_')) api.remove_prefix(1);
                if (api.ends_with("_nolock")) api.remove_suffix(7);
                if (api.starts_with('v')) api.remove_prefix(1);
                if (api.starts_with("fprintf") || api.starts_with("fwprintf") ||
                    api.starts_with("fscanf") || api.starts_with("fwscanf")) {
                    file_argument = 0;
                } else if (api.starts_with("printf") || api.starts_with("wprintf") ||
                           api == "putchar" || api == "putwchar" || api == "puts" || api == "putws") {
                    fixed_index = 1;
                } else if (api.starts_with("scanf") || api.starts_with("wscanf") ||
                           api == "getchar" || api == "getwchar" || api == "gets" || api == "gets_s") {
                    fixed_index = 0;
                } else {
                    constexpr std::pair<std::string_view, i32> file_apis[] = {
                        {"fgetc",0},{"getc",0},{"fgetwc",0},{"getwc",0},{"filbuf",0},
                        {"fclose",0},{"fflush",0},{"feof",0},{"ferror",0},{"clearerr",0},
                        {"fseek",0},{"ftell",0},{"fseeki64",0},{"ftelli64",0},{"rewind",0},
                        {"setbuf",0},{"setvbuf",0},{"fgetpos",0},{"fsetpos",0},{"getw",0},
                        {"get_stream_buffer_pointers",0},
                        {"fputc",1},{"putc",1},{"flsbuf",1},{"fputs",1},{"fputws",1},
                        {"ungetc",1},{"fputwc",1},{"putwc",1},{"ungetwc",1},{"putw",1},
                        {"fgets",2},{"fgetws",2},{"fread",3},{"fwrite",3},{"fread_s",4}};
                    for (const auto& [candidate, argument] : file_apis) {
                        if (api == candidate) { file_argument = argument; break; }
                    }
                }
            }
        }
        i32 owned_argument = -1;
        i32 owned_standard = -1;
        if (!descriptor_argument && export_owns_its_stream(entry.name)) {
            owned_argument = file_argument;
            owned_standard = fixed_index;
            if (api == "freopen" || api == "wfreopen") owned_argument = 2;
            else if (api == "freopen_s" || api == "wfreopen_s") owned_argument = 3;
            else if (api == "clearerr_s" || api == "pclose") owned_argument = 0;
            // The guest's own fgetc and ungetc when they leave it to the host.
            else if (entry.name == "__vitreo_fgetc_slow") owned_argument = 0;
            else if (entry.name == "__vitreo_ungetc_slow") owned_argument = 1;
        }
        const bool flush_api = entry.name == "fflush";
        const bool output_api = api.find("put") != std::string_view::npos ||
                                api.find("printf") != std::string_view::npos || api == "fwrite";
        const bool ordinary_fwrite = entry.name == "fwrite";
        const bool secure_fread = entry.name == "fread_s";
        const bool duplicate_target = api == "_dup2";
        const bool read_api = api == "_read";
        const bool ordinary_fread = api == "fread";
        const bool ordinary_fgets = api == "fgets";
        // msvcrt's __pioinfo mirror follows descriptor changes.
        const bool mirror_ioinfo = stdio_export_changes_descriptors(entry.name);
        // Per-entry state, so a closure per entry. The inner handler stays
        // an ExportHandler: a table row is wrapped exactly like a lambda.
        ExportHandler handler = std::move(entry.handler);
        entry.handler = [arena, handler = std::move(handler), fixed_index,
                         owned_argument, owned_standard, flush_api, output_api,
                         ordinary_fwrite, secure_fread,
                         descriptor_argument, file_argument, common_options,
                         ordinary_fread, ordinary_fgets, duplicate_target, read_api,
                         mirror_ioinfo, &crt_data,
                         &memory_manager, &mgr, standard_stream_index](Marshaler& marshaler) {
            StdioArenaScope arena_scope(*arena);
            if (!arena->inheritance_adopted && !guest_startup_info().reserved2.empty()) {
                // The creator's descriptors are this CRT's before any of its
                // exports looks at the table (lowio initialization).
                StdioStateLock adopt_lock;
                stdio_adopt_inherited(mgr, marshaler.cpu_is_64bit());
                if (crt_data.ioinfo_owner() == arena.get())
                    stdio_sync_ioinfo(mgr, crt_data, memory_manager);
            }
            // Zero-item transfers do no I/O or stream validation, and
            // parameter validation precedes waiting for the stream.
            const auto no_items = [&marshaler](i32 size, i32 count) {
                return marshaler.arg(size) == 0 || marshaler.arg(count) == 0;
            };
            const bool nothing_to_do =
                (ordinary_fread && (marshaler.arg(0) == 0 || no_items(1, 2))) ||
                (ordinary_fgets &&
                 (marshaler.arg(0) == 0 || static_cast<i32>(marshaler.arg(1)) <= 0)) ||
                (ordinary_fwrite && no_items(1, 2)) || (secure_fread && no_items(2, 3));
            GuestAddr stream_key = 0;
            if (owned_standard >= 0) {
                stream_key = standard_stream_key(owned_standard);
            } else if (owned_argument >= 0 || flush_api) {
                const i32 argument = flush_api ? 0 : owned_argument +
                    (common_options && !marshaler.cpu_is_64bit() ? 1 : 0);
                stream_key = stdio_stream_key(crt_data, marshaler.arg_ptr(argument));
            }
            if (flush_api) {
                StdioStateLock flush_lookup;
                if (!stdio_stream_has_flush(mgr, stream_key)) stream_key = 0;
            }
            // Before the descriptor and table locks: the owner needs both to
            // finish with the stream.
            const auto stream_lock = lock_stream(nothing_to_do ? 0 : stream_key);
            i32 standard_index = fixed_index;
            bool read_was_open = false;
            if (descriptor_argument || file_argument >= 0) {
                StdioStateLock lookup_lock;
                if (descriptor_argument) {
                    const auto fd = static_cast<i32>(marshaler.arg(0));
                    if (fd >= 0 && fd < lowio_limit()) {
                        standard_index = fd;
                        if (read_api) read_was_open = fd <= 2
                            ? std_descriptor(mgr, fd).kind != StdKind::Closed
                            : stdio_arena().descriptors.contains(fd);
                    }
                } else {
                    const i32 argument = file_argument +
                        (common_options && !marshaler.cpu_is_64bit() ? 1 : 0);
                    const GuestAddr stream = marshaler.arg_ptr(argument);
                    if (stream != 0) {
                        standard_index = standard_stream_index(stream);
                        if (standard_index < 0) {
                            auto file = stdio_arena().files.find(stream);
                            if (file != stdio_arena().files.end()) standard_index = file->second.host_std_fd;
                            if (standard_index < 0) {
                                for (i32 fd = 0; fd <= 2; ++fd) {
                                    auto descriptor = stdio_arena().descriptors.find(fd);
                                    if (descriptor != stdio_arena().descriptors.end() && descriptor->second.aliased_file == stream) {
                                        standard_index = fd;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (nothing_to_do) standard_index = -1;
            i32 second_index = -1;
            if (duplicate_target) {
                const auto target = static_cast<i32>(marshaler.arg(1));
                if (target >= 0 && target < lowio_limit() && target != standard_index) {
                    if (standard_index < 0) standard_index = target;
                    else {
                        second_index = std::max(standard_index, target);
                        standard_index = std::min(standard_index, target);
                    }
                }
            }
            auto descriptor_lock = descriptor_argument ? lock_lowio_descriptor(standard_index)
                                                       : lock_standard_descriptor(standard_index);
            auto second_descriptor_lock = lock_lowio_descriptor(second_index);
            StdioStateLock lock;
            if (output_api && stream_key != 0 && stream_key <= standard_stream_key(2)) {
                std_descriptor(mgr, static_cast<i32>(stream_key - standard_stream_key(0)))
                    .written = true;
            }
            if (read_api && read_was_open && (standard_index <= 2
                    ? std_descriptor(mgr, standard_index).kind == StdKind::Closed
                    : !stdio_arena().descriptors.contains(standard_index))) {
                // Native lowio blocking probe: an already validated read that
                // loses its descriptor while waiting fails EBADF without
                // invoking the invalid-parameter handler a second time.
                memory_manager.set_errno(EBADF_VALUE);
                marshaler.set_return(0xFFFFFFFFu);
                return;
            }
            handler(marshaler);
            if (mirror_ioinfo && crt_data.ioinfo_owner() == arena.get()) {
                stdio_sync_ioinfo(mgr, crt_data, memory_manager);
            }
        };
    }
}

} // namespace vitreo::winapi::crt_stdio_internal
