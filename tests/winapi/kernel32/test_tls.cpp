/// @file test_tls.cpp
/// @brief Tests for TlsManager (WIN32-039)

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/system/ntdll/thread/tls.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/core/marshaler.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>

#include <array>
#include <atomic>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

// =============================================================================
// Test Fixture
// =============================================================================

class TlsManagerTest : public ::testing::Test {
protected:
    TlsManager mgr;
};

// =============================================================================
// TlsAlloc Tests
// =============================================================================

// Windows starts a process with slots 0 and 16 already allocated
// (PEB.TlsBitmapBits[0] = 0x10001), so TlsAlloc hands out 1, 2, ... and skips
// 16. Every expectation below comes from tests/winapi/kernel32/oracle/
// tls_reserved_slots_probe.c run on Windows 10.0.26200 (x86 and x64 agree).
namespace {

struct TlsOracle {
    u32 bitmap0 = 0, bitmap1 = 0;
    u32 count = 0, first = 0, last = 0;
    std::vector<u32> never;                       // indices TlsAlloc never returned
    std::vector<std::array<u32, 2>> refree;      // {freed, next TlsAlloc}
    std::vector<std::array<u32, 5>> free_reserved;  // {slot, ok, error, bitmap0, next}
};

TlsOracle load_tls_oracle(int bits) {
    TlsOracle o;
    const std::string path = std::string(VITREO_ORACLE_PROBE_DIR) +
                             "/tls_reserved_slots_probe" + std::to_string(bits) + ".expected";
    std::ifstream in(path);
    EXPECT_TRUE(in.good()) << path;
    std::string line;
    const auto hex = [](const std::string& t) { return static_cast<u32>(std::stoul(t, nullptr, 16)); };
    while (std::getline(in, line)) {
        std::vector<std::string> f;
        std::stringstream row(line);
        for (std::string t; std::getline(row, t, '\t');) f.push_back(t);
        if (f.empty()) continue;
        if (f[0] == "b") EXPECT_EQ(hex(f[1]), bits == 64 ? 8u : 4u) << path;
        else if (f[0] == "bitmap") (hex(f[1]) == 0 ? o.bitmap0 : o.bitmap1) = hex(f[2]);
        else if (f[0] == "alloc") {
            o.count = hex(f[1]); o.first = hex(f[2]); o.last = hex(f[3]);
            std::stringstream list(f[4]);
            for (std::string t; std::getline(list, t, ',');) if (t != "-") o.never.push_back(hex(t));
        } else if (f[0] == "refree") o.refree.push_back({hex(f[1]), hex(f[2])});
        else if (f[0] == "freereserved")
            o.free_reserved.push_back({hex(f[1]), hex(f[2]), hex(f[3]), hex(f[4]), hex(f[5])});
    }
    return o;
}

}  // namespace

TEST(TlsWindowsOracleTest, StartupReservedSlotsMatchWindowsBothAbis) {
    for (int bits : {32, 64}) {
        SCOPED_TRACE(bits);
        const TlsOracle o = load_tls_oracle(bits);
        u32 bitmap0 = 0;
        for (u32 slot : kTlsSlotsAllocatedAtStartup) bitmap0 |= 1u << slot;
        EXPECT_EQ(bitmap0, o.bitmap0);
        EXPECT_EQ(o.bitmap1, 0u);
    }
}

TEST(TlsWindowsOracleTest, AllocSequenceAndExhaustionMatchWindowsBothAbis) {
    for (int bits : {32, 64}) {
        SCOPED_TRACE(bits);
        const TlsOracle o = load_tls_oracle(bits);
        TlsManager mgr;
        std::vector<bool> seen(TLS_TOTAL_SLOTS, false);
        u32 count = 0, first = TLS_OUT_OF_INDEXES, last = 0, idx;
        while ((idx = mgr.tls_alloc()) != TLS_OUT_OF_INDEXES) {
            if (first == TLS_OUT_OF_INDEXES) first = idx;
            last = idx; ++count; seen[idx] = true;
        }
        EXPECT_EQ(count, o.count);
        EXPECT_EQ(first, o.first);
        EXPECT_EQ(last, o.last);
        std::vector<u32> never;
        for (u32 i = 0; i < TLS_TOTAL_SLOTS; ++i) if (!seen[i]) never.push_back(i);
        EXPECT_EQ(never, o.never);

        // Freeing then reallocating returns the lowest free slot.
        for (const auto& [freed, next] : o.refree) {
            EXPECT_TRUE(mgr.tls_free(freed));
            EXPECT_EQ(mgr.tls_alloc(), next);
        }
        // The startup slots are ordinary set bits: TlsFree succeeds and the
        // next TlsAlloc hands the slot out.
        for (const auto& row : o.free_reserved) {
            SCOPED_TRACE(row[0]);
            EXPECT_EQ(mgr.tls_free(row[0]), row[1] != 0);
            EXPECT_EQ(mgr.tls_alloc(), row[4]);
        }
    }
}

