/// @file nt_read_write_virtual_memory.cpp
/// @brief ntdll!NtReadVirtualMemory and ntdll!NtWriteVirtualMemory.
///
/// ReadProcessMemory and WriteProcessMemory (Learn) are these two services
/// plus the status-to-last-error mapping; the services are not documented
/// themselves. Every rule here is measured by
/// tools/oracle_probe/nt_read_write_virtual_memory_probe (Windows 11
/// 10.0.26200, x64 and WoW64 recordings):
///  * x64 probes the byte-count pointer for writing first: an unwritable one
///    is STATUS_ACCESS_VIOLATION and nothing else happens. WoW64 writes the
///    count after the copy instead, so the copy has happened by the time an
///    unwritable pointer fails; a pointer into the null page is ignored.
///  * x64: a source or destination range that reaches past the user address
///    limit is STATUS_ACCESS_VIOLATION with the count untouched. WoW64 has
///    no such check (the range is simply unreadable).
///  * a zero size succeeds with a count of 0 before the handle is looked at.
///  * a bad handle is STATUS_INVALID_HANDLE, a handle to another object type
///    STATUS_OBJECT_TYPE_MISMATCH, one without PROCESS_VM_READ (read) or
///    PROCESS_VM_WRITE (write) STATUS_ACCESS_DENIED, each with a count of 0.
///  * the copy runs in 0xE000-byte pieces. A piece whose source is not
///    wholly readable copies nothing and ends the call with
///    STATUS_PARTIAL_COPY and the count of the pieces before it -- unless
///    the unreadable address is free address space (not reserved or
///    committed), in which case the bytes before it are copied and counted.
///    A destination that stops being writable ends the call the same way
///    with the bytes before it copied and counted.
///  * PAGE_EXECUTE memory is readable; PAGE_NOACCESS and PAGE_GUARD are not.
///  * neither service touches the thread's last error.
/// Not reproduced: a write that stops at a guard page clears the page's
/// guard bit on Windows; and Windows may leave the last 16 bytes before a
/// destination fault unwritten while still counting them.

#include "winapi/system/ntdll/nt_read_write_virtual_memory.hpp"

#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/ntdll_system_services.hpp"

