// SPDX-License-Identifier: LGPL-2.1-only
#include "platform/host_bulk_mapping.hpp"

#include <gtest/gtest.h>

#include <sys/mman.h>

namespace vitreo::platform {
namespace {

#if defined(__aarch64__)
// A bulk mapping starts its search at the top headroom: it stays out of the
// low 64 GiB xzone malloc needs for its segment metadata, and inside the
// user address space.
TEST(HostBulkMapping, HintedMappingsLandInTheTopHeadroom) {
    const auto hint = reinterpret_cast<uintptr_t>(host_bulk_mapping_hint());
    ASSERT_NE(hint, 0u);
    EXPECT_GE(hint, static_cast<uintptr_t>(MACH_VM_MAX_ADDRESS) - kHostTopHeadroom);
    EXPECT_EQ(hint & ((uintptr_t{1} << 30) - 1), 0u);
    constexpr usize kBytes = usize{256} << 20;
    void* anon = ::mmap(host_bulk_mapping_hint(), kBytes, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANON, -1, 0);
    ASSERT_NE(anon, MAP_FAILED);
    const auto at = reinterpret_cast<uintptr_t>(anon);
    EXPECT_GE(at, hint);
    EXPECT_LE(at + kBytes, static_cast<uintptr_t>(MACH_VM_MAX_ADDRESS));
    ::munmap(anon, kBytes);
}
#else
// The native x86_64 backend identity-maps the guest, whose system DLLs load
// at the top of the space: no hint there.
TEST(HostBulkMapping, NoHintWhereTheGuestOwnsTheTop) {
    EXPECT_EQ(host_bulk_mapping_hint(), nullptr);
}
#endif

}  // namespace
}  // namespace vitreo::platform
