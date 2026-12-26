// SPDX-License-Identifier: LGPL-2.1-only

/// @file shlwapi_file_stream.cpp
/// @brief SHCreateStreamOnFileEx: an IStream over a Win32 file handle.
///
/// Learn (SHCreateStreamOnFileEx): opens or creates the file the way
/// CreateFile does, with grfMode's STGM access and sharing bits and the
/// STGM_CREATE / STGM_FAILIFTHERE x fCreate table. Every rule below that
/// Learn leaves open was measured on Windows 11 by
/// tools/oracle_probe/wine_staples_lib_probe.c (shcreatestreamonfileex;
/// identical on x86 and x64):
///  * NULL pszFile or ppstm, STGM_TRANSACTED, or the access value 3:
///    E_INVALIDARG with *ppstm untouched (null_path, null_out, transacted,
///    mode_rw_bits3); pstmTemplate is not used (template);
///  * an open failure is HRESULT_FROM_WIN32 of CreateFile's error, which stays
///    the last error, and *ppstm is NULL (failifthere_create_existing 80070050,
///    failifthere_open_missing 80070002, directory / bad_dir 80070003,
///    readonly_file_write 80070005); success leaves CreateFile's last error
///    (create_rw_existing err=b7);
///  * STGM_CREATE recreates an existing file whatever fCreate says
///    (create_failifthere_both size=0); dwAttributes apply to a created file
///    only (create_hidden attrs=22, attrs_on_open_existing attrs=20);
///  * the other STGM bits (CONVERT, SIMPLE, DIRECT_SWMR, NOSCRATCH,
///    DELETEONRELEASE, PRIORITY, NOSNAPSHOT) are accepted and change nothing
///    (deleteonrelease: the file survives Release);
///  * IStream: Write on a read-only stream STG_E_ACCESSDENIED; Read returns
///    S_FALSE when it reads fewer bytes than asked, including on a write-only
///    stream; Seek to a negative position HRESULT_FROM_WIN32
///    (ERROR_NEGATIVE_SEEK), an unknown origin E_INVALIDARG, past the end
///    allowed; SetSize / Commit / LockRegion / UnlockRegion S_OK; Revert and
///    Clone E_NOTIMPL; QueryInterface answers IUnknown, ISequentialStream and
///    IStream only; Stat: STGTY_STREAM, the file size and times, grfMode as
///    passed, pwcsName the file's name without its directory (NULL with
///    STATFLAG_NONAME), any other grfStatFlag value accepted.
///  * CopyTo would call the destination stream's Write from inside this
///    thunk, which needs nested guest dispatch: it fails loudly with E_NOTIMPL
///    (as the memory stream's CopyTo does).

