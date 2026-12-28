// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_open_registration.cpp
/// @brief Stream open family: fopen, _fsopen, fopen_s, _wfopen*, freopen.

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/io/vfs_status.hpp"
#include "core/memory/guest_memory.hpp"

#include <cerrno>
#include <cstdio>
#include <memory>
#include <mutex>
#include <span>
#include <optional>
#include <string>

namespace vitreo::winapi::crt_stdio_internal {

namespace {

// Open a stream and register a guest-visible FILE*. Returns 0 on failure.
// `share` is the _SH_* flag. On failure, `*out_errno` is set when non-null; a
// return of 0 with *out_errno==EINVAL may also need the invalid-parameter
// handler (caller decides via `*out_ip`). `out_doserrno` captures the backing
// Win32 error when the failure originated below the CRT.
//
// The registrar's helper lambdas are re-created over the context so the body
// reads as it did when it was a lambda in the registrar.
GuestAddr open_stream(const StdioContext& stdio, Marshaler& m, const std::string& path,
                const std::string& mode, i32 share, u32* out_errno = nullptr,
                bool* out_ip = nullptr, std::optional<u32>* out_doserrno = nullptr) {
    CrtStdioManager& mgr = stdio.mgr;
    capsule::Vfs& vfs = stdio.vfs;
    CrtMemoryManager& memory_manager = stdio.memory_manager;
    const crt_stdio_buffer::Layout& file_layout = stdio.file_layout;
    const auto alloc_fd_early = [&mgr]() -> i32 {
        return stdio_alloc_fd(mgr);
    };
    const auto allocate_stream_object = [&memory_manager, &file_layout](Marshaler& m) -> GuestAddr {
        return stdio_allocate_stream_object(memory_manager, m, file_layout);
    };
    const auto initialize_guest_binary_buffer =
        [&memory_manager](Marshaler& m, GuestAddr stream, VfsFile& file) {
            stdio_initialize_guest_binary_buffer(memory_manager, m, stream, file);
        };
    const auto bind_stream_descriptor =
        [&vfs, &memory_manager, &mgr](Marshaler& m, GuestAddr stream, VfsFile& file) {
            return stdio_bind_stream_descriptor(vfs, memory_manager, mgr, m, stream, file);
        };

    using capsule::AccessMode;
    using capsule::CreationDisposition;
    using capsule::ShareMode;

    if (out_errno) *out_errno = 0;
    if (out_ip) *out_ip = false;
    if (out_doserrno) out_doserrno->reset();

    // Skip leading whitespace (UCRT accepts " r").
    usize i = 0;
    while (i < mode.size() &&
           (mode[i] == ' ' || mode[i] == '\t')) ++i;
    if (i >= mode.size()) {
        if (out_errno) *out_errno = 22;
        if (out_ip) *out_ip = true;
        return 0;
    }

    const char access_ch = mode[i];
    if (access_ch != 'r' && access_ch != 'w' && access_ch != 'a') {
        if (out_errno) *out_errno = 22;
        if (out_ip) *out_ip = true;
        return 0;
    }
    ++i;
    bool has_plus = false;
    bool has_b = false;
    bool has_t = false;
    bool has_x = false;
    bool commit = false;
    // Optional modifiers after the access letter: + b t x, c/n (commit on
    // flush or not) and the CRT extensions T/D/N/S/R (ignored for open
    // semantics but accepted).
    while (i < mode.size()) {
        const char c = mode[i];
        if (c == '+') { has_plus = true; ++i; continue; }
        if (c == 'b') { has_b = true; ++i; continue; }
        if (c == 't') { has_t = true; ++i; continue; }
        if (c == 'x') { has_x = true; ++i; continue; }
        // "ccs=..." -- handled below, BOGUS detection included.
        if (c == 'c' && mode.compare(i, 4, "ccs=") == 0) break;
        if (c == 'c') { commit = true; ++i; continue; }
        if (c == 'n') { commit = false; ++i; continue; }
        // Temporary-file / noinherit / sequential / random -- accepted.
        if (c == 'T' || c == 'D' || c == 'N' || c == 'S' || c == 'R') { ++i; continue; }
        if (c == ',' || c == ' ') { ++i; continue; }
        // Unexpected character (e.g. second access letter in "rw").
        if (out_errno) *out_errno = 22;
        if (out_ip) *out_ip = true;
        return 0;
    }
    if (has_b && has_t) {
        if (out_errno) *out_errno = 22;
        if (out_ip) *out_ip = true;
        return 0;
    }
    // 'x' (exclusive create) is only valid with 'w' or 'a'.
    if (has_x && access_ch == 'r') {
        if (out_errno) *out_errno = 22;
        if (out_ip) *out_ip = true;
        return 0;
    }

    // Optional ", ccs=ENCODING" -- accept known encodings; reject BOGUS.
    // UTF-8 / UTF-16LE / UNICODE select the stream translation used by
    // fwprintf/fgetwc (Learn fopen ccs= and _O_U8TEXT/_O_U16TEXT).
    VfsFile::Encoding ccs_encoding = VfsFile::Encoding::None;
    const auto ccs_pos = mode.find("ccs=");
    if (ccs_pos != std::string::npos) {
        std::string enc;
        for (usize j = ccs_pos + 4; j < mode.size(); ++j) {
            if (mode[j] == ',' || mode[j] == ' ') break;
            enc.push_back(static_cast<char>(
                mode[j] >= 'A' && mode[j] <= 'Z' ? mode[j] + 32 : mode[j]));
        }
        if (enc == "utf-8") {
            ccs_encoding = VfsFile::Encoding::Utf8;
        } else if (enc == "utf-16le" || enc == "unicode") {
            ccs_encoding = VfsFile::Encoding::Utf16Le;
        } else {
            if (out_errno) *out_errno = 22;
            if (out_ip) *out_ip = true;
            return 0;
        }
    }

    AccessMode access = AccessMode::Read;
    CreationDisposition disp = CreationDisposition::OpenExisting;
    if (access_ch == 'w') {
        access = has_plus ? AccessMode::ReadWrite : AccessMode::Write;
        disp = has_x ? CreationDisposition::CreateNew
                     : CreationDisposition::CreateAlways;
    } else if (access_ch == 'a') {
        access = has_plus ? AccessMode::ReadWrite : AccessMode::Write;
        disp = has_x ? CreationDisposition::CreateNew
                     : CreationDisposition::OpenAlways;
    } else { // 'r'
        access = has_plus ? AccessMode::ReadWrite : AccessMode::Read;
        disp = CreationDisposition::OpenExisting;
    }

    const auto share_mode = crt_open_share(share, access).value_or(ShareMode::ReadWrite);

    if (alloc_fd_early() < 0 || !stdio_stream_slot_available()) {
        memory_manager.set_errno(24);
        if (out_errno) *out_errno = 24;
        return 0;
    }
    auto open_res = vfs.open(path, access, share_mode, disp);
    if (open_res.is_err()) {
        if (out_doserrno) {
            *out_doserrno = vfs_error_to_win32(open_res.error(), VfsNameCollision::FileExists);
        }
        if (out_errno) {
            using capsule::VfsError;
            switch (open_res.error()) {
                case VfsError::PathAlreadyExists: *out_errno = 17; break;
                case VfsError::FileNotFound:
                case VfsError::PathNotFound:
                case VfsError::DriveNotMounted: *out_errno = ENOENT_LOWIO; break;
                case VfsError::AccessDenied:
                case VfsError::SharingViolation:
                case VfsError::NotAFile: *out_errno = EACCES_LOWIO; break;
                case VfsError::OutOfMemory: *out_errno = 12; break;
                case VfsError::TooManyOpenFiles: *out_errno = EMFILE_LOWIO; break;
                case VfsError::DiskFull: *out_errno = 28; break;
                case VfsError::InvalidArgument: *out_errno = EINVAL_LOWIO; break;
                default: *out_errno = 5; break;
            }
        }
        return 0;
    }

    const GuestAddr fake_ptr = allocate_stream_object(m);
    if (fake_ptr == 0) {
        (void)vfs.close(open_res.value());
        if (out_errno) *out_errno = 12;
        return 0;
    }
    VfsFile vf;
    vf.layout = crt_stdio_buffer::layout_for(file_layout, m.cpu_is_64bit());
    vf.raw_handle = open_res.value();
    vf.text_mode = !has_b || ccs_encoding != VfsFile::Encoding::None;
    if (ccs_encoding != VfsFile::Encoding::None) {
        vf.encoding = ccs_encoding;
    } else if (vf.text_mode) {
        vf.encoding = VfsFile::Encoding::Acp;
    } else {
        vf.encoding = VfsFile::Encoding::None;
    }
    vf.append = (access_ch == 'a');
    vf.access = access;
    vf.commit = commit;
    // ccs= write modes start with a BOM (Learn fopen / Unicode stream I/O).
    if (ccs_encoding != VfsFile::Encoding::None &&
        (access_ch == 'w' || access_ch == 'a')) {
        bool need_bom = (access_ch == 'w');
        if (access_ch == 'a') {
            auto end = vfs.seek(vf.raw_handle, 0, capsule::SeekOrigin::End);
            need_bom = end.is_ok() && end.value() == 0;
            (void)vfs.seek(vf.raw_handle, 0, capsule::SeekOrigin::Begin);
        }
        if (need_bom) {
            if (ccs_encoding == VfsFile::Encoding::Utf8) {
                static constexpr u8 kBom8[] = {0xEF, 0xBB, 0xBF};
                (void)vfs.write(vf.raw_handle, std::span<const u8>(kBom8, 3));
            } else if (ccs_encoding == VfsFile::Encoding::Utf16Le) {
                static constexpr u8 kBom16[] = {0xFF, 0xFE};
                (void)vfs.write(vf.raw_handle, std::span<const u8>(kBom16, 2));
            }
        }
    }
    initialize_guest_binary_buffer(m, fake_ptr, vf);
    // Bind the stored stream: binding records state (the guest _flag cell).
    VfsFile& stored = stdio_arena().files[fake_ptr] = vf;
    (void)bind_stream_descriptor(m, fake_ptr, stored);
    return fake_ptr;
}

// FILE* _fsopen(const char* path, const char* mode, int shflag)
void crt_fsopen(Marshaler& m, StdioContext& c) {
    auto path_res = m.read_ansi_string(m.arg_ptr(0));
    auto mode_res = m.read_ansi_string(m.arg_ptr(1));
    if (path_res.is_err() || mode_res.is_err()) {
        m.set_return(0);
        return;
    }
    const GuestAddr file = open_stream(c, m, path_res.value(), mode_res.value(),
                                 static_cast<i32>(m.arg(2)));
    VITREO_TRACE("[crt] _fsopen(%s, %s) -> 0x%llx\n",
                 path_res.value().c_str(), mode_res.value().c_str(),
                 file);
    m.set_return(static_cast<u64>(file));
}

// FILE* _wfsopen(const wchar_t* path, const wchar_t* mode, int shflag)
void crt_wfsopen(Marshaler& m, StdioContext& c) {
    auto path_res = m.read_wide_string(m.arg_ptr(0));
    auto mode_res = m.read_wide_string(m.arg_ptr(1));
    if (path_res.is_err() || mode_res.is_err()) {
        m.set_return(0);
        return;
    }
    const GuestAddr file = open_stream(c, m, path_res.value(), mode_res.value(),
                                 static_cast<i32>(m.arg(2)));
    VITREO_TRACE("[crt] _wfsopen(%s, %s) -> 0x%llx\n",
                 path_res.value().c_str(), mode_res.value().c_str(),
                 file);
    m.set_return(static_cast<u64>(file));
}

// errno_t fopen_s/_wfopen_s(FILE** out, const char/wchar_t* path, ...)
template <bool Wide>
void crt_fopen_s(Marshaler& m, StdioContext& c) {
    const GuestAddr out = m.arg_ptr(0);
    u32 error = EINVAL_LOWIO;
    bool invalid = true;
    std::optional<u32> doserrno;
    if (out != 0 && m.write_ptr(out, 0).is_ok()) {
        const auto path = Wide ? m.read_wide_string(m.arg_ptr(1)) : m.read_ansi_string(m.arg_ptr(1));
        const auto mode = Wide ? m.read_wide_string(m.arg_ptr(2)) : m.read_ansi_string(m.arg_ptr(2));
        invalid = path.is_err() || mode.is_err();
        if (!invalid && !path.value().empty()) {
            const GuestAddr file = open_stream(c, m, path.value(), mode.value(),
                                         SH_SECURE, &error, &invalid, &doserrno);
            if (file != 0) {
                (void)m.write_ptr(out, file);
                m.set_return(0u);
                return;
            }
        }
    }
    if (doserrno) c.memory_manager.set_doserrno(*doserrno);
    c.memory_manager.set_errno(error);
    if (invalid) (void)c.memory_manager.invalid_parameter();
    m.set_return(error);
}

// void _lock_file(FILE*) / void _unlock_file(FILE*) (Learn): the calling
// thread owns that one stream; the owner's own calls and _lock_file nest.
// Which calls of other threads wait: tools/oracle_probe/crt_lock_file_probe.c.
void crt_lock_file(Marshaler& m, StdioContext& c) {
    own_stream(stdio_stream_key(c.crt_data, m.arg_ptr(0)));
}

void crt_unlock_file(Marshaler& m, StdioContext& c) {
    disown_stream(stdio_stream_key(c.crt_data, m.arg_ptr(0)));
}

void crt_fopen(Marshaler& m, StdioContext& c) {
    CrtMemoryManager& memory_manager = c.memory_manager;
    auto path_res = m.read_ansi_string(m.arg_ptr(0));
    auto mode_res = m.read_ansi_string(m.arg_ptr(1));
    if (path_res.is_err() || mode_res.is_err()) {
        VITREO_TRACE("[crt] fopen: failed to read args\n");
        m.set_return(0);
        return;
    }
    u32 err = 0;
    bool ip = false;
    const GuestAddr file = open_stream(c, m, path_res.value(), mode_res.value(),
                                 0x40, &err, &ip);
    if (file == 0) {
        if (err != 0) {
            (void)m.memory().write_u32(memory_manager.errno_addr(), err);
        }
        if (ip) (void)memory_manager.invalid_parameter();
        VITREO_TRACE("[crt] fopen(%s, %s) -> NULL\n",
                     path_res.value().c_str(), mode_res.value().c_str());
        m.set_return(0);
        return;
    }
    VITREO_TRACE("[crt] fopen(%s, %s) -> 0x%llx\n",
                 path_res.value().c_str(), mode_res.value().c_str(), file);
    m.set_return(static_cast<u64>(file));
}

// _wfopen(const wchar_t* filename, const wchar_t* mode) -> FILE*
void crt_wfopen(Marshaler& m, StdioContext& c) {
    CrtMemoryManager& memory_manager = c.memory_manager;
    auto path_res = m.read_wide_string(m.arg_ptr(0));
    auto mode_res = m.read_wide_string(m.arg_ptr(1));
    if (path_res.is_err() || mode_res.is_err()) {
        VITREO_TRACE("[crt] _wfopen: failed to read args\n");
        m.set_return(0);
        return;
    }
    u32 err = 0;
    bool ip = false;
    const GuestAddr file = open_stream(c, m, path_res.value(), mode_res.value(),
                                 0x40, &err, &ip);
    if (file == 0) {
        if (err != 0) {
            (void)m.memory().write_u32(memory_manager.errno_addr(), err);
        }
        if (ip) (void)memory_manager.invalid_parameter();
        m.set_return(0);
        return;
    }
    m.set_return(static_cast<u64>(file));
}

// In registration order (thunk addresses follow it).
constexpr ExportRow<StdioContext> kStdioOpenExports[] = {
    row<StdioContext, crt_fsopen>("_fsopen", 0, 0),
    row<StdioContext, crt_wfsopen>("_wfsopen", 0, 0),
    row<StdioContext, crt_fopen_s<false>>("fopen_s", 0, 0),
    row<StdioContext, crt_fopen_s<true>>("_wfopen_s", 0, 0),
    row<StdioContext, crt_lock_file>("_lock_file", 0, 0),
    row<StdioContext, crt_unlock_file>("_unlock_file", 0, 0),
    row<StdioContext, crt_fopen>("fopen", 1, 0),
    row<StdioContext, crt_wfopen>("_wfopen", 2, 0),
};

// ---- freopen ------------------------------------------------------------
//
// FILE* freopen(const char* path, const char* mode, FILE* stream)
//
// Reuses the caller's FILE* identity, which matters because guests
// reassign stdout/stderr this way and keep using the old pointer.
/// The body of freopen / _wfreopen / freopen_s / _wfreopen_s. Measured
/// (tools/oracle_probe/ucrt_gimp_probe.c, tests/oracle_data/
/// ucrt_gimp_probe{32,64}.expected): a NULL stream or a mode that does not
/// start with r, w or a is EINVAL through the invalid-parameter handler
/// with the stream untouched; a NULL path closes the stream and fails with
/// EBADF; a file that cannot be opened closes the stream and reports the
/// open error (ENOENT for a missing path). Success returns the same FILE*.
/// The old file is closed before the new one opens, so a stream can reopen
/// the file it has open; @p share is _SH_DENYNO, and for the _s forms, whose
/// files are not sharable (Learn freopen_s), SH_SECURE.
GuestAddr reopen_stream(Marshaler& m, StdioContext& c, const std::optional<std::string>& path,
                  const std::optional<std::string>& mode_arg, GuestAddr stream, i32 share,
                  u32* err, bool* ip) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtMemoryManager& memory_manager = c.memory_manager;
    CrtDataBlock& crt_data = c.crt_data;
    const crt_stdio_buffer::Layout& file_layout = c.file_layout;
    *err = 0;
    *ip = false;
    if (stream == 0 || !mode_arg || mode_arg->empty() ||
        ((*mode_arg)[0] != 'r' && (*mode_arg)[0] != 'w' && (*mode_arg)[0] != 'a')) {
        *err = 22;  // EINVAL
        *ip = true;
        return 0;
    }
    const std::string& mode = *mode_arg;
    auto close_old = [&]() {
        auto old = stdio_arena().files.find(stream);
        if (old == stdio_arena().files.end()) return;
        VfsFile& file = old->second;
        if (const GuestAddr buffer = file.guest_buffer; buffer != 0) {
            {
                // The guest's own fgetc must not find the buffer again: a
                // text stream has none.
                GuestStreamLock quiet(file);
                (void)m.write_u32(stream + crt_stdio_buffer::kMagic, 0);
                clear_guest_buffer_cells(file);
            }
            file.guest_buffer = 0;
            memory_manager.crt_free(buffer);
        }
        (void)vfs.close(file.raw_handle);
        stdio_arena().files.erase(old);
    };
    if (!path) {
        close_old();
        *err = 9;  // EBADF
        return 0;
    }