TEST(TlsWindowsOracleTest, PebBitmapPublishesStartupSlots) {
    // register_teb publishes the startup slots into PEB.TlsBitmapBits.
    for (bool is64 : {false, true}) {
        SCOPED_TRACE(is64);
        const TlsOracle o = load_tls_oracle(is64 ? 64 : 32);
        constexpr GuestAddr kTeb = 0x20000, kPeb = 0x30000;
        GuestMemory memory;
        ASSERT_TRUE(memory.map_region(kTeb, 0x2000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kPeb, 0x1000, MemoryProtection::ReadWrite).is_ok());
        for (GuestAddr a = kPeb; a < kPeb + 0x1000; a += 4) ASSERT_TRUE(memory.write_u32(a, 0).is_ok());
        if (is64) ASSERT_TRUE(memory.write_u64(kTeb + 0x60, kPeb).is_ok());
        else ASSERT_TRUE(memory.write_u32(kTeb + 0x30, kPeb).is_ok());
        TlsManager mgr;
        mgr.register_teb(memory, kTeb, is64);
        const GuestAddr bits = kPeb + (is64 ? 0x80u : 0x44u);
        EXPECT_EQ(memory.read_u32(bits).value_or(0), o.bitmap0);
        EXPECT_EQ(memory.read_u32(bits + 4).value_or(0), o.bitmap1);
        mgr.unregister_teb(kTeb);
    }
}

// =============================================================================
// TlsSetValue / TlsGetValue Round-Trip
// =============================================================================