#include "shlwapi_file_stream.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/com/ole32/com_core.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "capsule/vfs/vfs.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline shlwapi {
namespace {

constexpr u32 S_OK_HR = 0, S_FALSE_HR = 1;
constexpr u32 E_NOTIMPL_HR = 0x80004001u, E_NOINTERFACE_HR = 0x80004002u,
              E_INVALIDARG_HR = 0x80070057u, E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 STG_E_ACCESSDENIED_HR = 0x80030005u, STG_E_INVALIDPOINTER_HR = 0x80030009u;
constexpr u32 kErrorNegativeSeek = 131;

u32 hresult_from_win32(u32 error) noexcept {
    return error == 0 ? 0x80004005u /* E_FAIL */ : (0x80070000u | (error & 0xFFFFu));
}

struct FileStream {
    std::mutex mutex;
    u32 refs = 1;
    Handle file = 0;
    u32 mode = 0;
    bool readable = false;
    bool writable = false;
    std::u16string name;  ///< the file's name, without its directory
};

std::atomic<FileManager*> g_files{nullptr};
std::atomic<ComCoreManager*> g_com{nullptr};
std::mutex g_streams_mutex;
std::unordered_map<GuestAddr, std::shared_ptr<FileStream>> g_streams;

std::shared_ptr<FileStream> find_stream(GuestAddr object) {
    std::lock_guard lock(g_streams_mutex);
    const auto it = g_streams.find(object);
    return it == g_streams.end() ? nullptr : it->second;
}

constexpr std::array<std::string_view, 14> kMethodNames{{
    "Vitreo_FileStream_QueryInterface", "Vitreo_FileStream_AddRef", "Vitreo_FileStream_Release",
    "Vitreo_FileStream_Read", "Vitreo_FileStream_Write", "Vitreo_FileStream_Seek",
    "Vitreo_FileStream_SetSize", "Vitreo_FileStream_CopyTo", "Vitreo_FileStream_Commit",
    "Vitreo_FileStream_Revert", "Vitreo_FileStream_LockRegion", "Vitreo_FileStream_UnlockRegion",
    "Vitreo_FileStream_Stat", "Vitreo_FileStream_Clone",
}};

bool guid_is(const u8* g, u32 d1, u16 d2, u16 d3, std::array<u8, 8> d4) {
    u32 a; u16 b, c;
    std::memcpy(&a, g, 4); std::memcpy(&b, g + 4, 2); std::memcpy(&c, g + 6, 2);
    return a == d1 && b == d2 && c == d3 && std::memcmp(g + 8, d4.data(), 8) == 0;
}

void fs_query_interface(Marshaler& m) {
    const GuestAddr object = m.arg_ptr(0), iid_ptr = m.arg_ptr(1), out = m.arg_ptr(2);
    auto s = find_stream(object);
    std::array<u8, 16> iid{};
    if (s == nullptr || iid_ptr == 0 || out == 0 ||
        m.memory().read_bytes(iid_ptr, iid.data(), iid.size()).is_err()) {
        m.set_return(E_INVALIDARG_HR);
        return;
    }
    constexpr std::array<u8, 8> kOle{0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    const bool ok = guid_is(iid.data(), 0x00000000, 0, 0, kOle) ||   // IUnknown
                    guid_is(iid.data(), 0x0c733a30, 0x2a1c, 0x11ce,
                            {0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d}) ||  // ISequentialStream
                    guid_is(iid.data(), 0x0000000c, 0, 0, kOle);     // IStream
    if (!ok) {
        (void)m.write_ptr(out, 0);
        m.set_return(E_NOINTERFACE_HR);
        return;
    }
    {
        std::lock_guard lock(s->mutex);
        ++s->refs;
    }
    (void)m.write_ptr(out, object);
    m.set_return(S_OK_HR);
}

void fs_add_ref(Marshaler& m) {
    auto s = find_stream(m.arg_ptr(0));
    if (s == nullptr) { m.set_return(0u); return; }
    std::lock_guard lock(s->mutex);
    m.set_return(++s->refs);
}

void fs_release(Marshaler& m) {
    const GuestAddr object = m.arg_ptr(0);
    auto s = find_stream(object);
    if (s == nullptr) { m.set_return(0u); return; }
    u32 left = 0;
    {
        std::lock_guard lock(s->mutex);
        left = s->refs > 0 ? --s->refs : 0;
    }
    if (left == 0) {
        {
            std::lock_guard lock(g_streams_mutex);
            g_streams.erase(object);
        }
        if (FileManager* files = g_files.load(); files != nullptr) (void)files->close_file(s->file);
        if (ComCoreManager* com = g_com.load(); com != nullptr) com->co_task_mem_free_guest(object);
    }
    m.set_return(left);
}

void fs_read(Marshaler& m) {
    auto s = find_stream(m.arg_ptr(0));
    const GuestAddr buffer = m.arg_ptr(1), done_ptr = m.arg_ptr(3);
    const u32 want = m.arg32(2);
    FileManager* files = g_files.load();
    if (s == nullptr || files == nullptr) { m.set_return(E_INVALIDARG_HR); return; }
    if (buffer == 0) { m.set_return(STG_E_INVALIDPOINTER_HR); return; }
    u32 got = 0;
    const u32 saved = get_last_error();
    if (!files->read_file(s->file, buffer, want, 0, &got)) got = 0;
    set_last_error(saved);
    if (done_ptr != 0) (void)m.write_u32(done_ptr, got);
    m.set_return(got < want ? S_FALSE_HR : S_OK_HR);
}

void fs_write(Marshaler& m) {
    auto s = find_stream(m.arg_ptr(0));
    const GuestAddr buffer = m.arg_ptr(1), done_ptr = m.arg_ptr(3);
    const u32 count = m.arg32(2);
    FileManager* files = g_files.load();
    if (s == nullptr || files == nullptr) { m.set_return(E_INVALIDARG_HR); return; }
    if (done_ptr != 0) (void)m.write_u32(done_ptr, 0);
    if (!s->writable) { m.set_return(STG_E_ACCESSDENIED_HR); return; }
    if (buffer == 0) { m.set_return(STG_E_INVALIDPOINTER_HR); return; }
    u32 put = 0;
    if (!files->write_file(s->file, buffer, count, 0, &put)) {
        m.set_return(hresult_from_win32(get_last_error()));
        return;
    }
    if (done_ptr != 0) (void)m.write_u32(done_ptr, put);
    m.set_return(S_OK_HR);
}

void fs_seek(Marshaler& m) {
    // HRESULT Seek(LARGE_INTEGER dlibMove, DWORD dwOrigin, ULARGE_INTEGER*):
    // the 64-bit move is one argument on x64 and two stack slots on x86.
    const bool is64 = m.cpu_is_64bit();
    auto s = find_stream(m.arg_ptr(0));
    const i64 move = is64 ? static_cast<i64>(m.arg(1))
                          : static_cast<i64>(static_cast<u64>(m.arg32(1)) | (static_cast<u64>(m.arg32(2)) << 32));
    const u32 origin = m.arg32(is64 ? 2 : 3);
    const GuestAddr out = m.arg_ptr(is64 ? 3 : 4);
    FileManager* files = g_files.load();
    if (s == nullptr || files == nullptr) { m.set_return(E_INVALIDARG_HR); return; }
    if (origin > 2) { m.set_return(E_INVALIDARG_HR); return; }
    const u32 saved = get_last_error();
    const auto here = files->set_file_pointer64(s->file, 0, 1);
    const auto size = files->get_file_size64(s->file);
    set_last_error(saved);
    if (!here || !size) { m.set_return(hresult_from_win32(get_last_error())); return; }
    const i64 base = origin == 0 ? 0 : origin == 1 ? static_cast<i64>(*here) : static_cast<i64>(*size);
    const i64 target = base + move;
    if (target < 0) { m.set_return(hresult_from_win32(kErrorNegativeSeek)); return; }
    (void)files->set_file_pointer64(s->file, target, 0);
    set_last_error(saved);
    if (out != 0) (void)m.write_u64(out, static_cast<u64>(target));
    m.set_return(S_OK_HR);
}

void fs_set_size(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    auto s = find_stream(m.arg_ptr(0));
    const u64 want = is64 ? m.arg(1) : (static_cast<u64>(m.arg32(1)) | (static_cast<u64>(m.arg32(2)) << 32));
    FileManager* files = g_files.load();
    if (s == nullptr || files == nullptr) { m.set_return(E_INVALIDARG_HR); return; }
    const u32 saved = get_last_error();
    const auto size = files->get_file_size64(s->file);
    if (size && *size == want) { set_last_error(saved); m.set_return(S_OK_HR); return; }
    const auto here = files->set_file_pointer64(s->file, 0, 1);
    bool ok = here && files->set_file_pointer64(s->file, static_cast<i64>(want), 0) &&
              files->set_end_of_file(s->file);
    if (here) (void)files->set_file_pointer64(s->file, static_cast<i64>(*here), 0);
    if (!ok) { m.set_return(hresult_from_win32(get_last_error())); return; }
    set_last_error(saved);
    m.set_return(S_OK_HR);
}

void fs_copy_to(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    const GuestAddr read_ptr = m.arg_ptr(is64 ? 3 : 4);
    const GuestAddr written_ptr = m.arg_ptr(is64 ? 4 : 5);
    if (read_ptr != 0) (void)m.write_u64(read_ptr, 0);
    if (written_ptr != 0) (void)m.write_u64(written_ptr, 0);
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shlwapi!SHCreateStreamOnFileEx: IStream::CopyTo "
                             "(needs a nested guest call to the destination's Write)\n");
    });
    m.set_return(E_NOTIMPL_HR);
}

