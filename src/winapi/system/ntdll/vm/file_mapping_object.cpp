// SPDX-License-Identifier: LGPL-2.1-only

/// @file file_mapping_object.cpp
/// @brief FileMappingObject backing storage and FileMappingManager construction.

#include "winapi/system/ntdll/vm/file_mapping.hpp"

#include "winapi/advapi32/security/object_security.hpp"

#include <fcntl.h>
#include <limits.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <string>

namespace vitreo::winapi::inline ntdll {

ImageFileBytes::~ImageFileBytes() {
    if (m_mapped != nullptr) ::munmap(const_cast<u8*>(m_mapped), m_size);
}

bool ImageFileBytes::map_clone(int fd, usize size) {
    // Below this a read is quicker, and the copy hardly counts.
    constexpr usize kSmallest = usize{1} << 20;
    if (size < kSmallest) return false;
    static std::atomic<u32> made{0};
    char directory[PATH_MAX] = "/tmp/";
    (void)::confstr(_CS_DARWIN_USER_TEMP_DIR, directory, sizeof(directory));
    const std::string path = std::string(directory) + "/vitreo-section-" +
                             std::to_string(::getpid()) + "-" +
                             std::to_string(made.fetch_add(1, std::memory_order_relaxed)) +
                             "-" + std::to_string(::arc4random());
    if (::fclonefileat(fd, AT_FDCWD, path.c_str(), CLONE_NOOWNERCOPY) != 0) return false;
    const int clone = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    (void)::unlink(path.c_str());
    if (clone < 0) return false;
    void* mapped = MAP_FAILED;
    struct stat st {};
    if (::fstat(clone, &st) == 0 && st.st_size >= 0 && static_cast<u64>(st.st_size) >= size) {
        mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, clone, 0);
    }
    ::close(clone);
    if (mapped == MAP_FAILED) return false;
    m_mapped = static_cast<const u8*>(mapped);
    m_size = size;
    return true;
}

std::span<u8> ImageFileBytes::allocate(usize size) {
    m_copy.assign(size, 0);
    return m_copy;
}

FileMappingObject::~FileMappingObject() {
    object_security::forget(this);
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
