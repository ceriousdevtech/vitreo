// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Reading code bytes another thread may free: core/memory/guarded_copy.hpp and
// the readers built on it.

#include "jit_linear_fixture.hpp"

#include "core/cpu/decode/guest_mapped_reader.hpp"
#include "core/memory/guarded_copy.hpp"

#include <vitreo/hash.hpp>

#include <array>
#include <atomic>
#include <cstring>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;

namespace {

TEST(GuardedCopyTest, CopiesEverySizeExactly) {
    std::array<u8, 96> from{};
    for (usize i = 0; i < from.size(); ++i) from[i] = static_cast<u8>(i + 1);
    for (usize size = 0; size <= 67; ++size) {
        for (usize skew = 0; skew < 9; ++skew) {
            std::array<u8, 96> to{};
            ASSERT_TRUE(guarded_copy(to.data() + 1, from.data() + skew, size));
            EXPECT_EQ(std::memcmp(to.data() + 1, from.data() + skew, size), 0)
                << size << " from " << skew;
            EXPECT_EQ(to[0], 0u);
            EXPECT_EQ(to[size + 1], 0u) << size;
        }
    }
}

TEST(GuardedCopyTest, ReportsAPageThatIsGone) {
    ASSERT_TRUE(install_linear_fault_handler());
    const auto page = static_cast<usize>(::getpagesize());
    auto* const pages = static_cast<u8*>(::mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE,
                                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    ASSERT_NE(pages, MAP_FAILED);
    std::memset(pages, 0x5A, 2 * page);
    ASSERT_EQ(::mprotect(pages + page, page, PROT_NONE), 0);
    std::array<u8, 64> to{};
    for (usize size = 1; size <= 40; ++size) {
        EXPECT_TRUE(guarded_copy(to.data(), pages + page - size, size)) << size;
        EXPECT_FALSE(guarded_copy(to.data(), pages + page - size + 1, size)) << size;
        EXPECT_FALSE(guarded_copy(to.data(), pages + page, size)) << size;
    }
    u64 hash = 7;
    EXPECT_FALSE(guarded_fnv1a64(pages + page - 600, 601, hash));
    EXPECT_EQ(hash, 7u);
    EXPECT_TRUE(guarded_fnv1a64(pages + page - 600, 600, hash));
    EXPECT_EQ(hash, fnv1a64_bytes(pages + page - 600, 600));
    // The page is not there at all, rather than protected.
    ASSERT_EQ(::munmap(pages + page, page), 0);
    EXPECT_FALSE(guarded_copy(to.data(), pages + page - 3, 8));
    ::munmap(pages, page);
}

// FreeLibrary on one thread while another translates that image ahead of need.
TEST(GuardedCopyTest, AReaderOutlivesTheMappingItReads) {
    ASSERT_TRUE(install_linear_fault_handler());
    constexpr usize kSize = usize{8} << 30;
    constexpr GuestAddr kCode = 0x140000000ull;
    GuestMemory memory;
    ASSERT_TRUE(memory.enable_linear_reservation(kSize));
    LinearReservationRegistration registration;
    ASSERT_TRUE(registration.acquire(memory.linear_base(), kSize));
    const std::vector<u8> code(0x4000, 0x90);
    std::atomic<bool> stop{false};
    std::atomic<u64> read{0}, gone{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 3; ++t) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                GuestMappedByteReader reader(memory, kCode);
                u8 byte = 0;
                if (!reader.read_u8(byte)) {
                    gone.fetch_add(1, std::memory_order_relaxed);
                } else if (byte == 0x90 || byte == 0) {  // mapped, not yet written
                    read.fetch_add(1, std::memory_order_relaxed);
                } else {
                    ADD_FAILURE() << "read " << int(byte);
                    return;
                }
            }
        });
    }
    for (int i = 0; i < 20'000; ++i) {
        ASSERT_TRUE(memory.map_region(kCode, code.size(), MemoryProtection::ReadWriteExecute));
        ASSERT_TRUE(memory.write_bytes(kCode, code.data(), code.size()));
        ASSERT_TRUE(memory.unmap_region(kCode, code.size()));
    }
    stop.store(true);
    for (auto& reader : readers) reader.join();
    EXPECT_GT(read.load(), 0u);
    EXPECT_GT(gone.load(), 0u);
}

}  // namespace