void fs_commit(Marshaler& m) {
    m.set_return(find_stream(m.arg_ptr(0)) != nullptr ? S_OK_HR : E_INVALIDARG_HR);
}

void fs_revert(Marshaler& m) { (void)m.arg_ptr(0); m.set_return(E_NOTIMPL_HR); }

void fs_lock_region(Marshaler& m) {
    // Measured S_OK on a file stream (lock / unlock). FileManager has no byte
    // range locks to take, and no other opener in this process can contend
    // for them through this stream.
    m.set_return(find_stream(m.arg_ptr(0)) != nullptr ? S_OK_HR : E_INVALIDARG_HR);
}

void fs_stat(Marshaler& m) {
    const bool is64 = m.cpu_is_64bit();
    auto s = find_stream(m.arg_ptr(0));
    const GuestAddr out = m.arg_ptr(1);
    const u32 flags = m.arg32(2);
    FileManager* files = g_files.load();
    if (s == nullptr || files == nullptr || out == 0) { m.set_return(STG_E_INVALIDPOINTER_HR); return; }
    // STATSTG: pwcsName, type, cbSize, mtime, ctime, atime, grfMode,
    // grfLocksSupported, clsid, grfStateBits, reserved -- 80 bytes on x64,
    // 72 on x86.
    const u32 size = is64 ? 80 : 72;
    const u32 type_at = is64 ? 8 : 4, size_at = is64 ? 16 : 8, mtime_at = is64 ? 24 : 16,
              ctime_at = mtime_at + 8, atime_at = mtime_at + 16, mode_at = is64 ? 48 : 40;
    std::vector<u8> st(size, 0);
    const auto put32 = [&](u32 at, u32 v) { std::memcpy(st.data() + at, &v, 4); };
    const auto put64 = [&](u32 at, u64 v) { std::memcpy(st.data() + at, &v, 8); };
    put32(type_at, 2);  // STGTY_STREAM
    const u32 saved = get_last_error();
    if (const auto bytes = files->get_file_size64(s->file)) put64(size_at, *bytes);
    set_last_error(saved);
    {
        const auto vh = files->vfs_handle_for(s->file);
        if (auto info = files->vfs().stat_handle(vh); info.is_ok()) {
            put64(mtime_at, info.value().last_write_time);
            put64(ctime_at, info.value().creation_time);
            put64(atime_at, info.value().last_access_time);
        }
    }
    put32(mode_at, s->mode);
    GuestAddr name = 0;
    constexpr u32 STATFLAG_NONAME = 1;
    if ((flags & STATFLAG_NONAME) == 0) {
        ComCoreManager* com = g_com.load();
        const u64 bytes = (s->name.size() + 1) * 2;
        name = com != nullptr ? com->co_task_mem_alloc_guest(bytes) : 0;
        if (name == 0) { m.set_return(E_OUTOFMEMORY_HR); return; }
        std::vector<u8> text(bytes, 0);
        std::memcpy(text.data(), s->name.data(), s->name.size() * 2);
        (void)m.memory().write_bytes(name, text.data(), text.size());
    }
    if (is64) put64(0, name); else put32(0, static_cast<u32>(name));
    if (m.memory().write_bytes(out, st.data(), st.size()).is_err()) {
        if (name != 0) g_com.load()->co_task_mem_free_guest(name);
        m.set_return(STG_E_INVALIDPOINTER_HR);
        return;
    }
    m.set_return(S_OK_HR);
}

