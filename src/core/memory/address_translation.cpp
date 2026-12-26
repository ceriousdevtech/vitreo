// SPDX-License-Identifier: LGPL-2.1-only

/// @file address_translation.cpp
/// @brief GuestMemory: guest address to host pointer translation
///
/// GuestMemory::translate resolves a guest address through the region table;
/// is_mapped and has_protection answer whether a span lies inside one region
/// and whether every page of it carries a protection flag.

#include "guest_memory.hpp"
#include "mem_watch.hpp"

#include <vitreo/common.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <cstdio>
#include <cstdlib>
#include <cerrno>

namespace vitreo {

// =============================================================================
// Address Translation
// =============================================================================

VResult<Byte*> GuestMemory::translate(GuestAddr guest_addr) {
    std::shared_lock lk(m_regions_mutex);
    MappedRegion* mapped = find_region(guest_addr);
    if (mapped == nullptr) {
        return VResult<Byte*>::err(Error::InvalidAddress);
    }
    
    const usize offset = guest_addr - mapped->base;
    return VResult<Byte*>::ok(mapped->region.ptr_at(offset));
}

VResult<const Byte*> GuestMemory::translate(GuestAddr guest_addr) const {
    std::shared_lock lk(m_regions_mutex);
    const MappedRegion* mapped = find_region(guest_addr);
    if (mapped == nullptr) {
        return VResult<const Byte*>::err(Error::InvalidAddress);
    }
    
    const usize offset = guest_addr - mapped->base;
    return VResult<const Byte*>::ok(mapped->region.ptr_at(offset));
}

bool GuestMemory::has_protection(GuestAddr guest_addr, usize size, MemoryProtection prot) const {
    std::shared_lock lk(m_regions_mutex);
    const MappedRegion* mapped = find_region(guest_addr);
    if (mapped == nullptr) {
        return false;
    }
    
    const usize offset = guest_addr - mapped->base;
    const usize accessible = mapped->requested_size;
    if (offset >= accessible || size > accessible - offset) {
        return false;
    }

    const usize end = offset + size;
    usize cursor = offset;
    while (cursor < end) {
        const ProtectionSpan span = protection_span(*mapped, cursor);
        if (!has_flag(span.protection, prot)) {
            return false;
        }
        cursor = std::min(span.end, end);
    }
    return true;
}

bool GuestMemory::copy_executable_bytes(GuestAddr addr, Byte* out, usize size) const {
    if (out == nullptr || size == 0) return false;
    std::shared_lock lock(m_regions_mutex);
    const auto* mapped = find_region(addr);
    if (mapped == nullptr) return false;
    const usize offset = addr - mapped->base;
    if (offset >= mapped->requested_size || size > mapped->requested_size - offset) {
        return false;
    }
    const usize end = offset + size;
    for (usize cursor = offset; cursor < end;) {
        const auto span = protection_span(*mapped, cursor);
        if (!has_flag(span.protection, MemoryProtection::Execute)) return false;
        cursor = span.end;
    }
    std::memcpy(out, mapped->region.ptr_at(offset), size);
    return true;
}

} // namespace vitreo
