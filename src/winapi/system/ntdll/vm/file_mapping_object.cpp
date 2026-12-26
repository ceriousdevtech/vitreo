// SPDX-License-Identifier: LGPL-2.1-only

/// @file file_mapping_object.cpp
/// @brief FileMappingObject backing storage and FileMappingManager construction.

#include "winapi/system/ntdll/vm/file_mapping.hpp"

#include <sys/mman.h>

namespace vitreo::winapi::inline ntdll {

FileMappingObject::~FileMappingObject() {
    if (file_mmap != nullptr && file_mmap_len != 0) {
        ::munmap(file_mmap, file_mmap_len);
        file_mmap = nullptr;
        file_mmap_len = 0;
    }
}

const Byte* FileMappingObject::section_bytes() const noexcept {
    if (file_mmap != nullptr) {
        return static_cast<const Byte*>(file_mmap);
    }
    return backing_data.empty() ? nullptr : backing_data.data();
}

Byte* FileMappingObject::section_bytes() noexcept {
    if (file_mmap != nullptr) {
        return static_cast<Byte*>(file_mmap);
    }
    return backing_data.empty() ? nullptr : backing_data.data();
}

usize FileMappingObject::section_byte_count() const noexcept {
    if (file_mmap != nullptr) {
        return file_mmap_len;
    }
    return backing_data.size();
}

// =============================================================================
// Construction
// =============================================================================

FileMappingManager::FileMappingManager(HandleTable& handles, GuestMemory& memory,
                                       u64 maximum_address)
    : m_handles(handles), m_memory(memory),
      m_maximum_address(maximum_address) {}

} // namespace vitreo::winapi::ntdll