TEST_F(TlsManagerTest, SetValueGetValueRoundTrip) {
    u32 idx = mgr.tls_alloc();
    ASSERT_NE(idx, TLS_OUT_OF_INDEXES);

    EXPECT_TRUE(mgr.tls_set_value(idx, 0xDEADBEEF'CAFEBABE));
    EXPECT_EQ(mgr.tls_get_value(idx), 0xDEADBEEF'CAFEBABE);
}

TEST_F(TlsManagerTest, GetValueOnUnsetSlotReturnsZero) {
    u32 idx = mgr.tls_alloc();
    ASSERT_NE(idx, TLS_OUT_OF_INDEXES);

    EXPECT_EQ(mgr.tls_get_value(idx), 0u);
}

// =============================================================================
// TlsFree Tests
// =============================================================================

TEST_F(TlsManagerTest, TlsFreeMarksSlotForReuse) {
    u32 idx = mgr.tls_alloc();
    ASSERT_NE(idx, TLS_OUT_OF_INDEXES);
    EXPECT_TRUE(mgr.tls_free(idx));
}

TEST_F(TlsManagerTest, TlsAllocAfterFreeReusesFreedSlot) {
    u32 idx0 = mgr.tls_alloc();
    u32 idx1 = mgr.tls_alloc();
    ASSERT_NE(idx0, TLS_OUT_OF_INDEXES);
    ASSERT_NE(idx1, TLS_OUT_OF_INDEXES);

    // Free slot 0, next alloc should reuse it
    EXPECT_TRUE(mgr.tls_free(idx0));
    u32 idx_reused = mgr.tls_alloc();
    EXPECT_EQ(idx_reused, idx0);
}

TEST(TlsTebReuseTest, ReallocatedIndexIsNullInEveryRegisteredThread) {
    // Microsoft Learn (TlsAlloc): when an index is allocated, its storage
    // slots are initialized to NULL in every thread of the process.
    constexpr GuestAddr kTeb1 = 0x20000;
    constexpr GuestAddr kTeb2 = 0x22000;
    constexpr GuestAddr kStack = 0x30000;

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(
        kTeb1, 0x4000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(
        kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());

    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.seg.fs_desc.base = kTeb1;
    cpu.set_sp(kStack);
    ASSERT_TRUE(memory.write_u32(kStack, 0xDEADBEEF).is_ok());

    Marshaler m(memory);
    m.attach_cpu(cpu);
    TlsManager tm;
    // The thread lifecycle registers every TEB when it is created.
    tm.register_teb(memory, kTeb1, /*is_64bit=*/false);
    tm.register_teb(memory, kTeb2, /*is_64bit=*/false);

    impl_TlsAlloc(m, tm);
    const u32 index = static_cast<u32>(cpu.gpr.rax);
    ASSERT_NE(index, TLS_OUT_OF_INDEXES);

    auto set_args = [&](u32 slot, u32 value) {
        ASSERT_TRUE(memory.write_u32(kStack + 4, slot).is_ok());
        ASSERT_TRUE(memory.write_u32(kStack + 8, value).is_ok());
    };

    set_args(index, 0x11111111);
    impl_TlsSetValue(m, tm);

    cpu.seg.fs_desc.base = kTeb2;
    set_args(index, 0x22222222);
    impl_TlsSetValue(m, tm);

    cpu.seg.fs_desc.base = kTeb1;
    ASSERT_TRUE(memory.write_u32(kStack + 4, index).is_ok());
    impl_TlsFree(m, tm);
    ASSERT_EQ(cpu.gpr.rax, 1u);

    impl_TlsAlloc(m, tm);
    ASSERT_EQ(static_cast<u32>(cpu.gpr.rax), index);

    cpu.seg.fs_desc.base = kTeb2;
    ASSERT_TRUE(memory.write_u32(kStack + 4, index).is_ok());
    impl_TlsGetValue(m, tm);
    EXPECT_EQ(cpu.gpr.rax, 0u);
}

// A slot written without any Tls* call on that thread (the JIT fast path
// stores straight into TEB.TlsSlots) is still reset by TlsFree, and a TEB whose
// thread has exited is never written again.
TEST(TlsTebReuseTest, TlsFreeResetsLiveTebsOnlyAndIgnoresReleasedOnes) {
    constexpr GuestAddr kLive = 0x20000;
    constexpr GuestAddr kReleased = 0x22000;
    constexpr GuestAddr kStack = 0x30000;
    constexpr GuestAddr kSlots32 = 0xE10;  // TEB.TlsSlots (x86)

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(kLive, 0x4000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.map_region(kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());

    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.seg.fs_desc.base = kLive;
    cpu.set_sp(kStack);
    Marshaler m(memory);
    m.attach_cpu(cpu);
    TlsManager tm;
    tm.register_teb(memory, kLive, false);
    tm.register_teb(memory, kReleased, false);

    impl_TlsAlloc(m, tm);
    const u32 index = static_cast<u32>(cpu.gpr.rax);
    ASSERT_LT(index, 64u);
    // Both threads store through the fast path: no Tls* call records them.
    ASSERT_TRUE(memory.write_u32(kLive + kSlots32 + index * 4, 0x11111111).is_ok());
    ASSERT_TRUE(memory.write_u32(kReleased + kSlots32 + index * 4, 0x22222222).is_ok());
    // The second thread exits: its TEB is unregistered before being freed
    // (here the memory stays mapped so a stray write would be visible).
    tm.unregister_teb(kReleased);

    ASSERT_TRUE(memory.write_u32(kStack + 4, index).is_ok());
    impl_TlsFree(m, tm);
    ASSERT_EQ(cpu.gpr.rax, 1u);
    EXPECT_EQ(memory.read_u32(kLive + kSlots32 + index * 4).value_or(1), 0u);
    EXPECT_EQ(memory.read_u32(kReleased + kSlots32 + index * 4).value_or(0), 0x22222222u);
}

TEST_F(TlsManagerTest, TlsFreeClearsStoredValue) {
    u32 idx = mgr.tls_alloc();
    ASSERT_NE(idx, TLS_OUT_OF_INDEXES);
    mgr.tls_set_value(idx, 42);
    mgr.tls_free(idx);

    // Re-allocate should get the same slot with value reset to 0
    u32 idx2 = mgr.tls_alloc();
    EXPECT_EQ(idx2, idx);
    EXPECT_EQ(mgr.tls_get_value(idx2), 0u);
}

TEST_F(TlsManagerTest, TlsFreeInvalidIndexReturnsFalse) {
    EXPECT_FALSE(mgr.tls_free(TLS_TOTAL_SLOTS));
    EXPECT_FALSE(mgr.tls_free(TLS_OUT_OF_INDEXES));
}

TEST_F(TlsManagerTest, TlsFreeUnallocatedIndexReturnsFalse) {
    // Slot 1 is the first one Windows leaves free at startup (0 and 16 are
    // already allocated; see TlsWindowsOracleTest).
    EXPECT_FALSE(mgr.tls_free(1));
}

// =============================================================================
// Error Code Tests
// =============================================================================

TEST_F(TlsManagerTest, TlsGetValueSetsLastErrorToSuccess) {
    u32 idx = mgr.tls_alloc();
    ASSERT_NE(idx, TLS_OUT_OF_INDEXES);

    // Set last error to something else first
    set_last_error(error_codes::ERROR_INVALID_HANDLE);
    mgr.tls_get_value(idx);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_SUCCESS);
}

TEST_F(TlsManagerTest, TlsGetValueInvalidIndexReturnsZero) {
    u64 val = mgr.tls_get_value(TLS_TOTAL_SLOTS + 100);
    EXPECT_EQ(val, 0u);
    EXPECT_EQ(get_last_error(), error_codes::ERROR_INVALID_PARAMETER);
}

TEST_F(TlsManagerTest, TlsSetValueInvalidIndexReturnsFalse) {
    EXPECT_FALSE(mgr.tls_set_value(TLS_TOTAL_SLOTS, 42));
    EXPECT_EQ(get_last_error(), error_codes::ERROR_INVALID_PARAMETER);
}

// =============================================================================
// FLS Alias Tests
// =============================================================================

TEST_F(TlsManagerTest, FlsAllocGetSetRoundTrip) {
    u32 idx = mgr.fls_alloc();
    ASSERT_NE(idx, TLS_OUT_OF_INDEXES);

    EXPECT_TRUE(mgr.fls_set_value(idx, 0x1234));
    EXPECT_EQ(mgr.fls_get_value(idx), 0x1234u);
}

TEST_F(TlsManagerTest, FlsSharesSlotSpaceWithTls) {
    // Allocate via TLS, then via FLS -- they share the same pool
    u32 tls_idx = mgr.tls_alloc();
    u32 fls_idx = mgr.fls_alloc();
    EXPECT_NE(tls_idx, fls_idx);
    EXPECT_EQ(fls_idx, tls_idx + 1);
}

TEST_F(TlsManagerTest, FlsFreeWorks) {
    u32 idx = mgr.fls_alloc();
    ASSERT_NE(idx, TLS_OUT_OF_INDEXES);
    EXPECT_TRUE(mgr.fls_free(idx));
    // Slot is reusable
    u32 idx2 = mgr.fls_alloc();
    EXPECT_EQ(idx2, idx);
}

// =============================================================================
// Exhaustion Test
// =============================================================================

TEST_F(TlsManagerTest, ExhaustAllSlotsReturnsTlsOutOfIndexes) {
    // Two slots are allocated at startup (see TlsWindowsOracleTest).
    const u32 available = TLS_TOTAL_SLOTS - static_cast<u32>(std::size(kTlsSlotsAllocatedAtStartup));
    for (u32 i = 0; i < available; ++i) {
        u32 idx = mgr.tls_alloc();
        ASSERT_NE(idx, TLS_OUT_OF_INDEXES) << "Failed at slot " << i;
    }
    // Next alloc should fail
    u32 idx = mgr.tls_alloc();
    EXPECT_EQ(idx, TLS_OUT_OF_INDEXES);
}

// =============================================================================
// TEB-backed expansion slots (index >= 64)
// =============================================================================

TEST(TlsTebExpansionTest, SetValueDemandAllocatesExpansionArray) {
    // Windows stores expansion TLS in TEB.TlsExpansionSlots (x86 +0xF94),
    // demand-allocated on TlsSetValue. Guest code may inline that read.
    constexpr GuestAddr kTeb = 0x20000;
    constexpr usize kTebSize = 0x2000;

    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(kTeb, kTebSize, MemoryProtection::ReadWrite).is_ok());
    for (usize i = 0; i < kTebSize; ++i) {
        ASSERT_TRUE(memory.write_u8(kTeb + i, 0).is_ok());
    }

    cpu::CpuState cpu;
    cpu.init_protected_mode();
    cpu.seg.fs_desc.base = kTeb;

    TlsManager tm;
    // Burn the first 64 slots so the next alloc is an expansion index.
    for (u32 i = 0; i < TLS_MINIMUM_AVAILABLE; ++i) {
        ASSERT_NE(tm.tls_alloc(), TLS_OUT_OF_INDEXES);
    }
    const u32 idx = tm.tls_alloc();
    ASSERT_GE(idx, TLS_MINIMUM_AVAILABLE);
    ASSERT_NE(idx, TLS_OUT_OF_INDEXES);

    constexpr GuestAddr kStack = 0x30000;
    ASSERT_TRUE(memory.map_region(kStack, 0x1000, MemoryProtection::ReadWrite).is_ok());
    cpu.set_sp(kStack);
    ASSERT_TRUE(memory.write_u32(kStack, 0xDEADBEEF).is_ok());  // retaddr

    Marshaler m(memory);
    m.attach_cpu(cpu);

    auto set_args = [&](std::initializer_list<u32> args) {
        usize i = 0;
        for (u32 a : args) {
            ASSERT_TRUE(memory.write_u32(kStack + 4 + i * 4, a).is_ok());
            ++i;
        }
    };

    // Get before Set: expansion array absent ⇒ 0 (Windows contract).
    set_args({idx});
    impl_TlsGetValue(m, tm);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0u);
    EXPECT_EQ(memory.read_u32(kTeb + 0xF94).value_or(1), 0u);

    // Set must allocate TEB.TlsExpansionSlots and store the value there.
    set_args({idx, 0xCAFEBABEu});
    impl_TlsSetValue(m, tm);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 1u);

    const u32 expansion = memory.read_u32(kTeb + 0xF94).value_or(0);
    ASSERT_NE(expansion, 0u);
    const u32 slot = expansion + (idx - TLS_MINIMUM_AVAILABLE) * 4;
    EXPECT_EQ(memory.read_u32(slot).value_or(0), 0xCAFEBABEu);

    // Get via thunk agrees with the TEB-resident slot.
    set_args({idx});
    impl_TlsGetValue(m, tm);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rax), 0xCAFEBABEu);
}

