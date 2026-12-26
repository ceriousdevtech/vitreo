// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_file_io.hpp
/// @brief The file access the Media Foundation file byte streams need
/// (MFCreateFile, MFBeginCreateFile, MFCreateTempFile), as the CreateFileW
/// family sees it: a guest path handed to CreateFileW unchanged, so capsule
/// path translation and the sharing rules are kernel32's (design: mfplat's
/// file byte stream is a CreateFileW client).
///
/// Contract sources: Learn CreateFileW, ReadFile, WriteFile,
/// SetFilePointerEx, SetEndOfFile, GetFileSizeEx, FlushFileBuffers,
/// GetFileTime, CloseHandle, GetTempPathW, GetLastError.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"

#include <string>

namespace vitreo::winapi::inline mfplat {

class MfRuntime;

class MfFileIo {
public:
    virtual ~MfFileIo() = default;
    /// CreateFileW(path, access, share, NULL, disposition, flags_attrs, NULL):
    /// S_OK with @p handle, or HRESULT_FROM_WIN32(GetLastError()).
    [[nodiscard]] virtual u32 open(Marshaler& m, const std::u16string& path, u32 access, u32 share,
                                   u32 disposition, u32 flags_attrs, u64& handle) = 0;
    /// ReadFile at @p offset into guest memory; @p got bytes read.
    [[nodiscard]] virtual u32 read_at(Marshaler& m, u64 handle, GuestAddr buf, u32 n, u64 offset, u32& got) = 0;
    /// WriteFile at @p offset from guest memory; @p put bytes written.
    [[nodiscard]] virtual u32 write_at(Marshaler& m, u64 handle, GuestAddr buf, u32 n, u64 offset, u32& put) = 0;
    /// GetFileSizeEx.
    [[nodiscard]] virtual u32 size(Marshaler& m, u64 handle, u64& out) = 0;
    /// SetFilePointerEx + SetEndOfFile.
    [[nodiscard]] virtual u32 set_size(Marshaler& m, u64 handle, u64 size) = 0;
    /// FlushFileBuffers.
    [[nodiscard]] virtual u32 flush(Marshaler& m, u64 handle) = 0;
    /// GetFileTime's lpLastWriteTime (a FILETIME as 100 ns ticks).
    [[nodiscard]] virtual u32 last_write_time(Marshaler& m, u64 handle, u64& filetime) = 0;
    /// CloseHandle (a FILE_FLAG_DELETE_ON_CLOSE file goes with it).
    virtual void close(Marshaler& m, u64 handle) = 0;
    /// GetTempPathW: the directory, with its trailing backslash.
    [[nodiscard]] virtual u32 temp_directory(Marshaler& m, std::u16string& dir) = 0;
};

/// Production MfFileIo: kernel32's own exports, called as the guest calls
/// them (MfPlatServices::function_call on their thunks), on the calling
/// guest thread.
class Kernel32MfFileIo final : public MfFileIo {
public:
    explicit Kernel32MfFileIo(MfRuntime& rt) : m_rt(rt) {}
    [[nodiscard]] u32 open(Marshaler& m, const std::u16string& path, u32 access, u32 share, u32 disposition,
                           u32 flags_attrs, u64& handle) override;
    [[nodiscard]] u32 read_at(Marshaler& m, u64 handle, GuestAddr buf, u32 n, u64 offset, u32& got) override;
    [[nodiscard]] u32 write_at(Marshaler& m, u64 handle, GuestAddr buf, u32 n, u64 offset, u32& put) override;
    [[nodiscard]] u32 size(Marshaler& m, u64 handle, u64& out) override;
    [[nodiscard]] u32 set_size(Marshaler& m, u64 handle, u64 size) override;
    [[nodiscard]] u32 flush(Marshaler& m, u64 handle) override;
    [[nodiscard]] u32 last_write_time(Marshaler& m, u64 handle, u64& filetime) override;
    void close(Marshaler& m, u64 handle) override;
    [[nodiscard]] u32 temp_directory(Marshaler& m, std::u16string& dir) override;

private:
    /// Call kernel32!@p name; false when the export is not reachable.
    [[nodiscard]] bool call(Marshaler& m, const char* name, std::initializer_list<u64> args, u64& ret);
    [[nodiscard]] u32 last_error_hr(Marshaler& m);
    [[nodiscard]] bool seek(Marshaler& m, u64 handle, u64 offset);
    MfRuntime& m_rt;
};

} // namespace vitreo::winapi::mfplat
