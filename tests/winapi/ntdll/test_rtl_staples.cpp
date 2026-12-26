// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_rtl_staples.cpp
/// @brief The ntdll exports of rtl_staples.hpp against Windows.
///
/// Every expected value is a Windows 11 measurement:
/// tools/oracle_probe/ntdll_staples_probe.c, recorded as
/// tests/oracle_data/ntdll_staples_probe{32,64}.expected. Each check names
/// the probe line it comes from. Every test runs in both bitnesses.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/pe/loader/teb_setup.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/core/thunk_registry.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/heap/heap.hpp>
#include <winapi/system/ntdll/loader/module.hpp>
#include <winapi/system/ntdll/ntdll_ext.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/rtl_staples.hpp>
#include <winapi/system/ntdll/sync/srw_word.hpp>
#include <winapi/system/ntdll/thread/thread.hpp>
#include <winapi/system/ntdll/vm/file_mapping.hpp>
#include <winapi/system/ntdll/vm/memory.hpp>

#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr u32 kSuccess = 0, kTimeout = 0x102, kTooSmall = 0xC0000023u, kInvalid = 0xC000000Du,
              kNameInvalid = 0xC0000033u, kNameTooLong = 0xC0000106u, kInvalid2 = 0xC00000F0u,
              kInvalid3 = 0xC00000F1u, kNotImplemented = 0xC0000002u;

// Guest addresses the fake guest call treats as the generic-table routines.
constexpr GuestAddr kCompareFn = 0x7100, kAllocateFn = 0x7200, kFreeFn = 0x7300;

class RtlStaplesTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        vmm = std::make_unique<VirtualMemoryManager>(memory, x64() ? 0x00007FFF'FFFEFFFFULL : 0x7FFEFFFFULL);
        heap = std::make_unique<HeapManager>(*vmm, memory, handles);
        sections = std::make_unique<FileMappingManager>(handles, memory);
        // Linear-backed low memory (both bitnesses), so the SRW words can be
        // operated on in place as at run time.
        ASSERT_TRUE(memory.enable_linear_reservation(0x100000));
        base = 0x10000;
        ASSERT_TRUE(memory.map_region(base, 0x80000, MemoryProtection::ReadWrite).is_ok());
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(base + 0x7F000);
        m = std::make_unique<Marshaler>(memory);
        m->attach_cpu(cpu);
        registry = std::make_unique<ThunkRegistry>(x64() ? 0x00007FFB00000000ull : 0x70000000ull);
        modules = std::make_unique<ModuleManager>(*registry);
        modules->set_guest_call([this](GuestAddr fn, const u64* args, usize count, bool) -> u64 {
            return guest(fn, args, count);
        });
        mgr.set_heap_manager(heap.get());
        mgr.set_module_manager(modules.get());
        mgr.set_file_mapping_manager(sections.get());
        mgr.set_handle_table(&handles);
        RtlStaplesServices services;
        services.current_directory = [] { return std::string("C:\\Windows"); };
        services.performance_counter = [] { return u64{0x123456789ull}; };
        services.push_activation_context = [this](u32 handle) {
            actctx_stack.push_back({handle, next_cookie});
            return next_cookie++;
        };
        services.pop_activation_context = [this](u32 cookie) {
            while (!actctx_stack.empty()) {
                const u32 top = actctx_stack.back().second;
                actctx_stack.pop_back();
                if (top == cookie) return;
            }
        };
        services.capture_active_activation_context = [this]() -> u32 {
            if (actctx_stack.empty() || actctx_stack.back().first == 0) return 0;
            ++refs[actctx_stack.back().first];
            return actctx_stack.back().first;
        };
        services.release_activation_context = [this](u32 handle) { --refs[handle]; };
        exports = make_rtl_staples_exports(mgr, std::move(services));
        next = base + 0x100;
    }
    bool x64() const { return GetParam(); }
    u32 ptr() const { return x64() ? 8 : 4; }

    // The generic-table routines (NTAPI), host side: keys are ULONGs.
    u64 guest(GuestAddr fn, const u64* args, usize count) {
        if (fn == kCompareFn) {
            EXPECT_EQ(count, 3u);
            ++compares;
            first_compare_arg = args[1];
            const u32 a = memory.read_u32(args[1]).value();
            const u32 b = memory.read_u32(args[2]).value();
            return a < b ? 0 : a > b ? 1 : 2;
        }
        if (fn == kAllocateFn) {
            EXPECT_EQ(count, 2u);
            last_alloc_size = static_cast<u32>(args[1]);
            if (fail_alloc) return 0;
            const GuestAddr a = alloc(static_cast<usize>(args[1]), 0xAB);
            allocations.push_back(a);
            return a;
        }
        if (fn == kFreeFn) {
            freed.push_back(args[1]);
            return 0;
        }
        ADD_FAILURE() << "unexpected guest call";
        return 0;
    }

    const ExportEntry* find(const std::string& name) const {
        for (const auto& e : exports.entries) if (e.name == name) return &e;
        return nullptr;
    }
    u64 call(const char* name, std::initializer_list<u64> args) {
        const ExportEntry* e = find(name);
        if (e == nullptr) { ADD_FAILURE() << "missing export " << name; return 0xDEADDEAD; }
        usize i = 0;
        for (u64 v : args) {
            if (x64()) {
                switch (i) {
                case 0: cpu.gpr.rcx = v; break;
                case 1: cpu.gpr.rdx = v; break;
                case 2: cpu.gpr.r8 = v; break;
                case 3: cpu.gpr.r9 = v; break;
                default: EXPECT_TRUE(memory.write_u64(cpu.sp() + 8 + 8 * i, v).is_ok()); break;
                }
            } else {
                EXPECT_TRUE(memory.write_u32(cpu.sp() + 4 + 4 * i, static_cast<u32>(v)).is_ok());
            }
            ++i;
        }
        cpu.pending_raise.active = false;
        cpu.gpr.rax = 0xDEADBEEF;
        call_export(*e, *m);
        return x64() ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFu);
    }
    /// x86 __fastcall: ECX, EDX.
    u64 fastcall(const char* name, u64 a0, u64 a1) {
        const ExportEntry* e = find(name);
        if (e == nullptr) { ADD_FAILURE() << "missing export " << name; return 0xDEADDEAD; }
        cpu.gpr.rcx = a0;
        cpu.gpr.rdx = a1;
        cpu.pending_raise.active = false;
        cpu.gpr.rax = 0xDEADBEEF;
        call_export(*e, *m);
        return x64() ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFu);
    }
    bool raised(u32 code) const { return cpu.pending_raise.active && cpu.pending_raise.code == code; }

    GuestAddr alloc(usize n, u8 fill = 0xCC) {
        const GuestAddr a = next;
        next += (n + 15) & ~usize{15};
        for (usize i = 0; i < n; ++i) EXPECT_TRUE(memory.write_u8(a + i, fill).is_ok());
        return a;
    }
    GuestAddr units(const std::u16string& s) {
        const GuestAddr a = alloc(2 * s.size() + 2);
        for (usize i = 0; i <= s.size(); ++i) EXPECT_TRUE(memory.write_u16(a + 2 * i, i < s.size() ? s[i] : 0).is_ok());
        return a;
    }
    u64 rd(GuestAddr a) { return x64() ? memory.read_u64(a).value() : memory.read_u32(a).value(); }
    void wr(GuestAddr a, u64 v) { EXPECT_TRUE((x64() ? memory.write_u64(a, v) : memory.write_u32(a, static_cast<u32>(v))).is_ok()); }
    std::u16string str16(GuestAddr a, usize chars) {
        std::u16string s;
        for (usize i = 0; i < chars; ++i) s.push_back(static_cast<char16_t>(memory.read_u16(a + 2 * i).value()));
        return s;
    }

    GuestMemory memory;
    HandleTable handles;
    std::unique_ptr<VirtualMemoryManager> vmm;
    std::unique_ptr<HeapManager> heap;
    std::unique_ptr<FileMappingManager> sections;
    std::unique_ptr<ThunkRegistry> registry;
    std::unique_ptr<ModuleManager> modules;
    cpu::CpuState cpu;
    std::unique_ptr<Marshaler> m;
    NtdllExtManager mgr;
    DllExports exports;
    GuestAddr base = 0;
    GuestAddr next = 0;
    std::vector<std::pair<u32, u32>> actctx_stack;
    std::map<u32, i32> refs;
    u32 next_cookie = 1;
    u32 compares = 0;
    u64 first_compare_arg = 0;
    u32 last_alloc_size = 0;
    bool fail_alloc = false;
    std::vector<GuestAddr> allocations;
    std::vector<u64> freed;
};

