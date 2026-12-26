// SPDX-License-Identifier: LGPL-2.1-only

/// @file nt_query_semaphore.cpp
/// @brief NtQuerySemaphore (SemaphoreBasicInformation: current and maximum count).

#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/ntdll_internal.hpp"
#include "winapi/system/ntdll/ntdll.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/common/write_sha1_debug.hpp"
#include "capsule/vfs/filesystem.hpp"

#include <algorithm>
#include <cwctype>
#include <cstring>
#include <pthread.h>
#include <vector>
#include <unistd.h>
#include <sys/time.h>

namespace vitreo::winapi::inline ntdll {

void ntdll::impl_NtQuerySemaphore(Marshaler& m, NtdllExtManager& mgr) {
    constexpr u32 SemaphoreBasicInformation = 0;
    const Handle h = static_cast<Handle>(m.arg(0));
    const u32 info_class = static_cast<u32>(m.arg(1));
    const GuestAddr info_ptr = m.arg_ptr(2);
    const u32 info_length = static_cast<u32>(m.arg(3));
    const GuestAddr ret_len = m.arg_ptr(4);

    if (info_class != SemaphoreBasicInformation) {
        m.set_return(nt_status::STATUS_INVALID_INFO_CLASS);
        return;
    }
    if (info_length < 8 || info_ptr == 0) {
        m.set_return(nt_status::STATUS_INFO_LENGTH_MISMATCH);
        return;
    }
    SyncManager* sync = mgr.sync_manager();
    if (!sync) {
        m.set_return(nt_status::STATUS_NOT_IMPLEMENTED);
        return;
    }
    i32 current = 0;
    i32 maximum = 0;
    if (!sync->query_semaphore(h, &current, &maximum)) {
        m.set_return(nt_status::STATUS_INVALID_HANDLE);
        return;
    }
    (void)m.write_u32(info_ptr, static_cast<u32>(current));
    (void)m.write_u32(info_ptr + 4, static_cast<u32>(maximum));
    if (ret_len) {
        (void)m.write_u32(ret_len, 8u);
    }
    VITREO_TRACE("[ntdll] NtQuerySemaphore(handle=0x%x) -> cur=%d max=%d\n",
                 h, current, maximum);
    m.set_return(nt_status::STATUS_SUCCESS);
}

} // namespace vitreo::winapi::ntdll
