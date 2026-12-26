// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_stack_guard_growth.cpp
/// @brief PAGE_GUARD faults and user-stack growth against the measured
///        tools/oracle_probe/stack_guard_growth_probe .expected files.
///
/// The probe's custom-stack section, replayed: a 0x10000 reserve, the top
/// page committed, three PAGE_GUARD pages below it, TEB StackBase /
/// StackLimit / DeallocationStack aimed at it, then one read per page going
/// down. A read the memory refuses is the access violation every executor
/// reports; resolve_guard_page_fault decides what Windows does with it.

#include <gtest/gtest.h>

#include "core/memory/guest_memory.hpp"
#include "runtime/execution/stack_guard_growth.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kTeb = 0x00200000;

struct GuardFixture {
    GuestMemory mem;
    VirtualMemoryManager vmm{mem};
    cpu::CpuState cpu;
    bool is64;

    explicit GuardFixture(bool wide) : is64(wide) {
        (void)mem.map_region(kTeb, 0x2000, MemoryProtection::ReadWrite);
        if (wide) {
            cpu.init_long_mode();
            cpu.seg.gs_desc.base = kTeb;
        } else {
            cpu.init_protected_mode();
            cpu.seg.fs_desc.base = kTeb;
        }
        runtime::set_guard_page_hooks(runtime::GuardPageHooks{
            [this](u64 a) { return vmm.trip_guard_page(a); },
            [this](u64 address, u64 size, bool guard) {
                for (u64 page = address; page < address + size; page += 0x1000) {
                    VirtualAllocationQuery q{};
                    if (!vmm.virtual_query(page, q)) return false;
                    if (q.state == MEM_RESERVE) {
                        if (vmm.virtual_alloc(page, 0x1000, MEM_COMMIT,
                                              guard ? (PAGE_READWRITE | PAGE_GUARD)
                                                    : PAGE_READWRITE) == 0) {
                            return false;
                        }
                    } else if (!guard && (q.protect & PAGE_GUARD) != 0) {
                        (void)vmm.trip_guard_page(page);
                    }
                }
                return true;
            }});
    }
    ~GuardFixture() { runtime::set_guard_page_hooks({}); }

    void set_ptr(u32 off64, u32 off32, u64 v) {
        if (is64) (void)mem.write_u64(kTeb + off64, v);
        else (void)mem.write_u32(kTeb + off32, static_cast<u32>(v));
    }
    u64 ptr(u32 off64, u32 off32) {
        return is64 ? mem.read_u64(kTeb + off64).value() : mem.read_u32(kTeb + off32).value();
    }
    std::string prot(u64 a) {
        VirtualAllocationQuery q{};
        if (!vmm.virtual_query(a, q)) return "?";
        char b[32];
        std::snprintf(b, sizeof b, "%s/%x", q.state == MEM_COMMIT ? "C" : q.state == MEM_RESERVE ? "R" : "F",
                      q.state == MEM_COMMIT ? q.protect : 0u);
        return b;
    }
    /// One probe read: 0 when it went through (or the stack grew), else the
    /// code Windows raises.
    u32 touch(u64 at) {
        if (mem.read_u8(static_cast<GuestAddr>(at)).is_ok()) return 0;
        u32 code = 0xC0000005u;
        const auto r = runtime::resolve_guard_page_fault(cpu, mem, code, at);
        if (r == runtime::GuardPageFault::Resume) {
            EXPECT_TRUE(mem.read_u8(static_cast<GuestAddr>(at)).is_ok());
            return 0;
        }
        return code;
    }

    std::vector<std::string> custom_stack() {
        const u64 base = vmm.virtual_alloc(0, 0x10000, MEM_RESERVE, PAGE_READWRITE);
        EXPECT_NE(base, 0u);
        const u64 top = base + 0x10000;
        EXPECT_NE(vmm.virtual_alloc(top - 0x1000, 0x1000, MEM_COMMIT, PAGE_READWRITE), 0u);
        EXPECT_NE(vmm.virtual_alloc(top - 0x4000, 0x3000, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD), 0u);
        set_ptr(0x08, 0x04, top);
        set_ptr(0x10, 0x08, top - 0x1000);
        set_ptr(0x1478, 0xE0C, base);
        std::vector<std::string> rows;
        for (int k = 1; k < 16; ++k) {
            const u64 at = top - static_cast<u64>(k) * 0x1000 - 8;
            const u32 code = touch(at);
            char line[128];
            std::snprintf(line, sizeof line, "touch page %2d code=%x limit=top-%llx below=%s at=%s", k, code,
                          static_cast<unsigned long long>(top - ptr(0x10, 0x08)), prot(at - 0x1000).c_str(),
                          prot(at).c_str());
            rows.emplace_back(line);
            if (code == 0xC00000FDu || code == 0xC0000005u) break;
        }
        return rows;
    }
};