INSTANTIATE_TEST_SUITE_P(Bitness, RtlStaplesTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

TEST_P(RtlStaplesTest, LastWin32ErrorIsTheThreadLastError) {
    set_last_error(0x55);
    EXPECT_EQ(call("RtlGetLastWin32Error", {}), 0x55u);        // lasterr get_after_SetLastError
    call("RtlSetLastWin32Error", {0x1234});
    EXPECT_EQ(get_last_error(), 0x1234u);                       // lasterr GetLastError_after_set
    call("RtlSetLastWin32Error", {0});
    EXPECT_EQ(get_last_error(), 0u);                            // lasterr set0
}

TEST_P(RtlStaplesTest, CompareMemoryCountsLeadingMatches) {
    const GuestAddr a = alloc(8), b = alloc(8);
    const char* x = "abcdef", *y = "abcxef";
    for (int i = 0; i < 6; ++i) {
        ASSERT_TRUE(memory.write_u8(a + i, static_cast<u8>(x[i])).is_ok());
        ASSERT_TRUE(memory.write_u8(b + i, static_cast<u8>(y[i])).is_ok());
    }
    EXPECT_EQ(call("RtlCompareMemory", {a, b, 6}), 3u);         // cmpmem diff3
    EXPECT_EQ(call("RtlCompareMemory", {a, a, 6}), 6u);         // cmpmem same
    EXPECT_EQ(call("RtlCompareMemory", {a, b, 0}), 0u);         // cmpmem zero
    EXPECT_EQ(call("RtlCompareMemory", {a, b + 1, 6}), 0u);     // cmpmem first
    // Unprobed: an unmapped block faults.
    call("RtlCompareMemory", {a, 0x1000, 4});
    EXPECT_TRUE(raised(0xC0000005u));
}

TEST_P(RtlStaplesTest, QueryPerformanceCounterStoresTheCount) {
    const GuestAddr out = alloc(8);
    set_last_error(0xDEAD);
    EXPECT_EQ(call("RtlQueryPerformanceCounter", {out}) & 0xFF, 1u);  // qpc ret=1
    EXPECT_EQ(memory.read_u64(out).value(), 0x123456789ull);
    EXPECT_EQ(get_last_error(), 0xDEADu);                            // qpc err=dead
}

TEST_P(RtlStaplesTest, SleepConditionVariableSrwStatuses) {
    const GuestAddr cv = alloc(8, 0), lock = alloc(8, 0), timeout = alloc(8);
    srw_word::Word lw;
    ASSERT_TRUE(srw_word::resolve(memory, lock, x64(), lw));
    const u32 tid = ThreadManager::get_current_thread_id_static();
    // Exclusive sleep on a lock the thread does not hold is refused.
    ASSERT_TRUE(memory.write_u64(timeout, static_cast<u64>(-10000)).is_ok());
    EXPECT_EQ(call("RtlSleepConditionVariableSRW", {cv, lock, timeout, 0}), kInvalid);
    srw_word::acquire_exclusive(lw, tid);
    set_last_error(0xDEAD);
    // Flags other than CONDITION_VARIABLE_LOCKMODE_SHARED: _2, lock still held.
    EXPECT_EQ(call("RtlSleepConditionVariableSRW", {cv, lock, timeout, 2}), kInvalid2);           // cvsrw flags2
    EXPECT_EQ(call("RtlSleepConditionVariableSRW", {cv, lock, timeout, 0xFFFFFFFEu}), kInvalid2); // flagsFFFFFFFE
    EXPECT_TRUE(srw_word::owned_exclusively_by(lw, tid));
    // Relative 1 ms, zero and past absolute timeouts: STATUS_TIMEOUT, re-held.
    EXPECT_EQ(call("RtlSleepConditionVariableSRW", {cv, lock, timeout, 0}), kTimeout);            // excl_rel1ms
    EXPECT_TRUE(srw_word::owned_exclusively_by(lw, tid));
    ASSERT_TRUE(memory.write_u64(timeout, 0).is_ok());
    EXPECT_EQ(call("RtlSleepConditionVariableSRW", {cv, lock, timeout, 0}), kTimeout);            // excl_zero
    ASSERT_TRUE(memory.write_u64(timeout, 1).is_ok());
    EXPECT_EQ(call("RtlSleepConditionVariableSRW", {cv, lock, timeout, 0}), kTimeout);            // excl_abs_past
    EXPECT_TRUE(srw_word::owned_exclusively_by(lw, tid));
    srw_word::release_exclusive(lw, tid);
    srw_word::acquire_shared(lw, tid);
    ASSERT_TRUE(memory.write_u64(timeout, static_cast<u64>(-10000)).is_ok());
    EXPECT_EQ(call("RtlSleepConditionVariableSRW", {cv, lock, timeout, 1}), kTimeout);            // shared_rel1ms
    EXPECT_FALSE(srw_word::try_acquire_exclusive(lw, tid));                                       // held_shared
    (void)srw_word::release_shared(lw, tid);
    EXPECT_EQ(get_last_error(), 0xDEADu);                                                         // err=dead
}

TEST_P(RtlStaplesTest, AlpcAttributeSizesAndOffsets) {
    // alpc size: header 8 plus each allocated block.
    struct Size { u32 flag, x86, x64; };
    const Size sizes[] = {{0x80000000u, 0x14, 0x20}, {0x40000000u, 0x18, 0x28}, {0x20000000u, 0x1c, 0x28},
                          {0x10000000u, 0x18, 0x20}, {0x08000000u, 0x20, 0x20}, {0x04000000u, 0x0c, 0x10},
                          {0x02000000u, 0x10, 0x10}, {0x01000000u, 8, 8}, {0x00000001u, 8, 8}};
    const GuestAddr req = alloc(8);
    for (const Size& s : sizes) {
        wr(req, 0x5555);
        EXPECT_EQ(call("AlpcInitializeMessageAttribute", {s.flag, 0, 0, req}), kTooSmall) << std::hex << s.flag;
        EXPECT_EQ(rd(req), x64() ? s.x64 : s.x86) << std::hex << s.flag;
    }
    wr(req, 0);
    EXPECT_EQ(call("AlpcInitializeMessageAttribute", {0xFF000000u, 0, 0, req}), kTooSmall);       // alpc sizeFF
    const u64 need = rd(req);
    EXPECT_EQ(need, x64() ? 0xa0u : 0x6cu);
    const GuestAddr buf = alloc(0x200);
    EXPECT_EQ(call("AlpcInitializeMessageAttribute", {0xFF000000u, buf, need - 1, req}), kTooSmall); // alpc short
    EXPECT_EQ(memory.read_u32(buf).value(), 0xCCCCCCCCu);
    EXPECT_EQ(call("AlpcInitializeMessageAttribute", {0xFF000000u, buf, need, req}), kSuccess);   // alpc full
    EXPECT_EQ(memory.read_u32(buf).value(), 0xFF000000u);
    EXPECT_EQ(memory.read_u32(buf + 4).value(), 0u);
    EXPECT_EQ(memory.read_u32(buf + 8).value(), 0xCCCCCCCCu);
    // alpc get: offsets in the full buffer.
    const u32 off64[] = {8, 32, 64, 96, 120, 144, 152, 160};
    const u32 off32[] = {8, 20, 36, 56, 72, 96, 100, 108};
    for (int i = 0; i < 8; ++i) {
        const u32 flag = 0x80000000u >> i;
        EXPECT_EQ(call("AlpcGetMessageAttribute", {buf, flag}), buf + (x64() ? off64[i] : off32[i])) << std::hex << flag;
    }
    EXPECT_EQ(call("AlpcGetMessageAttribute", {buf, 0x00800000u}), 0u);  // not allocated
    EXPECT_EQ(call("AlpcGetMessageAttribute", {buf, 0x30000000u}), 0u);  // alpc get_two
    EXPECT_EQ(call("AlpcGetMessageAttribute", {buf, 0}), 0u);            // alpc get_zero
    // alpc all: every bit allocated; a low bit's block is the end.
    EXPECT_EQ(call("AlpcInitializeMessageAttribute", {0xFFFFFFFFu, buf, 0x200, req}), kSuccess);
    EXPECT_EQ(memory.read_u32(buf).value(), 0xFFFFFFFFu);
    EXPECT_EQ(call("AlpcGetMessageAttribute", {buf, 1}), buf + (x64() ? 160 : 108));
    // alpc get_valid_only / get_alloc_not_valid: AllocatedAttributes decides.
    ASSERT_TRUE(memory.write_u32(buf, 0x10000000u).is_ok());
    ASSERT_TRUE(memory.write_u32(buf + 4, 0x80000000u).is_ok());
    EXPECT_EQ(call("AlpcGetMessageAttribute", {buf, 0x80000000u}), 0u);
    EXPECT_EQ(call("AlpcGetMessageAttribute", {buf, 0x10000000u}), buf + 8);
    // alpc nullreq: RequiredBufferSize is unprobed.
    call("AlpcInitializeMessageAttribute", {0x30000000u, buf, 64, 0});
    EXPECT_TRUE(raised(0xC0000005u));
}

TEST_P(RtlStaplesTest, DbgPromptRaisesBreakpointWithoutDebugger) {
    const GuestAddr resp = alloc(16);
    call("DbgPrompt", {alloc(8, 0), resp, 16});
    EXPECT_TRUE(raised(0x80000003u));                                   // prompt call exc=80000003
    EXPECT_EQ(memory.read_u32(resp).value(), 0xCCCCCCCCu);              // prompt resp unchanged
}

TEST_P(RtlStaplesTest, DeviceFamilyAndMultiSession) {
    const GuestAddr uap = alloc(8), fam = alloc(4), form = alloc(4);
    call("RtlGetDeviceFamilyInfoEnum", {uap, fam, form});
    // family: Windows.Desktop, form unknown; UAP = 10.0.<build>.<UBR>.
    EXPECT_EQ(memory.read_u64(uap).value() >> 32, 0x000A0000u);
    EXPECT_EQ(memory.read_u32(fam).value(), 3u);
    EXPECT_EQ(memory.read_u32(form).value(), 0u);
    call("RtlGetDeviceFamilyInfoEnum", {0, fam, 0});                    // family nulls
    EXPECT_FALSE(cpu.pending_raise.active);
    // KUSER_SHARED_DATA.SharedDataFlags bit 8 (multisession code / kusd).
    ASSERT_TRUE(memory.map_region(pe::SHARED_USER_DATA_ADDRESS, 0x1000, MemoryProtection::ReadWrite).is_ok());
    ASSERT_TRUE(memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + 0x2F0, 0x90f).is_ok());
    EXPECT_EQ(call("RtlIsMultiSessionSku", {}) & 0xFF, 1u);
    ASSERT_TRUE(memory.write_u32(pe::SHARED_USER_DATA_ADDRESS + 0x2F0, 0x00f).is_ok());
    EXPECT_EQ(call("RtlIsMultiSessionSku", {}) & 0xFF, 0u);
}