void fs_clone(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(1);
    if (out != 0) (void)m.write_ptr(out, 0);
    m.set_return(E_NOTIMPL_HR);
}

} // namespace

void set_shlwapi_file_manager(FileManager* files) { g_files.store(files); }

namespace {

constexpr u32 STGM_WRITE = 0x1, STGM_READWRITE = 0x2, STGM_SHARE_EXCLUSIVE = 0x10,
              STGM_SHARE_DENY_WRITE = 0x20, STGM_SHARE_DENY_READ = 0x30,
              STGM_CREATE = 0x1000, STGM_TRANSACTED = 0x10000;
constexpr u32 CREATE_NEW = 1, CREATE_ALWAYS = 2, OPEN_EXISTING = 3;

std::string utf16_to_utf8_path(const std::u16string& wide) {
    std::string utf8;
    for (usize i = 0; i < wide.size(); ++i) {
        u32 cp = wide[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < wide.size()) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (static_cast<u32>(wide[++i]) - 0xDC00);
        }
        if (cp < 0x80) utf8.push_back(static_cast<char>(cp));
        else if (cp < 0x800) { utf8.push_back(static_cast<char>(0xC0 | (cp >> 6))); utf8.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
        else if (cp < 0x10000) { utf8.push_back(static_cast<char>(0xE0 | (cp >> 12))); utf8.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); utf8.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
        else { utf8.push_back(static_cast<char>(0xF0 | (cp >> 18))); utf8.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F))); utf8.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); utf8.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    }
    return utf8;
}

std::u16string read_wide(Marshaler& m, GuestAddr at) {
    std::u16string wide;
    for (u32 i = 0; i < 32768; ++i) {
        const auto unit = m.read_u16(at + static_cast<GuestAddr>(i) * 2);
        if (!unit.is_ok() || unit.value() == 0) break;
        wide.push_back(static_cast<char16_t>(unit.value()));
    }
    return wide;
}

