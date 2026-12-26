// SPDX-License-Identifier: LGPL-2.1-only

/// @file local_result_memory.cpp
/// @brief Guest memory for advapi32 results the caller frees with LocalFree.
///
/// SIDs, security descriptors and other LocalAlloc-owned results come from the
/// process local heap, or from a bump region when no local heap is attached.

#include "winapi/advapi32/security/security.hpp"
#include "winapi/advapi32/security/security_internal.hpp"
#include "winapi/common/elevation.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "capsule/vfs/vfs.hpp"
#include "ipc/ipc_gate.hpp"

#include <cstdio>
#include <cctype>
#include <cwctype>
#include <cstring>
#include <stdlib.h> // arc4random_buf
#include <unistd.h>
#include <pwd.h>
#include <cerrno>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <set>
#include <variant>
#include <CommonCrypto/CommonDigest.h>

#ifdef __APPLE__
#include <os/log.h>
#include <sys/xattr.h>
#endif

namespace vitreo::winapi::inline advapi32 {

// =============================================================================
// LocalAlloc-backed result memory
// =============================================================================


GuestAddr SecurityStubs::alloc_sid_memory(u32 size) {
    return alloc_local_memory(size);
}

GuestAddr SecurityStubs::alloc_local_memory(u32 size) {
    if (m_local_memory != nullptr) {
        return m_local_memory->global_alloc(0, size);
    }
    GuestAddr addr = SID_SCRATCH_BASE + m_sid_alloc_offset;
    m_sid_alloc_offset += (size + 3) & ~3u; // align to 4 bytes
    return addr;
}

void SecurityStubs::free_local_memory(GuestAddr address) {
    if (m_local_memory != nullptr) {
        (void)m_local_memory->global_free(address);
    }
}


} // namespace vitreo::winapi::advapi32
