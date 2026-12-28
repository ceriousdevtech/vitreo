// SPDX-License-Identifier: LGPL-2.1-only
/// @file bad_pointer.cpp
/// @brief IsBadReadPtr, IsBadHugeReadPtr, IsBadWritePtr, IsBadHugeWritePtr,
///        IsBadCodePtr, IsBadStringPtrA and IsBadStringPtrW.
///
/// Learn: zero when the caller has the access to every byte of the range, for
/// the string forms up to the terminator or ucchMax characters; a length of
/// zero is always zero. Windows really touches the pages, so (is_bad_ptr_probe,
/// x64 = x86) a PAGE_GUARD page is bad once and has lost its guard after that,
/// a range that wraps around the address space is bad, and the last error is
/// left alone.

#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"

#include <algorithm>

namespace vitreo::winapi::inline kernel32 {

u64 Kernel32ExtManager::accessible_bytes(Marshaler& m, u64 address, u64 size, bool write) {
    if (size != 0 && m_memory.is_range_writable(address, size, m.cpu_is_64bit())) return size;
    VirtualQueryManager pages(m_memory, m_virtual_memory_manager, m_file_mapping_manager);
    pages.set_module_manager(m_module_manager);
    u64 done = 0;
    while (done < size) {
        const u64 at = address + done;
        MemoryBasicInformation info{};
        if (pages.virtual_query(at, info) == 0 || info.state != 0x1000u /* MEM_COMMIT */) break;
        const u32 access = info.protect & 0xFFu;
        if ((info.protect & PAGE_GUARD) != 0) {
            // The thread's own stack grows instead: no fault, and the guard
            // stays for the access that follows.
            u64 low = 0, high = 0;
            if (!current_thread_stack_bounds(m, low, high) || at < low || at >= high) {
                if (m_virtual_memory_manager != nullptr) {
                    (void)m_virtual_memory_manager->trip_guard_page(at);
                }
                break;
            }
        }
        const bool writable = access == PAGE_READWRITE || access == PAGE_WRITECOPY ||
                              access == PAGE_EXECUTE_READWRITE || access == PAGE_EXECUTE_WRITECOPY;
        if (access == 0 || access == PAGE_NOACCESS || (write && !writable)) break;
        const u64 end = info.base_address + info.region_size;
        if (end <= at) break;
        done += std::min(end - at, size - done);
    }
    return done;
}

bool Kernel32ExtManager::bad_range(Marshaler& m, u64 address, u64 size, bool write) {
    if (size == 0) return false;
    const u64 top = m.cpu_is_64bit() ? ~u64{0} : u64{0xFFFFFFFF};
    if (size - 1 > top - address) return true;
    return accessible_bytes(m, address, size, write) != size;
}

bool Kernel32ExtManager::bad_string(Marshaler& m, u64 address, u64 limit, u32 unit) {
    constexpr u64 kPage = 0x1000;
    u64 checked = address;   // everything from `address` up to here is readable
    for (u64 i = 0; i < limit; ++i) {
        const u64 at = address + i * unit;
        if (at + unit > checked || at < address) {
            if (bad_range(m, at, unit, false)) return true;
            checked = (at + unit - 1) / kPage * kPage + kPage;
        }
        const u32 character = unit == 1 ? m_memory.read_u8(at).value_or(0) : m_memory.read_u16(at).value_or(0);
        if (character == 0) return false;
    }
    return false;
}

// BOOL IsBadReadPtr(const VOID* lp, UINT_PTR ucb)
void Kernel32ExtManager::impl_IsBadReadPtr(Marshaler& m) {
    m.set_return(bad_range(m, m.arg_ptr(0), m.arg(1), false) ? 1 : 0);
}

// BOOL IsBadWritePtr(LPVOID lp, UINT_PTR ucb)
void Kernel32ExtManager::impl_IsBadWritePtr(Marshaler& m) {
    m.set_return(bad_range(m, m.arg_ptr(0), m.arg(1), true) ? 1 : 0);
}

// BOOL IsBadCodePtr(FARPROC lpfn): one byte, for reading.
void Kernel32ExtManager::impl_IsBadCodePtr(Marshaler& m) {
    m.set_return(bad_range(m, m.arg_ptr(0), 1, false) ? 1 : 0);
}

// BOOL IsBadStringPtrA(LPCSTR lpsz, UINT_PTR ucchMax)
void Kernel32ExtManager::impl_IsBadStringPtrA(Marshaler& m) {
    m.set_return(bad_string(m, m.arg_ptr(0), m.arg(1), 1) ? 1 : 0);
}

// BOOL IsBadStringPtrW(LPCWSTR lpsz, UINT_PTR ucchMax)
void Kernel32ExtManager::impl_IsBadStringPtrW(Marshaler& m) {
    m.set_return(bad_string(m, m.arg_ptr(0), m.arg(1), 2) ? 1 : 0);
}

}  // namespace vitreo::winapi::kernel32
