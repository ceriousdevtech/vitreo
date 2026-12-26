// SPDX-License-Identifier: LGPL-2.1-only

/// @file perflib_consumer_exports.cpp
/// @brief advapi32 PerfLib V2 consumer API (perflib.h): query handles over
///        the counter sets providers registered.
///
/// Vitreo hosts no V2 counter-set provider, so every counter set a caller
/// names is one nobody registered. That case is measured on Windows 11
/// (perflib_v2_consumer_probe, x64 and x86 identical, winoracle and
/// winoracle-gpu identical) and is what these exports implement in full:
///
///  - PerfOpenQueryHandle(machine, &h): ERROR_SUCCESS and a handle for NULL
///    and "" machine names; a NULL out pointer is ERROR_INVALID_PARAMETER.
///  - PerfAddCounters / PerfDeleteCounters: the identifier block is validated
///    as a whole before anything is written (each Size >= 40, a multiple of 4,
///    and the sizes must fit the byte count exactly); an invalid block is
///    ERROR_INVALID_PARAMETER with every Status left alone. A valid block
///    returns ERROR_SUCCESS with each identifier's Status set to
///    ERROR_WMI_GUID_NOT_FOUND, and nothing is retained.
///  - PerfQueryCounterInfo: ERROR_SUCCESS with 0 bytes needed.
///  - PerfQueryCounterData: a query no identifier block was ever applied to
///    is ERROR_OUTOFMEMORY with 0 needed; afterwards it is a bare 48-byte
///    PERF_DATA_HEADER (no counters), ERROR_NOT_ENOUGH_MEMORY with 48 needed
///    when the buffer is smaller.
///  - PerfCloseQueryHandle: ERROR_SUCCESS; NULL is ERROR_INVALID_PARAMETER.
///
/// Windows dereferences a handle value PerfOpenQueryHandle did not return
/// (access violation), so that input has no contract to reproduce; here it is
/// ERROR_INVALID_PARAMETER.
///
/// Remote machine names are not modelled (reported once, refused).

#include "vitreo/filetime.hpp"
#include "vitreo/virtual_tsc.hpp"
#include "winapi/advapi32/security/security_exports.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <atomic>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline advapi32 {

namespace {

constexpr u32 kErrorSuccess = 0;
constexpr u32 kErrorNotEnoughMemory = 8;
constexpr u32 kErrorOutOfMemory = 14;
constexpr u32 kErrorInvalidParameter = 87;
constexpr u32 kErrorWmiGuidNotFound = 4200;

// PERF_COUNTER_IDENTIFIER: GUID, Status, Size, CounterId, InstanceId, Index,
// Reserved; an optional instance name follows inside Size.
constexpr u32 kIdentifierSize = 40;
constexpr u32 kIdentifierStatusOffset = 16;
constexpr u32 kIdentifierSizeOffset = 20;
// PERF_DATA_HEADER: dwTotalSize, dwNumCounters, PerfTimeStamp,
// PerfTime100NSec, PerfFreq, SYSTEMTIME.
constexpr u32 kDataHeaderSize = 48;

struct PerfQuery {
    /// Set once a valid identifier block was applied (added or deleted).
    bool initialized = false;
};

struct PerfQueries {
    std::mutex mutex;
    std::unordered_map<u64, PerfQuery> by_handle;
    u64 next = 0x7f100000ULL;
};

PerfQueries& queries() {
    static PerfQueries state;
    return state;
}

/// Walks an identifier block. Returns the offsets of its identifiers, or an
/// empty vector when the block is malformed.
std::vector<u32> identifier_offsets(Marshaler& m, GuestAddr block, u32 cb) {
    std::vector<u32> offsets;
    if (block == 0 || cb < kIdentifierSize) return {};
    u32 at = 0;
    while (at < cb) {
        if (cb - at < kIdentifierSize) return {};
        const auto size = m.read_u32(block + at + kIdentifierSizeOffset);
        if (size.is_err()) return {};
        const u32 value = size.value();
        if (value < kIdentifierSize || (value & 3u) != 0 || value > cb - at) return {};
        offsets.push_back(at);
        at += value;
    }
    return offsets;
}

// ULONG PerfOpenQueryHandle(LPCWSTR szMachine, HANDLE* phQuery)
void advapi32_PerfOpenQueryHandle(Marshaler& m) {
    const GuestAddr machine = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) {
        m.set_return(kErrorInvalidParameter);
        return;
    }
    if (machine != 0) {
        const auto name = m.read_wide_string(machine);
        if (name.is_err() || !name.value().empty()) {
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED advapi32!PerfOpenQueryHandle: "
                                     "remote machine performance data\n");
            }
            m.set_return(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            return;
        }
    }
    u64 handle = 0;
    {
        auto& state = queries();
        const std::lock_guard lock(state.mutex);
        handle = state.next;
        state.next += 0x10;
        state.by_handle.emplace(handle, PerfQuery{});
    }
    if (m.write_ptr(out, handle).is_err()) {
        auto& state = queries();
        const std::lock_guard lock(state.mutex);
        state.by_handle.erase(handle);
        m.set_return(kErrorInvalidParameter);
        return;
    }
    set_last_error(kErrorSuccess);
    m.set_return(kErrorSuccess);
}

// ULONG PerfCloseQueryHandle(HANDLE hQuery)
void advapi32_PerfCloseQueryHandle(Marshaler& m) {
    const u64 handle = m.arg(0);
    auto& state = queries();
    const std::lock_guard lock(state.mutex);
    m.set_return(state.by_handle.erase(handle) != 0 ? kErrorSuccess : kErrorInvalidParameter);
}