TEST_P(RtlStaplesTest, GenericTableMatchesWindowsSplayShapes) {
    const u32 tsize = x64() ? 72 : 40;
    const GuestAddr t = alloc(128);
    call("RtlInitializeGenericTable", {t, kCompareFn, kAllocateFn, kFreeFn, 0x7777});
    // gtab init: root 0, list empty, OrderedPointer = &list, counts 0.
    const u32 ps = ptr();
    EXPECT_EQ(rd(t), 0u);
    EXPECT_EQ(rd(t + ps), t + ps);
    EXPECT_EQ(rd(t + 2 * ps), t + ps);
    EXPECT_EQ(rd(t + 3 * ps), t + ps);
    EXPECT_EQ(memory.read_u32(t + 4 * ps).value(), 0u);
    EXPECT_EQ(memory.read_u32(t + 4 * ps + 4).value(), 0u);
    EXPECT_EQ(rd(t + tsize - ps), 0x7777u);
    EXPECT_EQ(memory.read_u8(t + tsize).value(), 0xCCu);   // init_written_bytes
    // gtab enum_empty: NULL, RestartKey untouched.
    const GuestAddr restart = alloc(8);
    wr(restart, 0x5555);
    EXPECT_EQ(call("RtlEnumerateGenericTableWithoutSplaying", {t, restart}), 0u);
    EXPECT_EQ(rd(restart), 0x5555u);
    const GuestAddr key = alloc(16);
    ASSERT_TRUE(memory.write_u32(key, 0).is_ok());
    EXPECT_EQ(call("RtlLookupElementGenericTable", {t, key}), 0u);   // lookup_empty, no compares
    EXPECT_EQ(compares, 0u);

    const u32 header = x64() ? 0x28 : 0x18;
    const u32 keys[] = {5, 3, 8, 1, 4, 7};
    const GuestAddr newel = alloc(4);
    for (int i = 0; i < 6; ++i) {
        ASSERT_TRUE(memory.write_u32(key, keys[i]).is_ok());
        ASSERT_TRUE(memory.write_u32(newel, 0x77).is_ok());
        compares = 0;
        const u64 el = call("RtlInsertElementGenericTable", {t, key, i == 1 ? 12u : 4u, newel});
        EXPECT_EQ(last_alloc_size, header + (i == 1 ? 12u : 4u));       // gtab insert size
        EXPECT_EQ(el, allocations.back() + header);                       // data_off
        EXPECT_EQ(memory.read_u8(newel).value(), 1u);
        EXPECT_EQ(memory.read_u32(el).value(), keys[i]);
        if (compares) EXPECT_EQ(first_compare_arg, key);                  // first_is_buf
    }
    EXPECT_EQ(memory.read_u32(t + 4 * ps + 4).value(), 6u);
    const auto E = [&](int i) { return allocations[static_cast<usize>(i)]; };
    // gtab after_inserts: 7(4(1(-,3),5),8), root's parent is itself.
    EXPECT_EQ(rd(t), E(5));
    EXPECT_EQ(rd(E(5)), E(5));
    EXPECT_EQ(rd(E(5) + ps), E(4));
    EXPECT_EQ(rd(E(5) + 2 * ps), E(2));
    EXPECT_EQ(rd(E(4) + ps), E(3));
    EXPECT_EQ(rd(E(4) + 2 * ps), E(0));
    EXPECT_EQ(rd(E(3) + 2 * ps), E(1));
    EXPECT_EQ(rd(E(1)), E(3));
    // Insertion list: table -> E0 -> ... -> E5 -> table.
    EXPECT_EQ(rd(t + ps), E(0) + 3 * ps);
    EXPECT_EQ(rd(E(0) + 3 * ps), E(1) + 3 * ps);
    EXPECT_EQ(rd(E(5) + 3 * ps), t + ps);
    EXPECT_EQ(rd(E(0) + 4 * ps), t + ps);
    // gtab insert_dup: the existing element, FALSE, no allocation, splayed.
    ASSERT_TRUE(memory.write_u32(key, 4).is_ok());
    const usize before = allocations.size();
    compares = 0;
    EXPECT_EQ(call("RtlInsertElementGenericTable", {t, key, 4, newel}), E(4) + header);
    EXPECT_EQ(memory.read_u8(newel).value(), 0u);
    EXPECT_EQ(allocations.size(), before);
    EXPECT_EQ(compares, 2u);
    EXPECT_EQ(rd(t), E(4));
    EXPECT_EQ(rd(E(4) + 2 * ps), E(5));
    EXPECT_EQ(rd(E(5) + ps), E(0));
    // gtab lookup8: splayed (zig-zig); lookup6 missing: nothing changes.
    ASSERT_TRUE(memory.write_u32(key, 8).is_ok());
    EXPECT_EQ(call("RtlLookupElementGenericTable", {t, key}), E(2) + header);
    EXPECT_EQ(rd(t), E(2));
    EXPECT_EQ(rd(E(2) + ps), E(5));
    EXPECT_EQ(rd(E(5) + ps), E(4));
    EXPECT_EQ(rd(E(4) + 2 * ps), E(0));
    ASSERT_TRUE(memory.write_u32(key, 6).is_ok());
    EXPECT_EQ(call("RtlLookupElementGenericTable", {t, key}), 0u);
    EXPECT_EQ(rd(t), E(2));
    // gtab enum: in order, RestartKey = the element.
    wr(restart, 0);
    std::vector<u32> order;
    for (u64 p = call("RtlEnumerateGenericTableWithoutSplaying", {t, restart}); p != 0;
         p = call("RtlEnumerateGenericTableWithoutSplaying", {t, restart})) {
        order.push_back(memory.read_u32(p).value());
        EXPECT_EQ(rd(restart) + header, p);
    }
    EXPECT_EQ(order, (std::vector<u32>{1, 3, 4, 5, 7, 8}));
    EXPECT_EQ(rd(restart), E(2));                                       // enum_end
    EXPECT_EQ(rd(t), E(2));                                             // after_enum: unchanged
    // gtab delete3: leaf; parent 1 splayed to the root.
    ASSERT_TRUE(memory.write_u32(key, 3).is_ok());
    EXPECT_EQ(call("RtlDeleteElementGenericTable", {t, key}) & 0xFF, 1u);
    ASSERT_EQ(freed.size(), 1u);
    EXPECT_EQ(freed[0], E(1));
    EXPECT_EQ(memory.read_u32(t + 4 * ps + 4).value(), 5u);
    EXPECT_EQ(rd(t), E(3));
    EXPECT_EQ(rd(E(3) + 2 * ps), E(2));
    EXPECT_EQ(rd(E(2) + ps), E(4));
    EXPECT_EQ(rd(E(4) + 2 * ps), E(5));
    EXPECT_EQ(rd(E(5) + ps), E(0));
    EXPECT_EQ(rd(E(0) + 3 * ps), E(2) + 3 * ps);                        // list skips E1
    ASSERT_TRUE(memory.write_u32(key, 99).is_ok());
    EXPECT_EQ(call("RtlDeleteElementGenericTable", {t, key}) & 0xFF, 0u);  // delete99
    EXPECT_EQ(freed.size(), 1u);
    // gtab delete5: root 7(1(-,4),8).
    ASSERT_TRUE(memory.write_u32(key, 5).is_ok());
    EXPECT_EQ(call("RtlDeleteElementGenericTable", {t, key}) & 0xFF, 1u);
    EXPECT_EQ(rd(t), E(5));
    EXPECT_EQ(rd(E(5) + ps), E(3));
    EXPECT_EQ(rd(E(5) + 2 * ps), E(2));
    EXPECT_EQ(rd(E(3) + 2 * ps), E(4));
    // gtab insert_allocfail: NULL, NewElement FALSE, count unchanged.
    fail_alloc = true;
    ASSERT_TRUE(memory.write_u32(key, 50).is_ok());
    ASSERT_TRUE(memory.write_u32(newel, 0x77).is_ok());
    EXPECT_EQ(call("RtlInsertElementGenericTable", {t, key, 4, newel}), 0u);
    EXPECT_EQ(memory.read_u8(newel).value(), 0u);
    EXPECT_EQ(memory.read_u32(t + 4 * ps + 4).value(), 4u);
    fail_alloc = false;
    // gtab delete7_two_children: swapped with predecessor 4; tree 1(-,4(-,8)).
    ASSERT_TRUE(memory.write_u32(key, 7).is_ok());
    EXPECT_EQ(call("RtlDeleteElementGenericTable", {t, key}) & 0xFF, 1u);
    EXPECT_EQ(freed.back(), E(5));
    EXPECT_EQ(rd(t), E(3));
    EXPECT_EQ(rd(E(3)), E(3));
    EXPECT_EQ(rd(E(3) + ps), 0u);
    EXPECT_EQ(rd(E(3) + 2 * ps), E(4));
    EXPECT_EQ(rd(E(4) + ps), 0u);
    EXPECT_EQ(rd(E(4) + 2 * ps), E(2));
    EXPECT_EQ(rd(E(2)), E(4));
    // gtab after_more / delete20 / delete10.
    const u32 more[] = {20, 10, 30, 15};
    for (u32 k : more) {
        ASSERT_TRUE(memory.write_u32(key, k).is_ok());
        (void)call("RtlInsertElementGenericTable", {t, key, 4, newel});
    }
    // E6=20 E7=10 E8=30 E9=15: 15(10(8(1(-,4),-),-),30(20,-)).
    const GuestAddr e6 = allocations[6], e7 = allocations[7], e8 = allocations[8], e9 = allocations[9];
    EXPECT_EQ(rd(t), e9);
    EXPECT_EQ(rd(e9 + ps), e7);
    EXPECT_EQ(rd(e9 + 2 * ps), e8);
    EXPECT_EQ(rd(e8 + ps), e6);
    EXPECT_EQ(rd(e7 + ps), E(2));
    EXPECT_EQ(rd(E(2) + ps), E(3));
    ASSERT_TRUE(memory.write_u32(key, 20).is_ok());
    EXPECT_EQ(call("RtlDeleteElementGenericTable", {t, key}) & 0xFF, 1u);
    EXPECT_EQ(rd(t), e8);
    EXPECT_EQ(rd(e8 + ps), e9);
    EXPECT_EQ(rd(e8 + 2 * ps), 0u);
    ASSERT_TRUE(memory.write_u32(key, 10).is_ok());
    EXPECT_EQ(call("RtlDeleteElementGenericTable", {t, key}) & 0xFF, 1u);
    EXPECT_EQ(rd(t), e9);
    EXPECT_EQ(rd(e9 + ps), E(2));
    EXPECT_EQ(rd(e9 + 2 * ps), e8);
    EXPECT_EQ(rd(E(2)), e9);
    EXPECT_EQ(memory.read_u32(t + 4 * ps + 4).value(), 5u);
}

