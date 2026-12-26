// SPDX-License-Identifier: LGPL-2.1-only
/// @file nt_uuid_allocator.cpp
/// @brief System-wide UUID time allocator (see nt_uuid_allocator.hpp).

#include "winapi/system/ntdll/nt_uuid_allocator.hpp"

#include "ipc/shared_memory.hpp"
#include "winapi/system/ntdll/nt_timeout.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

namespace vitreo::winapi::inline ntdll {
namespace {

/// The allocator page shared by every process of the IPC scope. Plain words
/// written once under the init protocol, then only `next_time` changes.
struct SharedUuidState {
    std::atomic<u32> init;        ///< 0 = empty, 1 = initializing, 2 = ready
    u32 sequence;
    u8 seed[8];                   ///< 6 used
    std::atomic<u64> next_time;   ///< first timestamp not yet handed out
};
static_assert(std::atomic<u64>::is_always_lock_free,
              "the shared allocator needs an address-free 64-bit atomic");

/// Internal objects carry a "<kind>:" prefix (as dxgi-shared-resource: does);
/// guest section names are normalized Windows names and never take one.
constexpr const char* kSharedName = "nt-uuid-allocator:state";

SharedUuidState* shared_state() {
    static SharedUuidState* state = [] () -> SharedUuidState* {
        static std::shared_ptr<ipc::SharedMemory> memory;
        memory = ipc::SharedMemory::create_or_open(kSharedName, 4096, true);
        if (!memory) memory = ipc::SharedMemory::create_or_open(kSharedName, 4096, false);
        void* view = memory ? memory->map_view(0, 4096) : nullptr;
        if (view == nullptr) {
            std::fprintf(stderr,
                         "[ntdll] NtAllocateUuids: the scope-wide allocator page is "
                         "unavailable; UUID blocks are unique within this process only\n");
            static SharedUuidState local{};
            return &local;
        }
        return static_cast<SharedUuidState*>(view);
    }();
    return state;
}

void fill(SharedUuidState& s) {
    u32 sequence = 0;
    ::arc4random_buf(&sequence, sizeof(sequence));
    ::arc4random_buf(s.seed, 6);
    s.seed[0] |= 0x01;   // multicast bit: a node that is not a MAC
    s.sequence = sequence;
    s.init.store(2, std::memory_order_release);
}

void ensure_initialized(SharedUuidState& s) {
    u32 expected = 0;
    if (s.init.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        fill(s);
        return;
    }
    // A process killed between claiming and publishing would leave the page
    // at 1 for good; after a second, the waiter publishes instead.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (s.init.load(std::memory_order_acquire) != 2) {
        if (std::chrono::steady_clock::now() > deadline) {
            u32 stuck = 1;
            if (s.init.compare_exchange_strong(stuck, 1, std::memory_order_acq_rel)) fill(s);
            return;
        }
        std::this_thread::yield();
    }
}

}  // namespace

UuidAllocation allocate_uuids() {
    SharedUuidState& s = *shared_state();
    ensure_initialized(s);

    const i64 now = nt_timeout::system_time_100ns();
    const u64 lagged = now > static_cast<i64>(kUuidAllocationLag)
                           ? static_cast<u64>(now) - kUuidAllocationLag
                           : 0;
    u64 start = s.next_time.load(std::memory_order_relaxed);
    for (;;) {
        const u64 candidate = start > lagged ? start : lagged;
        if (s.next_time.compare_exchange_weak(start, candidate + kUuidAllocationRange,
                                              std::memory_order_acq_rel)) {
            start = candidate;
            break;
        }
    }

    UuidAllocation out;
    out.time = start;
    out.range = kUuidAllocationRange;
    out.sequence = s.sequence;
    for (usize i = 0; i < out.seed.size(); ++i) out.seed[i] = s.seed[i];
    return out;
}

}  // namespace vitreo::winapi::ntdll