/// Opens @p wide with @p access_bits (STGM_READ / WRITE / READWRITE), the
/// share bits of @p mode and @p disposition, and stores a new IStream in
/// *@p out (NULL on failure). Returns the HRESULT.
u32 open_file_stream(Marshaler& m, ComCoreManager* com, const std::u16string& wide, u32 mode,
                     u32 access_bits, u32 attributes, u32 disposition, GuestAddr out,
                     const char* api) {
    constexpr u32 GENERIC_READ = 0x80000000u, GENERIC_WRITE = 0x40000000u;
    constexpr u32 FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2;
    FileManager* files = g_files.load();
    ThunkRegistry* thunks = com != nullptr ? com->thunk_registry() : nullptr;
    if (files == nullptr || com == nullptr || thunks == nullptr) {
        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
        if (!reported.test_and_set()) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shlwapi!%s: no file "
                                 "manager or COM allocator in this process\n", api);
        }
        (void)m.write_ptr(out, 0);
        return E_NOTIMPL_HR;
    }
    g_com.store(com);
    const std::string utf8 = utf16_to_utf8_path(wide);
    const u32 access = access_bits == STGM_READWRITE ? (GENERIC_READ | GENERIC_WRITE)
                     : access_bits == STGM_WRITE ? GENERIC_WRITE : GENERIC_READ;
    const u32 share_bits = mode & 0x70;
    const u32 share = share_bits == STGM_SHARE_EXCLUSIVE ? 0u
                    : share_bits == STGM_SHARE_DENY_WRITE ? FILE_SHARE_READ
                    : share_bits == STGM_SHARE_DENY_READ ? FILE_SHARE_WRITE
                    : (FILE_SHARE_READ | FILE_SHARE_WRITE);
    const Handle file = files->create_file(utf8, access, share, disposition, attributes);
    if (file == 0 || file == static_cast<Handle>(-1) || file == 0xFFFFFFFFu) {
        (void)m.write_ptr(out, 0);
        return hresult_from_win32(get_last_error());
    }
    std::array<GuestAddr, kMethodNames.size()> methods{};
    for (usize i = 0; i < kMethodNames.size(); ++i) {
        auto thunk = thunks->get_thunk_address("shlwapi.dll", kMethodNames[i]);
        if (thunk.is_err()) {
            (void)files->close_file(file);
            (void)m.write_ptr(out, 0);
            return E_OUTOFMEMORY_HR;
        }
        methods[i] = thunk.value();
    }
    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
    const GuestAddr object = com->co_task_mem_alloc_guest(ptr * (1 + methods.size()));
    if (object == 0) {
        (void)files->close_file(file);
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    (void)m.write_ptr(object, object + ptr);
    for (usize i = 0; i < methods.size(); ++i) (void)m.write_ptr(object + ptr * (1 + i), methods[i]);
    auto state = std::make_shared<FileStream>();
    state->file = file;
    state->mode = mode;
    state->readable = access_bits != STGM_WRITE;
    state->writable = access_bits != 0;
    const usize slash = wide.find_last_of(u"\\/");
    state->name = slash == std::u16string::npos ? wide : wide.substr(slash + 1);
    {
        std::lock_guard lock(g_streams_mutex);
        g_streams[object] = std::move(state);
    }
    (void)m.write_ptr(out, object);
    return S_OK_HR;
}

} // namespace

void shlwapi_SHCreateStreamOnFileEx(Marshaler& m, ComCoreManager* com) {
    // HRESULT SHCreateStreamOnFileEx(LPCWSTR pszFile, DWORD grfMode,
    // DWORD dwAttributes, BOOL fCreate, IStream* pstmTemplate, IStream** ppstm)
    const GuestAddr path_ptr = m.arg_ptr(0);
    const u32 mode = m.arg32(1);
    const u32 attributes = m.arg32(2);
    const bool create = m.arg32(3) != 0;
    (void)m.arg_ptr(4);  // pstmTemplate: reserved, not used
    const GuestAddr out = m.arg_ptr(5);
    const u32 access_bits = mode & 0x3;
    if (path_ptr == 0 || out == 0 || access_bits == 3 || (mode & STGM_TRANSACTED) != 0) {
        m.set_return(E_INVALIDARG_HR);
        return;
    }
    const u32 disposition = (mode & STGM_CREATE) != 0 ? CREATE_ALWAYS : create ? CREATE_NEW : OPEN_EXISTING;
    m.set_return(open_file_stream(m, com, read_wide(m, path_ptr), mode, access_bits, attributes,
                                  disposition, out, "SHCreateStreamOnFileEx"));
}