// ULONG PerfAddCounters(HANDLE, PPERF_COUNTER_IDENTIFIER, DWORD cbCounters)
// ULONG PerfDeleteCounters(HANDLE, PPERF_COUNTER_IDENTIFIER, DWORD cbCounters)
// Both name counter sets no provider registered, so both give each
// identifier ERROR_WMI_GUID_NOT_FOUND.
void advapi32_PerfApplyCounters(Marshaler& m) {
    const u64 handle = m.arg(0);
    const GuestAddr block = m.arg_ptr(1);
    const u32 cb = static_cast<u32>(m.arg(2));
    auto& state = queries();
    const std::lock_guard lock(state.mutex);
    const auto found = state.by_handle.find(handle);
    if (found == state.by_handle.end()) {
        m.set_return(kErrorInvalidParameter);
        return;
    }
    const std::vector<u32> offsets = identifier_offsets(m, block, cb);
    if (offsets.empty()) {
        m.set_return(kErrorInvalidParameter);
        return;
    }
    for (const u32 at : offsets) {
        (void)m.write_u32(block + at + kIdentifierStatusOffset, kErrorWmiGuidNotFound);
    }
    found->second.initialized = true;
    m.set_return(kErrorSuccess);
}

// ULONG PerfQueryCounterInfo(HANDLE, PPERF_COUNTER_IDENTIFIER, DWORD cbCounters,
//                            LPDWORD pcbCountersActual)
void advapi32_PerfQueryCounterInfo(Marshaler& m) {
    const u64 handle = m.arg(0);
    const GuestAddr block = m.arg_ptr(1);
    const u32 cb = static_cast<u32>(m.arg(2));
    const GuestAddr actual = m.arg_ptr(3);
    auto& state = queries();
    const std::lock_guard lock(state.mutex);
    if (actual == 0 || state.by_handle.find(handle) == state.by_handle.end()) {
        m.set_return(kErrorInvalidParameter);
        return;
    }
    // No identifier is ever retained: an empty list. Windows clears the
    // start of a supplied buffer ("Info(buffer) byte0").
    if (block != 0 && cb != 0) (void)m.write_u8(block, 0);
    (void)m.write_u32(actual, 0);
    m.set_return(kErrorSuccess);
}

// ULONG PerfQueryCounterData(HANDLE, PPERF_DATA_HEADER, DWORD cbCounterBlock,
//                            LPDWORD pcbCounterBlockActual)
void advapi32_PerfQueryCounterData(Marshaler& m) {
    const u64 handle = m.arg(0);
    const GuestAddr block = m.arg_ptr(1);
    const u32 cb = static_cast<u32>(m.arg(2));
    const GuestAddr actual = m.arg_ptr(3);
    bool initialized = false;
    {
        auto& state = queries();
        const std::lock_guard lock(state.mutex);
        const auto found = state.by_handle.find(handle);
        if (actual == 0 || found == state.by_handle.end()) {
            m.set_return(kErrorInvalidParameter);
            return;
        }
        initialized = found->second.initialized;
    }
    if (!initialized) {
        // Windows clears the first byte of a supplied buffer ("empty full").
        if (block != 0 && cb != 0) (void)m.write_u8(block, 0);
        (void)m.write_u32(actual, 0);
        m.set_return(kErrorOutOfMemory);
        return;
    }
    (void)m.write_u32(actual, kDataHeaderSize);
    if (block == 0 || cb < kDataHeaderSize) {
        m.set_return(kErrorNotEnoughMemory);
        return;
    }
    const u64 now = filetime_now_realtime();
    (void)m.write_u32(block, kDataHeaderSize);  // dwTotalSize
    (void)m.write_u32(block + 4, 0);            // dwNumCounters
    (void)m.write_u64(block + 8, virtual_qpc_ticks());
    (void)m.write_u64(block + 16, now);
    (void)m.write_u64(block + 24, kQpcHz);
    // SYSTEMTIME (UTC), eight WORDs.
    const struct timespec ts = filetime_to_timespec(now);
    struct tm utc {};
    const time_t seconds = ts.tv_sec;
    (void)gmtime_r(&seconds, &utc);
    const u16 fields[8] = {
        static_cast<u16>(utc.tm_year + 1900), static_cast<u16>(utc.tm_mon + 1),
        static_cast<u16>(utc.tm_wday),        static_cast<u16>(utc.tm_mday),
        static_cast<u16>(utc.tm_hour),        static_cast<u16>(utc.tm_min),
        static_cast<u16>(utc.tm_sec),         static_cast<u16>(ts.tv_nsec / 1'000'000),
    };
    for (u32 i = 0; i < 8; ++i) (void)m.write_u16(block + 32 + i * 2u, fields[i]);
    m.set_return(kErrorSuccess);
}

}  // namespace

void add_perflib_consumer_exports(DllExports& exports) {
    exports.entries.push_back({"PerfOpenQueryHandle", 0, advapi32_PerfOpenQueryHandle, 8});
    exports.entries.push_back({"PerfCloseQueryHandle", 0, advapi32_PerfCloseQueryHandle, 4});
    exports.entries.push_back({"PerfAddCounters", 0, advapi32_PerfApplyCounters, 12});
    exports.entries.push_back({"PerfDeleteCounters", 0, advapi32_PerfApplyCounters, 12});
    exports.entries.push_back({"PerfQueryCounterInfo", 0, advapi32_PerfQueryCounterInfo, 16});
    exports.entries.push_back({"PerfQueryCounterData", 0, advapi32_PerfQueryCounterData, 16});
}

}  // namespace vitreo::winapi::advapi32