    using capsule::AccessMode;
    using capsule::CreationDisposition;
    using capsule::ShareMode;
    const bool has_w = mode[0] == 'w';
    const bool has_a = mode[0] == 'a';
    const bool has_plus = mode.find('+') != std::string::npos;
    const bool has_b = mode.find('b') != std::string::npos;

    AccessMode access = AccessMode::Read;
    CreationDisposition disp = CreationDisposition::OpenExisting;
    if (has_w) {
        access = has_plus ? AccessMode::ReadWrite : AccessMode::Write;
        disp = CreationDisposition::CreateAlways;
    } else if (has_a) {
        access = has_plus ? AccessMode::ReadWrite : AccessMode::Write;
        disp = CreationDisposition::OpenAlways;
    } else if (has_plus) {
        access = AccessMode::ReadWrite;
    }

    close_old();
    auto opened = vfs.open(*path, access,
                           crt_open_share(share, access).value_or(ShareMode::ReadWrite), disp);
    if (opened.is_err()) {
        using capsule::VfsError;
        switch (opened.error()) {
            case VfsError::FileNotFound:
            case VfsError::PathNotFound:
            case VfsError::DriveNotMounted: *err = 2; break;
            case VfsError::AccessDenied:
            case VfsError::SharingViolation:
            case VfsError::NotAFile: *err = 13; break;
            case VfsError::InvalidPath:
            case VfsError::InvalidArgument: *err = 22; break;
            default: *err = 5; break;
        }
        VITREO_TRACE("[crt] freopen(\"%s\", \"%s\") -> NULL\n", path->c_str(), mode.c_str());
        return 0;
    }
    if (has_a) {
        (void)vfs.seek(opened.value(), 0, capsule::SeekOrigin::End);
    }