TEST_P(RtlStaplesTest, DosPathNameToNtPathName) {
    const GuestAddr nt = alloc(16), part = alloc(8), rel = alloc(32);
    struct Case { std::u16string in; std::u16string out; int part; int rel_len; int rel_off; };
    // dos abs ... rel_under_cwd_dot (cwd C:\Windows); rel_len -1: zeroed.
    const Case cases[] = {
        {u"C:\\foo\\bar.txt", u"\\??\\C:\\foo\\bar.txt", 11, -1, 0},
        {u"C:\\foo\\", u"\\??\\C:\\foo\\", -1, -1, 0},
        {u"C:\\", u"\\??\\C:\\", -1, -1, 0},
        {u"\\\\server\\share\\x.txt", u"\\??\\UNC\\server\\share\\x.txt", 21, -1, 0},
        {u"\\\\server\\share", u"\\??\\UNC\\server\\share", -1, -1, 0},
        {u"\\\\?\\C:\\x\\..\\y", u"\\??\\C:\\x\\..\\y", 12, -1, 0},
        {u"\\\\.\\COM1", u"\\??\\COM1", 4, -1, 0},
        {u"\\\\.\\C:\\a\\..\\b", u"\\??\\C:\\b", 7, -1, 0},
        {u"\\??\\C:\\x", u"\\??\\C:\\x", 7, -1, 0},
        {u"foo.txt", u"\\??\\C:\\Windows\\foo.txt", 15, 14, 15},
        {u"sub\\foo.txt", u"\\??\\C:\\Windows\\sub\\foo.txt", 19, 22, 15},
        {u"..\\foo.txt", u"\\??\\C:\\foo.txt", 7, -1, 0},
        {u"\\foo.txt", u"\\??\\C:\\foo.txt", 7, -1, 0},
        {u"C:foo.txt", u"\\??\\C:\\Windows\\foo.txt", 15, -1, 0},
        {u"NUL", u"\\??\\NUL", -1, -1, 0},
        {u"C:\\dir\\con.txt", u"\\??\\C:\\dir\\con.txt", 11, -1, 0},
        {u"C:\\dir\\COM1", u"\\??\\C:\\dir\\COM1", 11, -1, 0},
        {u"c:/a/../b/./c", u"\\??\\c:\\b\\c", 9, -1, 0},
        {u"C:\\foo. .", u"\\??\\C:\\foo", 7, -1, 0},
        {u".", u"\\??\\C:\\Windows", 7, -1, 0},
        {u"  C:\\x", u"\\??\\C:\\Windows\\  C:\\x", 20, 12, 15},
        {u"\\\\.\\", u"\\??\\", -1, -1, 0},
        {u"\\\\?\\", u"\\??\\", -1, -1, 0},
        {u"\\\\server", u"\\??\\UNC\\server", -1, -1, 0},
        {u"D:", u"\\??\\D:\\", -1, -1, 0},
        {u".\\x", u"\\??\\C:\\Windows\\x", 15, 2, 15},
    };
    for (const Case& c : cases) {
        const GuestAddr in = units(c.in);
        set_last_error(0xDEAD);
        ASSERT_EQ(call("RtlDosPathNameToNtPathName_U_WithStatus", {in, nt, part, rel}), kSuccess)
            << std::string(c.in.begin(), c.in.end());
        EXPECT_EQ(get_last_error(), 0xDEADu);
        const u16 len = memory.read_u16(nt).value();
        const GuestAddr buf = rd(nt + ptr());
        EXPECT_EQ(memory.read_u16(nt + 2).value(), len + 2);
        EXPECT_EQ(str16(buf, len / 2), c.out) << std::string(c.in.begin(), c.in.end());
        EXPECT_EQ(memory.read_u16(buf + len).value(), 0u);
        if (c.part < 0) EXPECT_EQ(rd(part), 0u) << std::string(c.in.begin(), c.in.end());
        else EXPECT_EQ(rd(part), buf + 2 * static_cast<u32>(c.part)) << std::string(c.in.begin(), c.in.end());
        const u32 us = x64() ? 16 : 8;
        if (c.rel_len < 0) {
            EXPECT_EQ(memory.read_u16(rel).value(), 0u);
            EXPECT_EQ(rd(rel + ptr()), 0u);
        } else {
            EXPECT_EQ(memory.read_u16(rel).value(), c.rel_len) << std::string(c.in.begin(), c.in.end());
            EXPECT_EQ(memory.read_u16(rel + 2).value(), c.rel_len);
            EXPECT_EQ(rd(rel + ptr()), buf + 2 * static_cast<u32>(c.rel_off));
        }
        EXPECT_EQ(rd(rel + us), 0u);
        EXPECT_EQ(rd(rel + us + ptr()), 0u);
    }
    // Failures: NtName and RelativeName untouched, FilePart NULL.
    const auto fails = [&](const std::u16string& in, u32 status, bool part_untouched) {
        for (usize i = 0; i < 16; ++i) ASSERT_TRUE(memory.write_u8(nt + i, 0xCC).is_ok());
        wr(part, 0x1111);
        const GuestAddr p = units(in);
        EXPECT_EQ(call("RtlDosPathNameToNtPathName_U_WithStatus", {p, nt, part, rel}), status);
        EXPECT_EQ(memory.read_u16(nt).value(), 0xCCCCu);
        EXPECT_EQ(rd(part), part_untouched ? 0x1111u : 0u);
    };
    fails(u"", kNameInvalid, false);                       // dos empty
    fails(u"   ", kNameInvalid, false);                    // dos spaces
    std::u16string p259 = u"C:\\";
    while (p259.size() < 259) p259.push_back(p259.size() % 50 == 0 ? u'\\' : u'b');
    const GuestAddr ok = units(p259);
    EXPECT_EQ(call("RtlDosPathNameToNtPathName_U_WithStatus", {ok, nt, part, rel}), kSuccess);  // abslen259
    fails(p259 + u"b", kNameTooLong, false);               // abslen260
    std::u16string r249(249, u'r');
    fails(r249, kNameTooLong, false);                      // rellen249
    std::u16string q = u"\\\\?\\C:\\";
    while (q.size() < 400) q.push_back(u'q');
    const GuestAddr qa = units(q);
    EXPECT_EQ(call("RtlDosPathNameToNtPathName_U_WithStatus", {qa, nt, part, rel}), kSuccess);  // devq_long400
    std::u16string huge = u"C:\\";
    while (huge.size() < 32800) huge.push_back(u'a');
    next = base + 0x40000;
    fails(huge, kNameTooLong, true);                       // long32800
    EXPECT_EQ(call("RtlDosPathNameToNtPathName_U_WithStatus", {units(u"C:\\x"), 0, 0, 0}), kInvalid);  // null_out
    EXPECT_EQ(call("RtlDosPathNameToNtPathName_U_WithStatus", {0, nt, 0, 0}), kNameInvalid);           // null_in
}