// Learn, TlsSetValue: a value stored at an expansion index (64..1087) lives in
// the thread's TlsExpansionSlots array, allocated on that thread's first use;
// the only failure is lack of memory. Placement is first-fit, so every
// thread's first expansion write searches up from the same address: a search
// that loses the gap to another thread must retry, not fail. When it failed,
// the losing thread's TlsSetValue silently dropped its value -- a guest
// recursion count kept in a slot (Chaos FPhysicsRwLock) read back 0 and the
// matching ReleaseSRWLockShared never ran.
TEST(TlsExpansionSlotsTest, ConcurrentFirstUseGivesEveryThreadItsOwnArray) {
    constexpr int kThreads = 16;
    constexpr GuestAddr kTebBase = 0x100000;
    constexpr GuestAddr kTebStride = 0x2000;   // x64 TEB reaches 0x1788
    constexpr u32 kExpansionField = 0x1780;    // x64 TEB.TlsExpansionSlots
    GuestMemory memory;
    for (int i = 0; i < kThreads; ++i) {
        ASSERT_TRUE(memory.map_region(kTebBase + i * kTebStride, kTebStride,
                                      MemoryProtection::ReadWrite).is_ok());
    }
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<GuestAddr> arrays(kThreads, 0);
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            ready.fetch_add(1);
            while (!go.load()) std::this_thread::yield();
            arrays[i] = ensure_tls_expansion_slots(
                memory, kTebBase + i * kTebStride, /*is_64bit=*/true);
        });
    }
    while (ready.load() != kThreads) std::this_thread::yield();
    go.store(true);
    for (auto& t : threads) t.join();

    for (int i = 0; i < kThreads; ++i) {
        const GuestAddr teb = kTebBase + i * kTebStride;
        ASSERT_NE(arrays[i], 0u) << "thread " << i << " lost its first-fit race";
        EXPECT_EQ(memory.read_u64(teb + kExpansionField).value_or(0), arrays[i]);
        EXPECT_EQ(tls_expansion_slots(memory, teb, true), arrays[i]);
        // Zeroed: every expansion index starts NULL (Learn, TlsAlloc).
        EXPECT_EQ(memory.read_u64(arrays[i]).value_or(1), 0u);
        EXPECT_EQ(memory.read_u64(arrays[i] + (TLS_EXPANSION_SLOTS - 1) * 8)
                      .value_or(1), 0u);
        for (int j = 0; j < i; ++j) EXPECT_NE(arrays[i], arrays[j]);
        ASSERT_TRUE(memory.write_u64(arrays[i] + 8, 0x1000 + i).is_ok());
    }
    for (int i = 0; i < kThreads; ++i) {
        EXPECT_EQ(memory.read_u64(arrays[i] + 8).value_or(0), 0x1000u + i);
        // A second use finds the published array.
        EXPECT_EQ(ensure_tls_expansion_slots(memory, kTebBase + i * kTebStride,
                                             true),
                  arrays[i]);
    }
    // Thread exit frees the array and clears the field.
    for (int i = 0; i < kThreads; ++i) {
        const GuestAddr teb = kTebBase + i * kTebStride;
        release_tls_expansion_slots(memory, teb, true);
        EXPECT_EQ(tls_expansion_slots(memory, teb, true), 0u);
        EXPECT_TRUE(memory.read_u64(arrays[i]).is_err());
    }
}