namespace vitreo::winapi::inline ntdll {

namespace {

constexpr u32 kStatusSuccess = 0x00000000;
constexpr u32 kStatusPartialCopy = 0x8000000D;
constexpr u32 kStatusAccessViolation = 0xC0000005;
constexpr u32 kStatusInvalidHandle = 0xC0000008;
constexpr u32 kStatusAccessDenied = 0xC0000022;
constexpr u32 kStatusObjectTypeMismatch = 0xC0000024;

/// One piece of the kernel's copy (probe: a 14-page source followed by an
/// unreadable page is counted in multiples of 0xE000).
constexpr u64 kCopyPiece = 0xE000;
/// MmHighestUserAddress + 1 on x64 (probe: 0x7FFFFFFEFFF8 + 0x10010 fails).
constexpr u64 kUserLimit64 = 0x00007FFFFFFF0000ull;
constexpr u64 kNullPageEnd = 0x10000;

NtVirtualMemoryCopyHost& host_slot() {
    static NtVirtualMemoryCopyHost host;
    return host;
}

bool write_size_t(Marshaler& m, GuestAddr address, u64 value) {
    return m.cpu_is_64bit()
               ? m.write_u64(address, value).is_ok()
               : m.write_u32(address, static_cast<u32>(value)).is_ok();
}

/// Whether @p address can take a pointer-sized write, without changing it.
bool size_t_writable(Marshaler& m, GuestAddr address) {
    if (m.cpu_is_64bit()) {
        const auto value = m.read_u64(address);
        return value.is_ok() && m.write_u64(address, value.value()).is_ok();
    }
    const auto value = m.read_u32(address);
    return value.is_ok() && m.write_u32(address, value.value()).is_ok();
}

bool past_user_limit(u64 address, u64 size) {
    return address >= kUserLimit64 || size > kUserLimit64 - address;
}

void copy_virtual_memory(Marshaler& m, const NtVirtualMemoryCopyHost& host,
                         bool write) {
    const bool is64 = m.cpu_is_64bit();
    const u64 handle = m.arg(0);
    // The process address is the source of a read and the destination of a
    // write; Buffer is always in the caller.
    const GuestAddr base = m.arg_ptr(1);
    const GuestAddr buffer = m.arg_ptr(2);
    const u64 size = is64 ? m.arg(3) : (m.arg(3) & 0xFFFFFFFFull);
    const GuestAddr count_ptr = m.arg_ptr(4);
    const GuestAddr source = write ? buffer : base;
    const GuestAddr destination = write ? base : buffer;

    if (is64) {
        if (count_ptr != 0 && !size_t_writable(m, count_ptr)) {
            m.set_return(kStatusAccessViolation);
            return;
        }
        if (past_user_limit(source, size) || past_user_limit(destination, size)) {
            m.set_return(kStatusAccessViolation);
            return;
        }
    }
    // WoW64 reports the count after the fact; a failed write of it is the
    // call's status unless the pointer is in the null page.
    const auto finish = [&](u32 status, u64 count) {
        if (count_ptr != 0 && !write_size_t(m, count_ptr, count) && !is64 &&
            count_ptr >= kNullPageEnd) {
            status = kStatusAccessViolation;
        }
        m.set_return(status);
    };

    if (size == 0) {
        finish(kStatusSuccess, 0);
        return;
    }
    using Target = NtVirtualMemoryCopyHost::Target;
    const Target target = host.target ? host.target(handle, write) : Target::Invalid;
    switch (target) {
    case Target::Invalid: finish(kStatusInvalidHandle, 0); return;
    case Target::WrongType: finish(kStatusObjectTypeMismatch, 0); return;
    case Target::AccessDenied: finish(kStatusAccessDenied, 0); return;
    case Target::Other:
        m.set_return(host.other_process ? host.other_process(m, write)
                                        : kStatusAccessDenied);
        return;
    case Target::Current: break;
    }

    std::vector<u8> piece;
    u64 done = 0;
    u32 status = kStatusSuccess;
    while (done < size && status == kStatusSuccess) {
        const u64 want = std::min(size - done, kCopyPiece);
        piece.resize(static_cast<usize>(want));
        u64 readable = 0;
        while (readable < want) {
            // A data read, or the instruction-fetch form for an
            // execute-only page: the kernel's copy reads PAGE_EXECUTE.
            auto byte = m.read_u8(source + done + readable);
            if (byte.is_err()) {
                byte = m.memory().fetch_u8(source + done + readable);
            }
            if (byte.is_err()) break;
            piece[static_cast<usize>(readable)] = byte.value();
            ++readable;
        }
        u64 usable = want;
        if (readable < want) {
            status = kStatusPartialCopy;
            // Free address space behind the readable bytes: they are copied.
            // Reserved or protected memory: the whole piece is not.
            MemoryBasicInformation info{};
            const bool free_space =
                host.basic &&
                host.basic(source + done + readable, info,
                           is64 ? std::numeric_limits<u64>::max() : 0xFFFFFFFFull) != 0 &&
                info.state == MEM_FREE;
            usable = free_space ? readable : 0;
        }
        u64 written = 0;
        while (written < usable) {
            if (m.write_u8(destination + done + written,
                           piece[static_cast<usize>(written)]).is_err()) {
                status = kStatusPartialCopy;
                break;
            }
            ++written;
        }
        done += written;
    }
    finish(status, done);
}

}  // namespace

void set_virtual_memory_copy_host(NtVirtualMemoryCopyHost host) {
    host_slot() = std::move(host);
}

const NtVirtualMemoryCopyHost& virtual_memory_copy_host() {
    return host_slot();
}

void read_virtual_memory(Marshaler& m, const NtVirtualMemoryCopyHost& host) {
    copy_virtual_memory(m, host, /*write=*/false);
}

void write_virtual_memory(Marshaler& m, const NtVirtualMemoryCopyHost& host) {
    copy_virtual_memory(m, host, /*write=*/true);
}

namespace {

void ntdll_NtReadVirtualMemory(Marshaler& m) { read_virtual_memory(m, virtual_memory_copy_host()); }

void ntdll_NtWriteVirtualMemory(Marshaler& m) { write_virtual_memory(m, virtual_memory_copy_host()); }

constexpr ExportRow<void> kVirtualMemoryCopyExports[] = {
    row<void, ntdll_NtReadVirtualMemory>("NtReadVirtualMemory", 0, 20),
    row<void, ntdll_NtWriteVirtualMemory>("NtWriteVirtualMemory", 0, 20),
};

}  // namespace

DllExports make_nt_virtual_memory_copy_exports() {
    DllExports exports;
    append_rows(exports, kVirtualMemoryCopyExports);
    add_ntdll_service_twins(exports);
    return exports;
}

}  // namespace vitreo::winapi::ntdll