// HRESULT SHCreateStreamOnFileA/W(LPCTSTR pszFile, DWORD grfMode, IStream**)
// Learn: SHCreateStreamOnFileEx "fully supports all STGM modes"; these do
// not. Measured (wine_staples_batch2_probe "-- SHCreateStreamOnFile", A and
// W identical, x86 == x64):
//  * grfMode may hold only the access bits, the share bits and STGM_CREATE;
//    any other bit (CONVERT, TRANSACTED, DELETEONRELEASE, SIMPLE, PRIORITY,
//    NOSCRATCH, NOSNAPSHOT, DIRECT_SWMR, 0x100) is E_INVALIDARG with *ppstm
//    NULL; a NULL ppstm is E_INVALIDARG;
//  * the access value 3 opens read/write, and so does STGM_CREATE |
//    STGM_WRITE (the stream reads back what it wrote);
//  * STGM_CREATE truncates or creates the file, otherwise it must exist;
//    an open failure is HRESULT_FROM_WIN32 of CreateFile's error, which stays
//    the last error, with *ppstm NULL (a NULL or empty name is
//    ERROR_PATH_NOT_FOUND, a directory ERROR_ACCESS_DENIED); success sets the
//    last error to 0;
//  * Stat's grfMode is grfMode as passed.
void shlwapi_SHCreateStreamOnFile(Marshaler& m, ComCoreManager* com, bool wide) {
    const GuestAddr path_ptr = m.arg_ptr(0);
    const u32 mode = m.arg32(1);
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) { m.set_return(E_INVALIDARG_HR); return; }
    if ((mode & ~(0x3u | 0x70u | STGM_CREATE)) != 0) {
        (void)m.write_ptr(out, 0);
        m.set_return(E_INVALIDARG_HR);
        return;
    }
    std::u16string name;
    if (path_ptr != 0) {
        if (wide) {
            name = read_wide(m, path_ptr);
        } else {
            std::vector<u8> bytes;
            for (u32 i = 0; i < 32768; ++i) {
                const u8 b = m.read_u8(path_ptr + i).value_or(0);
                if (b == 0) break;
                bytes.push_back(b);
            }
            std::vector<u16> units(bytes.size() + 1);
            const auto r = codepage::multi_byte_to_wide(codepage::ansi_code_page(), 0, bytes.data(),
                                                        bytes.size(), units.data(), units.size());
            name.assign(units.begin(), units.begin() + (r.ok() ? r.count : 0));
        }
    }
    if (name.empty()) {
        constexpr u32 ERROR_PATH_NOT_FOUND = 3;
        set_last_error(ERROR_PATH_NOT_FOUND);
        (void)m.write_ptr(out, 0);
        m.set_return(hresult_from_win32(ERROR_PATH_NOT_FOUND));
        return;
    }
    u32 access_bits = mode & 0x3;
    if (access_bits == 3 || (access_bits == STGM_WRITE && (mode & STGM_CREATE) != 0)) {
        access_bits = STGM_READWRITE;
    }
    const u32 disposition = (mode & STGM_CREATE) != 0 ? CREATE_ALWAYS : OPEN_EXISTING;
    constexpr u32 FILE_ATTRIBUTE_NORMAL = 0x80;
    const u32 hr = open_file_stream(m, com, name, mode, access_bits, FILE_ATTRIBUTE_NORMAL,
                                    disposition, out,
                                    wide ? "SHCreateStreamOnFileW" : "SHCreateStreamOnFileA");
    if (hr == S_OK_HR) set_last_error(0);
    m.set_return(hr);
}

void add_shlwapi_file_stream_methods(DllExports& exports) {
    // The IStream vtable entries, reachable only through the stream object.
    using Fn = void (*)(Marshaler&);
    static constexpr std::array<Fn, kMethodNames.size()> kFns{{
        fs_query_interface, fs_add_ref, fs_release, fs_read, fs_write, fs_seek, fs_set_size,
        fs_copy_to, fs_commit, fs_revert, fs_lock_region, fs_lock_region, fs_stat, fs_clone,
    }};
    // stdcall argument bytes on x86 (this + the method's own arguments).
    static constexpr std::array<u32, kMethodNames.size()> kBytes{{12, 4, 4, 16, 16, 20, 12, 24, 8, 4, 24, 24, 12, 8}};
    for (usize i = 0; i < kFns.size(); ++i) {
        exports.entries.push_back({std::string(kMethodNames[i]), 0, kFns[i], static_cast<u16>(kBytes[i])});
    }
}

} // namespace vitreo::winapi::shlwapi