TEST_P(RtlStaplesTest, ActivationContextFastFrames) {
    const u32 size = x64() ? 0x48 : 0x24, frame_off = x64() ? 0x10 : 0x08;
    const GuestAddr f1 = alloc(size), f2 = alloc(size);
    wr(f1, size);
    wr(f2, size);
    const u32 flags_off = frame_off + 2 * ptr();
    // actx act: returns &Frame->Frame; Previous NULL, context, Flags 0x20.
    EXPECT_EQ(fastcall("RtlActivateActivationContextUnsafeFast", f1, 0x40001), f1 + frame_off);
    EXPECT_EQ(rd(f1 + frame_off), 0u);
    EXPECT_EQ(rd(f1 + frame_off + ptr()), 0x40001u);
    EXPECT_EQ(memory.read_u32(f1 + flags_off).value(), 0x20u);
    // actx q active_basic: the handle, a reference; ret 16 / 8.
    const GuestAddr info = alloc(16), ret = alloc(8);
    EXPECT_EQ(call("RtlQueryInformationActiveActivationContext", {1, info, x64() ? 16u : 8u, ret}), kSuccess);
    EXPECT_EQ(rd(info), 0x40001u);
    EXPECT_EQ(memory.read_u32(info + ptr()).value(), 0u);
    EXPECT_EQ(rd(ret), x64() ? 16u : 8u);
    EXPECT_EQ(refs[0x40001], 1);
    call("RtlReleaseActivationContext", {0x40001});
    EXPECT_EQ(refs[0x40001], 0);
    EXPECT_EQ(call("RtlQueryInformationActiveActivationContext", {1, info, 4, ret}), kTooSmall);  // _short
    EXPECT_EQ(rd(ret), x64() ? 16u : 8u);
    EXPECT_EQ(call("RtlQueryInformationActiveActivationContext", {1, 0, 0, ret}), kTooSmall);     // _null0
    EXPECT_EQ(call("RtlQueryInformationActiveActivationContext", {0, info, 64, ret}), kInvalid3); // class0
    EXPECT_EQ(rd(ret), 0u);
    EXPECT_EQ(call("RtlQueryInformationActiveActivationContext", {99, info, 64, ret}), kInvalid3);
    EXPECT_EQ(call("RtlQueryInformationActiveActivationContext", {2, 0, 0, ret}), kNotImplemented);
    // actx nested_null_ctx: Previous = F1's frame; NULL context active.
    fastcall("RtlActivateActivationContextUnsafeFast", f2, 0);
    EXPECT_EQ(rd(f2 + frame_off), f1 + frame_off);
    EXPECT_EQ(call("RtlQueryInformationActiveActivationContext", {1, info, 16, ret}), kSuccess);
    EXPECT_EQ(rd(info), 0u);
    // actx early_deact: deactivating F1 drops F2 too, nothing raised.
    fastcall("RtlDeactivateActivationContextUnsafeFast", f1, 0);
    EXPECT_FALSE(cpu.pending_raise.active);
    EXPECT_TRUE(actctx_stack.empty());
    EXPECT_EQ(memory.read_u32(f1 + flags_off).value(), 0x60u);
    // actx never_act: STATUS_SXS_MULTIPLE_DEACTIVATION.
    fastcall("RtlDeactivateActivationContextUnsafeFast", f2, 0);
    EXPECT_TRUE(raised(0xC0150011u));
}

