#pragma once
/// @file nt_read_write_virtual_memory.hpp
/// @brief ntdll!NtReadVirtualMemory and ntdll!NtWriteVirtualMemory, x86 and x64.

#include <functional>

#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"

namespace vitreo::winapi::inline ntdll {

/// What the two services need from the rest of the runtime.
struct NtVirtualMemoryCopyHost {
    /// Which process @p handle names for a read (PROCESS_VM_READ) or a write
    /// (PROCESS_VM_WRITE): the current one, another process, or a refusal.
    enum class Target { Current, Other, Invalid, WrongType, AccessDenied };
    std::function<Target(u64 handle, bool write)> target;
    /// VirtualQuery for the current process (0 on an address it rejects).
    std::function<usize(u64 address, MemoryBasicInformation& info, u64 maximum)> basic;
    /// The same call against another process: the Win32 ReadProcessMemory /
    /// WriteProcessMemory body over the same five arguments, returning the
    /// NTSTATUS for its outcome. It writes the byte count itself.
    std::function<u32(Marshaler& m, bool write)> other_process;
};

/// NTSTATUS NtReadVirtualMemory(HANDLE, PVOID BaseAddress, PVOID Buffer,
///     SIZE_T NumberOfBytesToRead, PSIZE_T NumberOfBytesRead).
void read_virtual_memory(Marshaler& m, const NtVirtualMemoryCopyHost& host);
/// NTSTATUS NtWriteVirtualMemory(HANDLE, PVOID BaseAddress, PVOID Buffer,
///     SIZE_T NumberOfBytesToWrite, PSIZE_T NumberOfBytesWritten).
void write_virtual_memory(Marshaler& m, const NtVirtualMemoryCopyHost& host);

/// Install the host the ntdll exports use (wired once by the DLL registry).
void set_virtual_memory_copy_host(NtVirtualMemoryCopyHost host);
[[nodiscard]] const NtVirtualMemoryCopyHost& virtual_memory_copy_host();

/// NtReadVirtualMemory / NtWriteVirtualMemory and their Zw twins.
[[nodiscard]] DllExports make_nt_virtual_memory_copy_exports();

}  // namespace vitreo::winapi::ntdll