std::vector<std::string> expected_rows(int last, u32 overflow_page) {
    std::vector<std::string> rows;
    for (int k = 1; k <= last; ++k) {
        char line[128];
        if (static_cast<u32>(k) == overflow_page) {
            std::snprintf(line, sizeof line, "touch page %2d code=c00000fd limit=top-f000 below=C/4 at=C/4", k);
        } else {
            std::snprintf(line, sizeof line, "touch page %2d code=0 limit=top-%x below=C/104 at=C/4", k,
                          (k + 1) * 0x1000);
        }
        rows.emplace_back(line);
    }
    return rows;
}

}  // namespace

// stack_guard_growth_probe.expected: x64 keeps three guard pages and
// overflows on touch 12.
TEST(StackGuardGrowthTest, CustomStackGrowsAndOverflowsX64) {
    GuardFixture f(true);
    EXPECT_EQ(f.custom_stack(), expected_rows(12, 12));
}

// stack_guard_growth_probe.x86.expected: x86 keeps two and overflows on 13.
TEST(StackGuardGrowthTest, CustomStackGrowsAndOverflowsX86) {
    GuardFixture f(false);
    EXPECT_EQ(f.custom_stack(), expected_rows(13, 13));
}

// "nonstack touch": outside the thread's stack the first touch raises
// STATUS_GUARD_PAGE_VIOLATION and leaves a plain page.
TEST(StackGuardGrowthTest, GuardPageOutsideTheStackRaisesOnce) {
    GuardFixture f(true);
    const u64 g = f.vmm.virtual_alloc(0, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_GUARD);
    ASSERT_NE(g, 0u);
    EXPECT_EQ(f.touch(g), 0x80000001u);
    EXPECT_EQ(f.prot(g), "C/4");
    EXPECT_EQ(f.touch(g), 0u);
    u32 old = 0;
    ASSERT_TRUE(f.vmm.virtual_protect(g, 0x1000, PAGE_READWRITE | PAGE_GUARD, &old));
    EXPECT_FALSE(f.mem.write_u8(static_cast<GuestAddr>(g), 1).is_ok());
    u32 code = 0xC0000005u;
    EXPECT_EQ(runtime::resolve_guard_page_fault(f.cpu, f.mem, code, g), runtime::GuardPageFault::Raise);
    EXPECT_EQ(code, 0x80000001u);
    EXPECT_EQ(f.prot(g), "C/4");
}

// A plain access violation is left alone.
TEST(StackGuardGrowthTest, OrdinaryAccessViolationIsNotAGuardFault) {
    GuardFixture f(true);
    const u64 r = f.vmm.virtual_alloc(0, 0x1000, MEM_RESERVE, PAGE_READWRITE);
    ASSERT_NE(r, 0u);
    u32 code = 0xC0000005u;
    EXPECT_EQ(runtime::resolve_guard_page_fault(f.cpu, f.mem, code, r), runtime::GuardPageFault::None);
    EXPECT_EQ(code, 0xC0000005u);
}

// Guard-region size (stack_guarantee_rules_probe "guards="): 2 / 3 pages by
// default, GuaranteedStackBytes / page + 1 when larger.
TEST(StackGuardGrowthTest, GuardRegionSize) {
    EXPECT_EQ(runtime::stack_guard_pages(false, 0), 2u);
    EXPECT_EQ(runtime::stack_guard_pages(false, 0x1000), 2u);
    EXPECT_EQ(runtime::stack_guard_pages(false, 0x2000), 3u);
    EXPECT_EQ(runtime::stack_guard_pages(true, 0), 3u);
    EXPECT_EQ(runtime::stack_guard_pages(true, 0x2000), 3u);
    EXPECT_EQ(runtime::stack_guard_pages(true, 0x3000), 4u);
    EXPECT_EQ(runtime::stack_guard_pages(true, 0x8000), 9u);
    EXPECT_EQ(runtime::stack_guard_pages(true, 0x3b000), 60u);
}