TEST_P(RtlStaplesTest, QueryDebugBufferLayout) {
    const u32 ps = ptr();
    const GuestAddr b = call("RtlCreateQueryDebugBuffer", {0, 0});
    ASSERT_NE(b, 0u);
    // dbgbuf hdr0: section handle, ViewBaseClient = b, OffsetFree = header,
    // CommitSize 0x1000, ViewSize 4 MB, the rest 0.
    EXPECT_NE(rd(b), 0u);
    EXPECT_EQ(rd(b + ps), b);
    EXPECT_EQ(rd(b + 9 * ps), x64() ? 0xd0u : 0x68u);
    EXPECT_EQ(rd(b + 10 * ps), 0x1000u);
    EXPECT_EQ(rd(b + 11 * ps), 0x400000u);
    EXPECT_EQ(rd(b + 12 * ps), 0u);
    // Only PDI_MODULES is provided; the others fail before touching it.
    EXPECT_EQ(call("RtlQueryProcessDebugInformation", {0, 4, b}), kNotImplemented);
    EXPECT_EQ(rd(b + 8 * ps), 0u);
    EXPECT_EQ(call("RtlDestroyQueryDebugBuffer", {b}), kSuccess);   // dbgbuf destroy
    const GuestAddr b2 = call("RtlCreateQueryDebugBuffer", {0x10000, 0});
    ASSERT_NE(b2, 0u);
    EXPECT_EQ(rd(b2 + 11 * ps), 0x10000u);                          // dbgbuf hdr64k
    EXPECT_EQ(call("RtlDestroyQueryDebugBuffer", {b2}), kSuccess);
}

TEST_P(RtlStaplesTest, WnfSubscriptionFailsLoudly) {
    EXPECT_EQ(call("RtlSubscribeWnfStateChangeNotification", {alloc(8), 0, 0, 0, 0, 0, 0, 0}), kNotImplemented);
    EXPECT_EQ(call("RtlUnsubscribeWnfStateChangeNotification", {alloc(8)}), kNotImplemented);
}

}  // namespace
