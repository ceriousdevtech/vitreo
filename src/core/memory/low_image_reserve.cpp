// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#include "core/memory/low_image_reserve.hpp"

#include <atomic>

#include <mach/mach.h>
#include <mach/mach_vm.h>

namespace vitreo::memory {

#if defined(__aarch64__)

namespace {

constexpr usize kHostPage = 0x4000;
/// Where src/CMakeLists.txt has the linker put the segment.
constexpr GuestAddr kSegmentAddress = 0x1'0800'0000ull;
constexpr usize kSegmentSize = kLowImageCeiling - kSegmentAddress;

/// Never read or written; only its address counts.
[[gnu::used]] __attribute__((section("__GUEST_IMAGE,__reserve,zerofill"),
                             aligned(kHostPage))) u8 g_reserve[kSegmentSize];

/// Where the segment is, 0 at both before the first question; g_low == g_high
/// when it could not be closed.
std::atomic<GuestAddr> g_low{0};
std::atomic<GuestAddr> g_high{0};

bool close(GuestAddr low, GuestAddr high) noexcept {
    mach_vm_address_t at = low;
    return mach_vm_map(mach_task_self(), &at, high - low, 0,
                       VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, MEMORY_OBJECT_NULL, 0, FALSE,
                       VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_NONE) == KERN_SUCCESS;
}

/// The linker makes the segment readable and writable; closed, an access to
/// what no image covers faults.
void look() noexcept {
    if (g_high.load(std::memory_order_acquire) != 0) return;
    const auto at = reinterpret_cast<GuestAddr>(&g_reserve[0]);
    const bool closed = close(at, at + kSegmentSize);
    g_low.store(at, std::memory_order_relaxed);
    g_high.store(closed ? at + kSegmentSize : at, std::memory_order_release);
}

}  // namespace

bool low_image_reserved(GuestAddr low, GuestAddr high) noexcept {
    look();
    return low < high && ((low | high) & (kHostPage - 1)) == 0 &&
           low >= g_low.load(std::memory_order_relaxed) &&
           high <= g_high.load(std::memory_order_relaxed);
}

void low_image_restore(GuestAddr low, GuestAddr high) noexcept {
    if (low < high && !close(low, high)) {
        // What is there now is unknown, so nothing of the reserve is left.
        g_high.store(g_low.load(std::memory_order_relaxed), std::memory_order_release);
    }
}

#else  // the identity mapping of x86_64 needs no view

bool low_image_reserved(GuestAddr, GuestAddr) noexcept { return false; }
void low_image_restore(GuestAddr, GuestAddr) noexcept {}

#endif

}  // namespace vitreo::memory
