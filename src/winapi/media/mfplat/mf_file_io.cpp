// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_file_io.hpp"

#include "winapi/media/mfplat/mf_services.hpp"
#include "vitreo/hresult.hpp"

#include <vector>

namespace vitreo::winapi::inline mfplat {

namespace {
constexpr u32 S_OK_HR = 0;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 E_UNEXPECTED_HR = 0x8000FFFFu;
constexpr u32 FILE_BEGIN = 0;
constexpr u32 MAX_PATH_W = 260;

/// Guest scratch for one call's in/out parameters.
struct Scratch {
    MfRuntime& rt;
    GuestAddr at;
    Scratch(MfRuntime& r, u64 n) : rt(r), at(r.task_alloc(n)) {}
    ~Scratch() { rt.task_free(at); }
};
} // namespace

bool Kernel32MfFileIo::call(Marshaler& m, const char* name, std::initializer_list<u64> args, u64& ret) {
    ThunkRegistry* thunks = m_rt.table.thunk_registry();
    if (thunks == nullptr || !m_rt.services.function_call) return false;
    const auto fn = thunks->get_thunk_address("kernel32.dll", name);
    if (fn.is_err()) return false;
    const std::vector<u64> a(args);
    ret = m_rt.services.function_call(m, fn.value(), a.data(), a.size());
    return true;
}

u32 Kernel32MfFileIo::last_error_hr(Marshaler& m) {
    u64 e = 0;
    if (!call(m, "GetLastError", {}, e)) return E_UNEXPECTED_HR;
    const u32 error = static_cast<u32>(e);
    return error == 0 ? E_UNEXPECTED_HR : hresult_from_win32(error);
}

bool Kernel32MfFileIo::seek(Marshaler& m, u64 handle, u64 offset) {
    u64 ok = 0;
    // BOOL SetFilePointerEx(HANDLE, LARGE_INTEGER, PLARGE_INTEGER, DWORD):
    // the LARGE_INTEGER is one slot on x64, two (low, high) on x86.
    const bool reached = m.cpu_is_64bit()
                             ? call(m, "SetFilePointerEx", {handle, offset, 0, FILE_BEGIN}, ok)
                             : call(m, "SetFilePointerEx",
                                    {handle, offset & 0xFFFFFFFFu, offset >> 32, 0, FILE_BEGIN}, ok);
    return reached && static_cast<u32>(ok) != 0;
}

u32 Kernel32MfFileIo::open(Marshaler& m, const std::u16string& path, u32 access, u32 share, u32 disposition,
                           u32 flags_attrs, u64& handle) {
    Scratch s(m_rt, (path.size() + 1) * 2);
    if (s.at == 0) return E_OUTOFMEMORY_HR;
    for (usize i = 0; i <= path.size(); ++i) (void)m.write_u16(s.at + i * 2, i < path.size() ? path[i] : 0);
    u64 h = 0;
    if (!call(m, "CreateFileW", {s.at, access, share, 0, disposition, flags_attrs, 0}, h)) return E_UNEXPECTED_HR;
    const u64 invalid = m.cpu_is_64bit() ? ~u64{0} : 0xFFFFFFFFull;
    if (h == invalid || h == 0) return last_error_hr(m);
    handle = h;
    return S_OK_HR;
}

u32 Kernel32MfFileIo::read_at(Marshaler& m, u64 handle, GuestAddr buf, u32 n, u64 offset, u32& got) {
    got = 0;
    if (!seek(m, handle, offset)) return last_error_hr(m);
    Scratch s(m_rt, 4);
    if (s.at == 0) return E_OUTOFMEMORY_HR;
    u64 ok = 0;
    if (!call(m, "ReadFile", {handle, buf, n, s.at, 0}, ok)) return E_UNEXPECTED_HR;
    if (static_cast<u32>(ok) == 0) return last_error_hr(m);
    got = m.read_u32(s.at).value_or(0);
    return S_OK_HR;
}

u32 Kernel32MfFileIo::write_at(Marshaler& m, u64 handle, GuestAddr buf, u32 n, u64 offset, u32& put) {
    put = 0;
    if (!seek(m, handle, offset)) return last_error_hr(m);
    Scratch s(m_rt, 4);
    if (s.at == 0) return E_OUTOFMEMORY_HR;
    u64 ok = 0;
    if (!call(m, "WriteFile", {handle, buf, n, s.at, 0}, ok)) return E_UNEXPECTED_HR;
    if (static_cast<u32>(ok) == 0) return last_error_hr(m);
    put = m.read_u32(s.at).value_or(0);
    return S_OK_HR;
}

u32 Kernel32MfFileIo::size(Marshaler& m, u64 handle, u64& out) {
    Scratch s(m_rt, 8);
    if (s.at == 0) return E_OUTOFMEMORY_HR;
    u64 ok = 0;
    if (!call(m, "GetFileSizeEx", {handle, s.at}, ok)) return E_UNEXPECTED_HR;
    if (static_cast<u32>(ok) == 0) return last_error_hr(m);
    out = m.read_u64(s.at).value_or(0);
    return S_OK_HR;
}

u32 Kernel32MfFileIo::set_size(Marshaler& m, u64 handle, u64 size) {
    if (!seek(m, handle, size)) return last_error_hr(m);
    u64 ok = 0;
    if (!call(m, "SetEndOfFile", {handle}, ok)) return E_UNEXPECTED_HR;
    return static_cast<u32>(ok) != 0 ? S_OK_HR : last_error_hr(m);
}

u32 Kernel32MfFileIo::flush(Marshaler& m, u64 handle) {
    u64 ok = 0;
    if (!call(m, "FlushFileBuffers", {handle}, ok)) return E_UNEXPECTED_HR;
    return static_cast<u32>(ok) != 0 ? S_OK_HR : last_error_hr(m);
}

u32 Kernel32MfFileIo::last_write_time(Marshaler& m, u64 handle, u64& filetime) {
    Scratch s(m_rt, 8);
    if (s.at == 0) return E_OUTOFMEMORY_HR;
    u64 ok = 0;
    if (!call(m, "GetFileTime", {handle, 0, 0, s.at}, ok)) return E_UNEXPECTED_HR;
    if (static_cast<u32>(ok) == 0) return last_error_hr(m);
    filetime = m.read_u64(s.at).value_or(0);
    return S_OK_HR;
}

void Kernel32MfFileIo::close(Marshaler& m, u64 handle) {
    u64 ok = 0;
    (void)call(m, "CloseHandle", {handle}, ok);
}

u32 Kernel32MfFileIo::temp_directory(Marshaler& m, std::u16string& dir) {
    Scratch s(m_rt, (MAX_PATH_W + 1) * 2);
    if (s.at == 0) return E_OUTOFMEMORY_HR;
    u64 n = 0;
    if (!call(m, "GetTempPathW", {MAX_PATH_W + 1, s.at}, n)) return E_UNEXPECTED_HR;
    if (n == 0 || n > MAX_PATH_W) return last_error_hr(m);
    dir.clear();
    for (u64 i = 0; i < n; ++i) dir.push_back(static_cast<char16_t>(m.read_u16(s.at + i * 2).value_or(0)));
    return S_OK_HR;
}

} // namespace vitreo::winapi::mfplat