    // Redirecting a standard stream is legitimate: the FILE* object
    // lives in the CRT data block, and binding it here makes later
    // fwrite/fprintf calls hit the file rather than the host console.
    VfsFile vf;
    vf.layout = crt_stdio_buffer::layout_for(file_layout, m.cpu_is_64bit());
    vf.raw_handle = opened.value();
    vf.text_mode = !has_b;
    vf.append = has_a;
    vf.access = access;
    stdio_initialize_guest_binary_buffer(memory_manager, m, stream, vf);
    // Bind the stored stream: binding records state (the guest _flag cell).
    VfsFile& stored = stdio_arena().files[stream] = vf;
    (void)stdio_bind_stream_descriptor(vfs, memory_manager, mgr, m, stream, stored);
    VITREO_TRACE("[crt] freopen(\"%s\", \"%s\", 0x%llx) -> 0x%llx%s\n", path->c_str(), mode.c_str(), stream, stream,
                 stdio_standard_stream_index(crt_data, stream) >= 0 ? " (standard stream redirected)" : "");
    return stream;
}

std::optional<std::string> opt_string(Marshaler& m, GuestAddr p, bool wide) {
    if (p == 0) return std::nullopt;
    auto r = wide ? m.read_wide_string(p) : m.read_ansi_string(p);
    if (r.is_err()) return std::nullopt;
    return r.value();
}

void report(Marshaler& m, StdioContext& c, u32 err, bool ip) {
    if (err) (void)m.memory().write_u32(c.memory_manager.errno_addr(), err);
    if (ip) (void)c.memory_manager.invalid_parameter();
}

// FILE* freopen(const char* path, const char* mode, FILE* stream) and
// FILE* _wfreopen(const wchar_t*, const wchar_t*, FILE*).
template <bool Wide>
void crt_freopen(Marshaler& m, StdioContext& c) {
    u32 err = 0;
    bool ip = false;
    const GuestAddr file = reopen_stream(m, c, opt_string(m, m.arg_ptr(0), Wide), opt_string(m, m.arg_ptr(1), Wide),
                                   m.arg_ptr(2), SH_DENYNO, &err, &ip);
    if (file == 0) report(m, c, err, ip);
    m.set_return(static_cast<u64>(file));
}

// errno_t freopen_s(FILE** out, const char* path, const char* mode, FILE*)
// and _wfreopen_s: the errno value is also the return; *out is the stream
// or NULL (measured "freopen_s nullstream/missing").
template <bool Wide>
void crt_freopen_s(Marshaler& m, StdioContext& c) {
    const GuestAddr out = m.arg_ptr(0);
    if (out == 0) {
        report(m, c, 22, true);  // "freopen_s nullout"
        m.set_return(22u);
        return;
    }
    u32 err = 0;
    bool ip = false;
    const GuestAddr file = reopen_stream(m, c, opt_string(m, m.arg_ptr(1), Wide), opt_string(m, m.arg_ptr(2), Wide),
                                   m.arg_ptr(3), SH_SECURE, &err, &ip);
    (void)m.write_ptr(out, file);
    if (file == 0) {
        report(m, c, err, ip);
        m.set_return(err);
        return;
    }
    m.set_return(0u);
}

// In registration order (thunk addresses follow it).
constexpr ExportRow<StdioContext> kStdioFreopenExports[] = {
    row<StdioContext, crt_freopen<false>>("freopen", 0, 0),
    row<StdioContext, crt_freopen<true>>("_wfreopen", 0, 0),
    row<StdioContext, crt_freopen_s<false>>("freopen_s", 0, 0),
    row<StdioContext, crt_freopen_s<true>>("_wfreopen_s", 0, 0),
};

} // namespace

