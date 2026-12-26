#pragma once

/// @file file_exports.hpp
/// @brief kernel32 CreateFile / ReadFile / WriteFile entry points and the
/// file export table (WIN32-010)

#include <vitreo/common.hpp>
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Thunk Implementations
// =============================================================================

/// CreateFileW thunk implementation
///
/// HANDLE WINAPI CreateFileW(
///     LPCWSTR lpFileName,
///     DWORD dwDesiredAccess,
///     DWORD dwShareMode,
///     LPSECURITY_ATTRIBUTES lpSecurityAttributes,  // ignored
///     DWORD dwCreationDisposition,
///     DWORD dwFlagsAndAttributes,
///     HANDLE hTemplateFile  // ignored
/// );
void impl_CreateFileW(Marshaler& m, FileManager& fm);

/// CreateFileA thunk implementation
///
/// HANDLE WINAPI CreateFileA(
///     LPCSTR lpFileName,
///     DWORD dwDesiredAccess,
///     DWORD dwShareMode,
///     LPSECURITY_ATTRIBUTES lpSecurityAttributes,  // ignored
///     DWORD dwCreationDisposition,
///     DWORD dwFlagsAndAttributes,
///     HANDLE hTemplateFile  // ignored
/// );
void impl_CreateFileA(Marshaler& m, FileManager& fm);

/// ReOpenFile thunk -- HANDLE ReOpenFile(HANDLE, DWORD, DWORD, DWORD).
void impl_ReOpenFile(Marshaler& m, FileManager& fm);

/// WriteFile thunk implementation
///
/// BOOL WINAPI WriteFile(
///     HANDLE hFile,           // RCX
///     LPCVOID lpBuffer,       // RDX
///     DWORD nNumberOfBytesToWrite, // R8
///     LPDWORD lpNumberOfBytesWritten, // R9
///     LPOVERLAPPED lpOverlapped
/// );
void impl_WriteFile(Marshaler& m, FileManager& fm);

/// ReadFile thunk implementation
///
/// BOOL WINAPI ReadFile(
///     HANDLE hFile,           // RCX
///     LPVOID lpBuffer,        // RDX
///     DWORD nNumberOfBytesToRead, // R8
///     LPDWORD lpNumberOfBytesRead, // R9
///     LPOVERLAPPED lpOverlapped
/// );
void impl_ReadFile(Marshaler& m, FileManager& fm);

/// ReadFileEx thunk -- overlapped read + FileIOCompletionRoutine APC.
void impl_ReadFileEx(Marshaler& m, FileManager& fm);

/// WriteFileEx thunk -- overlapped write + FileIOCompletionRoutine APC.
void impl_WriteFileEx(Marshaler& m, FileManager& fm);

/// Create DllExports entries for all file I/O functions
/// @param fm Reference to the FileManager (captured by thunk lambdas)
/// @return DllExports containing file API entries
DllExports make_file_exports(FileManager& fm);

} // namespace vitreo::winapi::kernel32