/// fopen, _fsopen, fopen_s and the wide forms, plus _lock_file/_unlock_file.
void add_crt_stdio_open_exports(DllExports& exports, const StdioContext& ctx) {
    CrtMemoryManager& memory_manager = ctx.memory_manager;
    // Microsoft CRT fopen/_wfopen report the reason for NULL through guest
    // errno. Missing optional files must remain distinguishable from I/O errors.
    auto set_stream_open_error = [&memory_manager](Marshaler& m,
                                                    capsule::VfsError error) {
        using capsule::VfsError;
        u32 value = 5; // Windows EIO
        switch (error) {
            case VfsError::FileNotFound:
            case VfsError::PathNotFound:
            case VfsError::DriveNotMounted: value = 2; break; // ENOENT
            case VfsError::AccessDenied:
            case VfsError::SharingViolation:
            case VfsError::NotAFile: value = 13; break; // EACCES
            case VfsError::PathAlreadyExists: value = 17; break; // EEXIST
            case VfsError::TooManyOpenFiles: value = 24; break; // EMFILE
            case VfsError::OutOfMemory: value = 12; break; // ENOMEM
            case VfsError::DiskFull: value = 28; break; // ENOSPC
            case VfsError::InvalidPath:
            case VfsError::InvalidArgument: value = 22; break; // EINVAL
            default: break;
        }
        (void)m.memory().write_u32(memory_manager.errno_addr(), value);
    };

    // Owned by every entry (append_rows' shared_ptr overload).
    append_rows(exports, kStdioOpenExports, std::make_shared<StdioContext>(ctx));
}

/// freopen.
void add_crt_stdio_freopen_exports(DllExports& exports, const StdioContext& ctx) {
    // Owned by every entry (append_rows' shared_ptr overload).
    append_rows(exports, kStdioFreopenExports, std::make_shared<StdioContext>(ctx));
}

} // namespace vitreo::winapi::crt_stdio_internal
