// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_rtl_strings.cpp
/// @brief ntdll's Rtl counted-string family against Windows.
///
/// Every expected value is a Windows measurement: tests/oracle_data/
/// rtl_strings_probe.c, rtl_strings_detail_probe.c, rtl_is_text_unicode_probe.c
/// and rtl_is_text_unicode_tail_probe.c, run on Windows 10.0.26200 as x64 and
/// x86 (.expected / .x86.expected, identical apart from pointer sizes; ACP
/// 1252, OEMCP 437). Each check names the probe line it comes from. Every
/// test runs in both bitnesses.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/core/thunk_registry.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/system/ntdll/heap/heap.hpp>
#include <winapi/system/ntdll/vm/memory.hpp>
#include <winapi/system/ntdll/ntdll_ext.hpp>

#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr u32 kSuccess = 0, kSomeNotMapped = 0x107, kOverflow = 0x80000005u, kInvalid = 0xC000000Du,
              kTooSmall = 0xC0000023u, kInvalid2 = 0xC00000F0u, kInvalid4 = 0xC00000F2u,
              kInvalid5 = 0xC00000F3u, kNameTooLong = 0xC0000106u, kUnmappable = 0xC0000162u,
              kNotFound = 0xC0000225u;

class RtlStringsTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        vmm = std::make_unique<VirtualMemoryManager>(memory, x64() ? 0x00007FFF'FFFEFFFFULL : 0x7FFEFFFFULL);
        heap = std::make_unique<HeapManager>(*vmm, memory, handles);
        base = x64() ? 0x200010000ULL : 0x10000;
        ASSERT_TRUE(memory.map_region(base, 0x80000, MemoryProtection::ReadWrite).is_ok());
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.set_sp(base + 0x7F000);
        m = std::make_unique<Marshaler>(memory);
        m->attach_cpu(cpu);
        mgr.set_heap_manager(heap.get());
        exports = make_ntdll_ext_exports(mgr);
        next = base + 0x100;
    }
    bool x64() const { return GetParam(); }
    u32 ptr() const { return x64() ? 8 : 4; }

    const ExportEntry* find(const std::string& name) const {
        for (const auto& e : exports.entries) if (e.name == name) return &e;
        return nullptr;
    }
    u32 call(const char* name, std::initializer_list<u64> args) {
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
        e->handler(*m);
        return static_cast<u32>(cpu.gpr.rax);
    }
    bool raised_av() const { return cpu.pending_raise.active && cpu.pending_raise.code == 0xC0000005u; }

    GuestAddr alloc(usize n, u8 fill = 0xCC) {
        const GuestAddr a = next;
        next += (n + 15) & ~usize{15};
        for (usize i = 0; i < n; ++i) EXPECT_TRUE(memory.write_u8(a + i, fill).is_ok());
        return a;
    }
    GuestAddr bytes(const std::string& s) {
        const GuestAddr a = alloc(s.size() + 1);
        for (usize i = 0; i <= s.size(); ++i) EXPECT_TRUE(memory.write_u8(a + i, i < s.size() ? static_cast<u8>(s[i]) : 0).is_ok());
        return a;
    }
    GuestAddr units(const std::u16string& s) {
        const GuestAddr a = alloc(2 * s.size() + 2);
        for (usize i = 0; i <= s.size(); ++i) EXPECT_TRUE(memory.write_u16(a + 2 * i, i < s.size() ? s[i] : 0).is_ok());
        return a;
    }
    GuestAddr counted(u16 len, u16 max, GuestAddr buf) {
        const GuestAddr s = alloc(16);
        EXPECT_TRUE(memory.write_u16(s, len).is_ok());
        EXPECT_TRUE(memory.write_u16(s + 2, max).is_ok());
        EXPECT_TRUE((x64() ? memory.write_u64(s + 8, buf) : memory.write_u32(s + 4, static_cast<u32>(buf))).is_ok());
        return s;
    }
    GuestAddr ansi(const std::string& s) { return counted(static_cast<u16>(s.size()), static_cast<u16>(s.size()), bytes(s)); }
    GuestAddr uni(const std::u16string& s) { return counted(static_cast<u16>(2 * s.size()), static_cast<u16>(2 * s.size()), units(s)); }
    u16 len(GuestAddr s) { return memory.read_u16(s).value(); }
    u16 max(GuestAddr s) { return memory.read_u16(s + 2).value(); }
    GuestAddr buf(GuestAddr s) { return x64() ? memory.read_u64(s + 8).value() : memory.read_u32(s + 4).value(); }
    std::vector<u8> read(GuestAddr a, usize n) {
        std::vector<u8> v(n);
        for (usize i = 0; i < n; ++i) v[i] = memory.read_u8(a + i).value();
        return v;
    }
    std::string hex(GuestAddr a, usize n) {
        static const char* d = "0123456789abcdef";
        std::string out;
        for (u8 b : read(a, n)) { out.push_back(d[b >> 4]); out.push_back(d[b & 15]); }
        return out;
    }
    u64 heap_size(GuestAddr block) { return heap->heap_size(heap->get_process_heap(), 0, block); }

    GuestMemory memory;
    HandleTable handles;
    std::unique_ptr<VirtualMemoryManager> vmm;
    std::unique_ptr<HeapManager> heap;
    NtdllExtManager mgr;
    DllExports exports;
    cpu::CpuState cpu;
    std::unique_ptr<Marshaler> m;
    GuestAddr base = 0, next = 0;
};

INSTANTIATE_TEST_SUITE_P(Bitness, RtlStringsTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

// Windows' export list (win_ntdll.txt) for the family and each routine's
// NTAPI argument bytes from its wdm.h / ntifs.h / winternl.h prototype.
TEST_P(RtlStringsTest, ExportsTheWholeFamilyNameOnlyAfterEveryOrdinal) {
    const std::pair<const char*, u16> family[] = {
        {"RtlAnsiCharToUnicodeChar", 4}, {"RtlAnsiStringToUnicodeSize", 4}, {"RtlAnsiStringToUnicodeString", 12},
        {"RtlAppendAsciizToString", 8}, {"RtlAppendStringToString", 8}, {"RtlAppendUnicodeStringToString", 8},
        {"RtlAppendUnicodeToString", 8}, {"RtlCharToInteger", 12}, {"RtlCompareString", 12},
        {"RtlCompareUnicodeString", 12}, {"RtlCompareUnicodeStrings", 20}, {"RtlConsoleMultiByteToUnicodeN", 24},
        {"RtlCopyString", 8}, {"RtlCopyUnicodeString", 8}, {"RtlCreateUnicodeString", 8},
        {"RtlCreateUnicodeStringFromAsciiz", 8}, {"RtlCustomCPToUnicodeN", 24}, {"RtlDowncaseUnicodeChar", 4},
        {"RtlDowncaseUnicodeString", 12}, {"RtlDuplicateUnicodeString", 12}, {"RtlEqualString", 12},
        {"RtlEqualUnicodeString", 12}, {"RtlEraseUnicodeString", 4}, {"RtlFindCharInUnicodeString", 16},
        {"RtlFindUnicodeSubstring", 12}, {"RtlFreeAnsiString", 4}, {"RtlFreeOemString", 4}, {"RtlFreeUTF8String", 4},
        {"RtlGUIDFromString", 8}, {"RtlHashUnicodeString", 16}, {"RtlInitAnsiString", 8}, {"RtlInitAnsiStringEx", 8},
        {"RtlInitString", 8}, {"RtlInitStringEx", 8}, {"RtlInitUTF8String", 8}, {"RtlInitUTF8StringEx", 8},
        {"RtlInitUnicodeStringEx", 8}, {"RtlInt64ToUnicodeString", 16}, {"RtlIntegerToChar", 16},
        {"RtlIntegerToUnicodeString", 12}, {"RtlIsTextUnicode", 12}, {"RtlLargeIntegerToChar", 16},
        {"RtlMultiByteToUnicodeN", 20}, {"RtlMultiByteToUnicodeSize", 12}, {"RtlOemStringToUnicodeSize", 4},
        {"RtlOemStringToUnicodeString", 12}, {"RtlOemToUnicodeN", 20}, {"RtlPrefixString", 12},
        {"RtlPrefixUnicodeString", 12}, {"RtlStringFromGUID", 8}, {"RtlStringFromGUIDEx", 12},
        {"RtlUTF8StringToUnicodeString", 12}, {"RtlUnicodeStringToAnsiSize", 4}, {"RtlUnicodeStringToAnsiString", 12},
        {"RtlUnicodeStringToCountedOemString", 12}, {"RtlUnicodeStringToInteger", 12}, {"RtlUnicodeStringToOemSize", 4},
        {"RtlUnicodeStringToOemString", 12}, {"RtlUnicodeStringToUTF8String", 12}, {"RtlUnicodeToCustomCPN", 24},
        {"RtlUnicodeToMultiByteN", 20}, {"RtlUnicodeToMultiByteSize", 12}, {"RtlUnicodeToOemN", 20},
        {"RtlUnicodeToUTF8N", 20}, {"RtlUpcaseUnicodeChar", 4}, {"RtlUpcaseUnicodeString", 12},
        {"RtlUpcaseUnicodeStringToAnsiString", 12}, {"RtlUpcaseUnicodeStringToCountedOemString", 12},
        {"RtlUpcaseUnicodeStringToOemString", 12}, {"RtlUpcaseUnicodeToCustomCPN", 24},
        {"RtlUpcaseUnicodeToMultiByteN", 20}, {"RtlUpcaseUnicodeToOemN", 20}, {"RtlUpperChar", 4},
        {"RtlUpperString", 8}, {"RtlValidateUnicodeString", 8}, {"RtlxAnsiStringToUnicodeSize", 4},
        {"RtlxOemStringToUnicodeSize", 4}, {"RtlxUnicodeStringToAnsiSize", 4}, {"RtlxUnicodeStringToOemSize", 4}};
    ASSERT_EQ(std::size(family), 79u);
    usize last_numbered = 0;
    for (usize i = 0; i < exports.entries.size(); ++i) if (exports.entries[i].ordinal != 0) last_numbered = i;
    for (const auto& [name, bytes] : family) {
        SCOPED_TRACE(name);
        usize index = exports.entries.size();
        for (usize i = 0; i < exports.entries.size(); ++i) if (exports.entries[i].name == name) { index = i; break; }
        ASSERT_LT(index, exports.entries.size());
        EXPECT_EQ(exports.entries[index].ordinal, 0u);
        EXPECT_EQ(exports.entries[index].stdcall_bytes, bytes);
        EXPECT_GT(index, last_numbered);
    }
}

// probe "InitString len*", "InitStringEx len*", "InitUnicodeStringEx len*".
TEST_P(RtlStringsTest, InitSaturatesOrRefusesLongStrings) {
    std::string big(70000, 'a');
    const GuestAddr abc = bytes("abc"), long_src = bytes(big);
    const GuestAddr s = alloc(16);
    for (const char* name : {"RtlInitString", "RtlInitAnsiString", "RtlInitUTF8String"}) {
        SCOPED_TRACE(name);
        call(name, {s, abc});
        EXPECT_EQ(len(s), 3); EXPECT_EQ(max(s), 4); EXPECT_EQ(buf(s), abc);
        call(name, {s, 0});
        EXPECT_EQ(len(s), 0); EXPECT_EQ(max(s), 0); EXPECT_EQ(buf(s), 0u);
        call(name, {s, long_src});
        EXPECT_EQ(len(s), 65534); EXPECT_EQ(max(s), 65535);
    }
    for (const char* name : {"RtlInitStringEx", "RtlInitAnsiStringEx", "RtlInitUTF8StringEx"}) {
        SCOPED_TRACE(name);
        EXPECT_EQ(call(name, {s, abc}), kSuccess);
        EXPECT_EQ(len(s), 3); EXPECT_EQ(max(s), 4);
        EXPECT_EQ(call(name, {s, 0}), kSuccess);
        EXPECT_EQ(buf(s), 0u);
        ASSERT_TRUE(memory.write_u8(long_src + 65534, 0).is_ok());
        EXPECT_EQ(call(name, {s, long_src}), kSuccess);
        EXPECT_EQ(len(s), 0xFFFE); EXPECT_EQ(max(s), 0xFFFF);
        ASSERT_TRUE(memory.write_u8(long_src + 65534, 'a').is_ok());
        EXPECT_EQ(call(name, {s, long_src}), kNameTooLong);
        EXPECT_EQ(len(s), 0); EXPECT_EQ(max(s), 0); EXPECT_EQ(buf(s), long_src);
    }
    EXPECT_EQ(call("RtlInitUTF8StringEx", {s, bytes("\xff\xfe")}), kSuccess);
    EXPECT_EQ(len(s), 2);
    const GuestAddr w = units(std::u16string(32767, u'a'));
    EXPECT_EQ(call("RtlInitUnicodeStringEx", {s, w}), kNameTooLong);
    EXPECT_EQ(len(s), 0); EXPECT_EQ(buf(s), w);
    ASSERT_TRUE(memory.write_u16(w + 2 * 32766, 0).is_ok());
    EXPECT_EQ(call("RtlInitUnicodeStringEx", {s, w}), kSuccess);
    EXPECT_EQ(len(s), 0xFFFC); EXPECT_EQ(max(s), 0xFFFE);
    // fault 32 / 25: a NULL destination is an access violation.
    call("RtlInitAnsiStringEx", {0, abc});
    EXPECT_TRUE(raised_av());
}

// probe "UpperChar", "up"/"down" runs, "AnsiCharToUnicodeChar".
TEST_P(RtlStringsTest, CharacterMappings) {
    EXPECT_EQ(call("RtlUpperChar", {'a'}), u32{'A'});
    EXPECT_EQ(call("RtlUpperChar", {0xE9}), 0xE9u);
    EXPECT_EQ(call("RtlUpperChar", {0xFF}), 0xFFu);
    EXPECT_EQ(call("RtlUpcaseUnicodeChar", {0x00FF}), 0x0178u);
    EXPECT_EQ(call("RtlUpcaseUnicodeChar", {0x0131}), 0x0131u);
    EXPECT_EQ(call("RtlUpcaseUnicodeChar", {0x00B5}), 0x00B5u);
    EXPECT_EQ(call("RtlDowncaseUnicodeChar", {0x0178}), 0x00FFu);
    EXPECT_EQ(call("RtlDowncaseUnicodeChar", {0x0391}), 0x03B1u);
    EXPECT_EQ(call("RtlDowncaseUnicodeChar", {0x2160}), 0x2170u);
    EXPECT_EQ(call("RtlDowncaseUnicodeChar", {0xFF21}), 0xFF41u);
    EXPECT_EQ(call("RtlDowncaseUnicodeChar", {0x0130}), 0x0130u);
    const GuestAddr c = bytes("\x80\x81");
    const GuestAddr pp = alloc(8, 0);
    ASSERT_TRUE((x64() ? memory.write_u64(pp, c) : memory.write_u32(pp, static_cast<u32>(c))).is_ok());
    EXPECT_EQ(call("RtlAnsiCharToUnicodeChar", {pp}), 0x20ACu);
    EXPECT_EQ(call("RtlAnsiCharToUnicodeChar", {pp}), 0x0081u);
    EXPECT_EQ(x64() ? memory.read_u64(pp).value() : memory.read_u32(pp).value(), c + 2);
}

// probe "AnsiSize", "UniSize", "MBToUSize", "UToMBSize".
TEST_P(RtlStringsTest, SizeQueries) {
    for (const char* name : {"RtlAnsiStringToUnicodeSize", "RtlxAnsiStringToUnicodeSize", "RtlOemStringToUnicodeSize",
                             "RtlxOemStringToUnicodeSize"}) {
        EXPECT_EQ(call(name, {ansi("abc")}), 8u) << name;
        EXPECT_EQ(call(name, {ansi("")}), 2u) << name;
    }
    for (const char* name : {"RtlUnicodeStringToAnsiSize", "RtlxUnicodeStringToAnsiSize", "RtlUnicodeStringToOemSize",
                             "RtlxUnicodeStringToOemSize"}) {
        EXPECT_EQ(call(name, {uni(u"abc")}), 4u) << name;
        EXPECT_EQ(call(name, {counted(5, 5, units(u"abc"))}), 3u) << name;
        EXPECT_EQ(call(name, {uni(u"一Ā\xd800")}), 4u) << name;
    }
    const GuestAddr n = alloc(4);
    EXPECT_EQ(call("RtlMultiByteToUnicodeSize", {n, bytes("abc"), 3}), kSuccess);
    EXPECT_EQ(memory.read_u32(n).value(), 6u);
    EXPECT_EQ(call("RtlUnicodeToMultiByteSize", {n, units(u"abc"), 5}), kSuccess);
    EXPECT_EQ(memory.read_u32(n).value(), 2u);
}

// probe "MBToUN", "OemToUN", "ConsoleMBToUN", detail "ConsoleSpecial".
TEST_P(RtlStringsTest, MultiByteToUnicodeN) {
    const GuestAddr src = bytes(std::string("A\x80\x81\xe9\x01\x1f\x7f\x00Z\x9d", 10));
    const GuestAddr dst = alloc(64), n = alloc(4), sp = alloc(4);
    EXPECT_EQ(call("RtlMultiByteToUnicodeN", {dst, 100, n, src, 10}), kSuccess);
    EXPECT_EQ(memory.read_u32(n).value(), 20u);
    EXPECT_EQ(hex(dst, 22), "4100ac208100e90001001f007f0000005a009d00cccc");
    EXPECT_EQ(call("RtlMultiByteToUnicodeN", {dst, 5, n, src, 10}), kSuccess);
    EXPECT_EQ(memory.read_u32(n).value(), 4u);
    EXPECT_EQ(call("RtlOemToUnicodeN", {dst, 100, 0, src, 10}), kSuccess);
    EXPECT_EQ(hex(dst, 20), "4100c700fc00980301001f007f0000005a00a500");
    EXPECT_EQ(call("RtlOemToUnicodeN", {dst, 6, n, src, 10}), kOverflow);
    EXPECT_EQ(memory.read_u32(n).value(), 6u);
    EXPECT_EQ(call("RtlOemToUnicodeN", {dst, 6, n, bytes("abc"), 3}), kSuccess);
    EXPECT_EQ(call("RtlConsoleMultiByteToUnicodeN", {dst, 100, n, src, 10, sp}), kSuccess);
    EXPECT_EQ(memory.read_u32(sp).value(), 1u);
    EXPECT_EQ(call("RtlConsoleMultiByteToUnicodeN", {dst, 6, n, src, 10, sp}), kSuccess);
    EXPECT_EQ(memory.read_u32(sp).value(), 0u);
    EXPECT_EQ(call("RtlConsoleMultiByteToUnicodeN", {dst, 4, n, bytes("a\x01" "bc"), 4, sp}), kSuccess);
    EXPECT_EQ(memory.read_u32(sp).value(), 1u);
    call("RtlConsoleMultiByteToUnicodeN", {dst, 100, n, bytes("ab"), 2, 0});  // fault 48
    EXPECT_TRUE(raised_av());
}

// probe "UToMBN", "UToOemN", "UpUToMBN", "UpUToOemN"; detail "UToOemN".
TEST_P(RtlStringsTest, UnicodeToMultiByteN) {
    const GuestAddr src = units(u"aZé€一Ā\xd800xÿµ");
    const GuestAddr dst = alloc(32), n = alloc(4);
    EXPECT_EQ(call("RtlUnicodeToMultiByteN", {dst, 100, n, src, 20}), kSuccess);
    EXPECT_EQ(memory.read_u32(n).value(), 10u);
    EXPECT_EQ(hex(dst, 10), "615ae9803f413f78ffb5");
    EXPECT_EQ(call("RtlUnicodeToMultiByteN", {dst, 3, n, src, 19}), kSuccess);
    EXPECT_EQ(memory.read_u32(n).value(), 3u);
    // RtlUnicodeToOemN encodes with the ANSI table (U+00E9 -> E9, U+00C7 -> C7).
    EXPECT_EQ(call("RtlUnicodeToOemN", {dst, 100, n, src, 20}), kSuccess);
    EXPECT_EQ(hex(dst, 10), "615ae9803f413f78ffb5");
    EXPECT_EQ(call("RtlUnicodeToOemN", {dst, 3, n, src, 20}), kOverflow);
    EXPECT_EQ(call("RtlUnicodeToOemN", {dst, 8, n, units(u"Ç░"), 4}), kSuccess);
    EXPECT_EQ(hex(dst, 2), "c7a6");
    EXPECT_EQ(call("RtlUpcaseUnicodeToMultiByteN", {dst, 100, n, src, 20}), kSuccess);
    EXPECT_EQ(hex(dst, 10), "415ac9803f413f589fb5");
    EXPECT_EQ(call("RtlUpcaseUnicodeToMultiByteN", {dst, 3, n, src, 20}), kOverflow);
    EXPECT_EQ(call("RtlUpcaseUnicodeToOemN", {dst, 100, n, src, 20}), kSuccess);
    EXPECT_EQ(hex(dst, 10), "415a903f3f413f5859e6");
    EXPECT_EQ(call("RtlUpcaseUnicodeToOemN", {dst, 8, n, units(u"Ç░"), 4}), kSuccess);
    EXPECT_EQ(hex(dst, 2), "80b0");
    call("RtlUnicodeToMultiByteN", {0, 10, n, src, 6});  // fault 11
    EXPECT_TRUE(raised_av());
}

// probe "UToUTF8N *".
TEST_P(RtlStringsTest, UnicodeToUtf8N) {
    const GuestAddr dst = alloc(16), n = alloc(4);
    struct Case { std::u16string s; u32 len, cap, status, count; const char* data; };
    const Case cases[] = {
        {u"aé€", 6, 100, kSuccess, 6, "61c3a9e282ac"}, {u"aé€", 6, 3, kTooSmall, 3, "61c3a9"},
        {u"\xd83d\xde00z", 6, 100, kSuccess, 5, "f09f98807a"}, {u"\xd83d\xde00z", 6, 3, kTooSmall, 0, ""},
        {u"\xd800z", 4, 100, kSomeNotMapped, 4, "efbfbd7a"}, {u"\xd800z", 4, 3, kTooSmall, 3, "efbfbd"},
        {u"a\xd800", 4, 3, kTooSmall, 1, "61"}, {u"\xd800\xd800", 4, 100, kSomeNotMapped, 6, "efbfbdefbfbd"},
        {u"", 0, 0, kSuccess, 0, ""}};
    for (const auto& c : cases) {
        SCOPED_TRACE(c.cap);
        const GuestAddr src = units(c.s);
        ASSERT_TRUE(memory.write_u32(n, 0xDEAD).is_ok());
        EXPECT_EQ(call("RtlUnicodeToUTF8N", {dst, c.cap, n, src, c.len}), c.status);
        EXPECT_EQ(memory.read_u32(n).value(), c.count);
        EXPECT_EQ(hex(dst, c.count), c.data);
    }
    const GuestAddr pair = units(u"\xd83d\xde00");
    EXPECT_EQ(call("RtlUnicodeToUTF8N", {dst, 100, n, pair, 3}), kInvalid5);
    EXPECT_EQ(call("RtlUnicodeToUTF8N", {0, 0, n, pair, 3}), kSomeNotMapped);
    EXPECT_EQ(memory.read_u32(n).value(), 3u);
    EXPECT_EQ(call("RtlUnicodeToUTF8N", {0, 0, 0, pair, 4}), kInvalid);
    EXPECT_EQ(call("RtlUnicodeToUTF8N", {dst, 10, n, 0, 0}), kInvalid4);
}

// probe "AnsiToU", "OemToU", "UTF8ToU" and the matching Free lines.
TEST_P(RtlStringsTest, NarrowToUnicodeString) {
    const GuestAddr d = alloc(16);
    EXPECT_EQ(call("RtlAnsiStringToUnicodeString", {d, ansi("h\xe9llo"), 1}), kSuccess);
    EXPECT_EQ(len(d), 10); EXPECT_EQ(max(d), 12);
    EXPECT_EQ(heap_size(buf(d)), 12u);
    EXPECT_EQ(hex(buf(d), 12), "6800e9006c006c006f000000");
    EXPECT_TRUE(heap->heap_free(heap->get_process_heap(), 0, buf(d)));  // RtlFreeUnicodeString lives in the heap thunks
    EXPECT_EQ(call("RtlOemStringToUnicodeString", {d, ansi("h\xe9llo"), 1}), kSuccess);
    EXPECT_EQ(hex(buf(d), 12), "680098036c006c006f000000");
    EXPECT_EQ(call("RtlUTF8StringToUnicodeString", {d, ansi("h\xe9llo"), 1}), kSuccess);
    EXPECT_EQ(hex(buf(d), 12), "6800fdff6c006c006f000000");
    EXPECT_EQ(call("RtlUTF8StringToUnicodeString", {d, ansi("\xed\xa0\x80"), 1}), kSuccess);
    EXPECT_EQ(hex(buf(d), 6), "fdfffdff0000");
    const GuestAddr caller = alloc(64);
    const GuestAddr c = counted(0x1111, 10, caller);
    EXPECT_EQ(call("RtlAnsiStringToUnicodeString", {c, ansi("h\xe9llo"), 0}), kOverflow);
    EXPECT_EQ(len(c), 0x1111);
    EXPECT_EQ(hex(caller, 2), "cccc");
    const GuestAddr c2 = counted(0x1111, 0, caller);
    EXPECT_EQ(call("RtlAnsiStringToUnicodeString", {c2, ansi(""), 0}), kOverflow);
    const GuestAddr c3 = counted(0x1111, 8, caller);
    EXPECT_EQ(call("RtlAnsiStringToUnicodeString", {c3, ansi("abc"), 0}), kSuccess);
    EXPECT_EQ(len(c3), 6); EXPECT_EQ(hex(caller, 10), "6100620063000000cccc");
    const std::string big(0x7FFF, 'a');
    const GuestAddr u = alloc(16);
    EXPECT_EQ(call("RtlAnsiStringToUnicodeString", {u, counted(0x7FFF, 0x7FFF, bytes(big)), 1}), kInvalid2);
    EXPECT_EQ(call("RtlUTF8StringToUnicodeString", {u, counted(0x7FFE, 0x7FFE, bytes(big)), 1}), kSuccess);
    EXPECT_EQ(len(u), 65532); EXPECT_EQ(max(u), 65534);
    call("RtlAnsiStringToUnicodeString", {0, ansi("abc"), 1});  // fault 2
    EXPECT_TRUE(raised_av());
}

// probe "UToAnsi", "UToOem", "UToCOem", "UToUTF8", "UpUTo*", "Free*".
TEST_P(RtlStringsTest, UnicodeToNarrowString) {
    const GuestAddr a = alloc(16);
    EXPECT_EQ(call("RtlUnicodeStringToAnsiString", {a, uni(u"héllo"), 1}), kSuccess);
    EXPECT_EQ(len(a), 5); EXPECT_EQ(max(a), 6); EXPECT_EQ(heap_size(buf(a)), 6u);
    EXPECT_EQ(hex(buf(a), 6), "68e96c6c6f00");
    call("RtlFreeAnsiString", {a});
    EXPECT_EQ(hex(a, x64() ? 16 : 8), std::string(x64() ? 32 : 16, '0'));
    const GuestAddr caller = alloc(32);
    // Only RtlUnicodeStringToAnsiString truncates: MaximumLength - 1 bytes + NUL.
    const GuestAddr t = counted(0x1111, 5, caller);
    EXPECT_EQ(call("RtlUnicodeStringToAnsiString", {t, uni(u"héllo"), 0}), kOverflow);
    EXPECT_EQ(len(t), 4); EXPECT_EQ(hex(caller, 7), "68e96c6c00cccc");
    const GuestAddr t0 = counted(0x1111, 0, caller);
    EXPECT_EQ(call("RtlUnicodeStringToAnsiString", {t0, uni(u"h"), 0}), kOverflow);
    EXPECT_EQ(len(t0), 0x1111);
    const GuestAddr caller2 = alloc(32);
    const GuestAddr o = counted(0x1111, 5, caller2);
    EXPECT_EQ(call("RtlUnicodeStringToOemString", {o, uni(u"héllo"), 0}), kOverflow);
    EXPECT_EQ(len(o), 0x1111); EXPECT_EQ(hex(caller2, 2), "cccc");
    EXPECT_EQ(call("RtlUnicodeStringToOemString", {a, uni(u"a一b"), 1}), kSuccess);
    EXPECT_EQ(hex(buf(a), 4), "613f6200");
    // RtlFreeOemString frees but leaves the fields.
    const GuestAddr block = buf(a);
    call("RtlFreeOemString", {a});
    EXPECT_EQ(buf(a), block); EXPECT_EQ(len(a), 3);
    // Counted OEM: no NUL, MaximumLength = Length, unmappable characters.
    EXPECT_EQ(call("RtlUnicodeStringToCountedOemString", {a, uni(u"héllo"), 1}), kSuccess);
    EXPECT_EQ(len(a), 5); EXPECT_EQ(max(a), 5); EXPECT_EQ(hex(buf(a), 5), "68e96c6c6f");
    EXPECT_EQ(call("RtlUnicodeStringToCountedOemString", {a, uni(u"a一b"), 1}), kUnmappable);
    EXPECT_EQ(len(a), 3); EXPECT_EQ(max(a), 0); EXPECT_EQ(buf(a), 0u);
    const GuestAddr c = counted(0x1111, 20, alloc(32));
    EXPECT_EQ(call("RtlUnicodeStringToCountedOemString", {c, uni(u"a一b"), 0}), kUnmappable);
    EXPECT_EQ(len(c), 3); EXPECT_EQ(hex(buf(c), 4), "613f62cc");
    EXPECT_EQ(call("RtlUnicodeStringToCountedOemString", {c, uni(u"xĀÿ"), 0}), kSuccess);
    EXPECT_EQ(call("RtlUnicodeStringToCountedOemString", {c, uni(u""), 0}), kSuccess);
    EXPECT_EQ(len(c), 0); EXPECT_EQ(max(c), 0); EXPECT_EQ(buf(c), 0u);
    EXPECT_EQ(call("RtlUnicodeStringToCountedOemString", {c, uni(u"a?b"), 1}), kSuccess);
    // Upcase forms: OEM table; the non-counted OEM form checks for '?' too.
    EXPECT_EQ(call("RtlUpcaseUnicodeStringToAnsiString", {a, uni(u"héllo"), 1}), kSuccess);
    EXPECT_EQ(hex(buf(a), 6), "48c94c4c4f00");
    EXPECT_EQ(call("RtlUpcaseUnicodeStringToOemString", {a, uni(u"héllo"), 1}), kSuccess);
    EXPECT_EQ(hex(buf(a), 6), "48904c4c4f00");
    EXPECT_EQ(call("RtlUpcaseUnicodeStringToOemString", {a, uni(u"€"), 1}), kUnmappable);
    EXPECT_EQ(len(a), 1); EXPECT_EQ(buf(a), 0u);
    const GuestAddr up = counted(0x1111, 5, caller);
    EXPECT_EQ(call("RtlUpcaseUnicodeStringToAnsiString", {up, uni(u"héllo"), 0}), kOverflow);
    EXPECT_EQ(len(up), 0x1111);
    EXPECT_EQ(call("RtlUpcaseUnicodeStringToCountedOemString", {a, uni(u"xĀÿ"), 1}), kSuccess);
    EXPECT_EQ(hex(buf(a), 3), "584159");
    EXPECT_EQ(max(a), 3);
}

// probe "UToUTF8 *", detail "UToUTF8 euro".
TEST_P(RtlStringsTest, UnicodeToUtf8String) {
    const GuestAddr a = alloc(16);
    EXPECT_EQ(call("RtlUnicodeStringToUTF8String", {a, uni(u"héllo"), 1}), kSuccess);
    EXPECT_EQ(len(a), 6); EXPECT_EQ(max(a), 7); EXPECT_EQ(hex(buf(a), 7), "68c3a96c6c6f00");
    call("RtlFreeUTF8String", {a});
    EXPECT_EQ(buf(a), 0u);
    EXPECT_EQ(call("RtlUnicodeStringToUTF8String", {a, uni(u"ab\xd800" u"c"), 1}), kSomeNotMapped);
    EXPECT_EQ(hex(buf(a), 7), "6162efbfbd6300");
    const GuestAddr caller = alloc(16);
    const GuestAddr c = counted(0x1111, 6, caller);
    EXPECT_EQ(call("RtlUnicodeStringToUTF8String", {c, uni(u"héllo"), 0}), kTooSmall);
    EXPECT_EQ(len(c), 0x1111); EXPECT_EQ(hex(caller, 6), "68c3a96c6ccc");
    const GuestAddr c4 = counted(0x1111, 4, caller);
    EXPECT_EQ(call("RtlUnicodeStringToUTF8String", {c4, uni(u"a一b"), 0}), kTooSmall);
    const GuestAddr c0 = counted(0x1111, 0, caller);
    EXPECT_EQ(call("RtlUnicodeStringToUTF8String", {c0, uni(u""), 0}), kOverflow);
    const GuestAddr odd = alloc(16, 0xCC);
    EXPECT_EQ(call("RtlUnicodeStringToUTF8String", {odd, counted(5, 5, units(u"abc")), 1}), kInvalid5);
    EXPECT_EQ(len(odd), 0xCCCC); EXPECT_EQ(max(odd), 0); EXPECT_EQ(buf(odd), 0u);
    const GuestAddr euro = units(std::u16string(21845, u'€'));
    EXPECT_EQ(call("RtlUnicodeStringToUTF8String", {a, counted(2 * 21845, 2 * 21845, euro), 1}), kInvalid2);
    EXPECT_EQ(call("RtlUnicodeStringToUTF8String", {a, counted(2 * 21844, 2 * 21844, euro), 1}), kSuccess);
    EXPECT_EQ(len(a), 65532); EXPECT_EQ(max(a), 65533);
}

// probe "UpcaseU", "DowncaseU", detail "DowncaseU empty".
TEST_P(RtlStringsTest, CaseMappedStrings) {
    const GuestAddr src = uni(u"aBéÿıςz");
    const GuestAddr d = alloc(16);
    EXPECT_EQ(call("RtlUpcaseUnicodeString", {d, src, 1}), kSuccess);
    EXPECT_EQ(len(d), 14); EXPECT_EQ(max(d), 14);
    EXPECT_EQ(hex(buf(d), 14), "41004200c90078013101c2035a00");
    EXPECT_EQ(call("RtlDowncaseUnicodeString", {d, src, 1}), kSuccess);
    EXPECT_EQ(hex(buf(d), 14), "61006200e900ff003101c2037a00");
    EXPECT_EQ(call("RtlDowncaseUnicodeString", {d, uni(u""), 1}), kSuccess);
    EXPECT_NE(buf(d), 0u); EXPECT_EQ(max(d), 0);
    const GuestAddr caller = alloc(32);
    const GuestAddr c = counted(0x1111, 12, caller);
    EXPECT_EQ(call("RtlUpcaseUnicodeString", {c, src, 0}), kOverflow);
    EXPECT_EQ(len(c), 0x1111);
    const GuestAddr same = counted(6, 8, units(u"abc"));
    EXPECT_EQ(call("RtlUpcaseUnicodeString", {same, same, 0}), kSuccess);
    EXPECT_EQ(hex(buf(same), 8), "4100420043000000");
}

// probe "CmpStr", "CmpU", detail "EqU *".
TEST_P(RtlStringsTest, CompareEqualPrefix) {
    EXPECT_EQ(call("RtlCompareString", {ansi("a"), ansi("\xe9"), 0}), static_cast<u32>(-136));
    EXPECT_EQ(call("RtlCompareString", {ansi("a"), ansi("\xe9"), 1}), static_cast<u32>(-168));
    EXPECT_EQ(call("RtlCompareString", {ansi("abc"), ansi("ABC"), 0}), 32u);
    EXPECT_EQ(call("RtlCompareString", {ansi("abc"), ansi("abcdef"), 1}), static_cast<u32>(-3));
    EXPECT_EQ(call("RtlCompareString", {ansi("["), ansi("a"), 1}), 26u);
    EXPECT_EQ(call("RtlEqualString", {ansi("\xe9"), ansi("\xc9"), 1}), 0u);
    EXPECT_EQ(call("RtlPrefixString", {ansi("ab"), ansi("abc"), 0}), 1u);
    EXPECT_EQ(call("RtlCompareUnicodeString", {uni(u"a"), uni(u"￿"), 0}), static_cast<u32>(-65438));
    EXPECT_EQ(call("RtlCompareUnicodeString", {uni(u"ı"), uni(u"I"), 1}), 232u);
    EXPECT_EQ(call("RtlCompareUnicodeString", {uni(u"ÿ"), uni(u"Ÿ"), 1}), 0u);
    const GuestAddr p1 = units(u"abc"), p2 = units(u"abcdef");
    EXPECT_EQ(call("RtlCompareUnicodeStrings", {p1, 3, p2, 6, 0}), static_cast<u32>(-3));
    EXPECT_EQ(call("RtlCompareUnicodeStrings", {0, 0, 0, 0, 0}), 0u);
    EXPECT_EQ(call("RtlEqualUnicodeString", {uni(u"aé"), uni(u"aÉ"), 1}), 1u);
    EXPECT_EQ(call("RtlPrefixUnicodeString", {uni(u"ab"), uni(u"abc"), 0}), 1u);
    // Odd lengths: bytes for a case-sensitive test, whole characters otherwise.
    const GuestAddr oa = counted(5, 5, units(u"abţ")), ob = counted(5, 5, units(u"abɣ"));
    EXPECT_EQ(call("RtlEqualUnicodeString", {oa, ob, 0}), 1u);
    EXPECT_EQ(call("RtlEqualUnicodeString", {oa, ob, 1}), 0u);
    EXPECT_EQ(call("RtlCompareUnicodeString", {oa, ob, 0}), 0u);
    EXPECT_EQ(call("RtlEqualUnicodeString", {counted(5, 5, units(u"abc")), counted(5, 5, units(u"abd")), 0}), 0u);
    EXPECT_EQ(call("RtlPrefixUnicodeString", {counted(3, 3, units(u"ab")), uni(u"abc"), 0}), 1u);
    call("RtlCompareUnicodeString", {0, uni(u"a"), 0});  // fault 3
    EXPECT_TRUE(raised_av());
}

// probe "CopyString", "CopyUString", "AppendStr", "AppendU*", "UpperString"; detail "CopyU M=*".
TEST_P(RtlStringsTest, CopyAppendUpper) {
    const GuestAddr caller = alloc(32);
    GuestAddr d = counted(0x1111, 10, caller);
    call("RtlCopyString", {d, ansi("hello")});
    EXPECT_EQ(len(d), 5); EXPECT_EQ(hex(caller, 6), "68656c6c6fcc");
    d = counted(0x1111, 3, caller);
    call("RtlCopyString", {d, ansi("hello")});
    EXPECT_EQ(len(d), 3);
    call("RtlCopyString", {d, 0});
    EXPECT_EQ(len(d), 0);
    for (u16 mx : {10, 11, 12}) {
        const GuestAddr b = alloc(32);
        const GuestAddr u = counted(0, mx, b);
        call("RtlCopyUnicodeString", {u, uni(u"hello")});
        EXPECT_EQ(len(u), 10);
        EXPECT_EQ(hex(b + 10, 2), mx >= 12 ? "0000" : "cccc") << mx;
    }
    const GuestAddr ob = alloc(32);
    const GuestAddr ou = counted(0, 11, ob);
    call("RtlCopyUnicodeString", {ou, counted(9, 9, units(u"hello"))});
    EXPECT_EQ(len(ou), 9); EXPECT_EQ(hex(ob, 12), "680065006c006c000000cccc");
    const GuestAddr ab = alloc(32);
    ASSERT_TRUE(memory.write_u16(ab, 'a').is_ok()); ASSERT_TRUE(memory.write_u16(ab + 2, 'b').is_ok());
    GuestAddr au = counted(4, 12, ab);
    EXPECT_EQ(call("RtlAppendUnicodeToString", {au, units(u"cde")}), kSuccess);
    EXPECT_EQ(len(au), 10); EXPECT_EQ(hex(ab, 12), "610062006300640065000000");
    au = counted(10, 12, ab);
    EXPECT_EQ(call("RtlAppendUnicodeStringToString", {au, uni(u"xy")}), kTooSmall);
    EXPECT_EQ(len(au), 10);
    EXPECT_EQ(call("RtlAppendUnicodeToString", {au, 0}), kSuccess);
    const GuestAddr odd = alloc(32);
    ASSERT_TRUE(memory.write_u16(odd, 'a').is_ok()); ASSERT_TRUE(memory.write_u16(odd + 2, 'b').is_ok());
    const GuestAddr oddu = counted(3, 20, odd);
    EXPECT_EQ(call("RtlAppendUnicodeStringToString", {oddu, uni(u"cde")}), kSuccess);
    EXPECT_EQ(len(oddu), 9); EXPECT_EQ(hex(odd, 10), "61006300640065000000");
    const GuestAddr sb = alloc(16);
    ASSERT_TRUE(memory.write_u8(sb, 'a').is_ok()); ASSERT_TRUE(memory.write_u8(sb + 1, 'b').is_ok());
    const GuestAddr s = counted(2, 6, sb);
    EXPECT_EQ(call("RtlAppendAsciizToString", {s, bytes("cde")}), kSuccess);
    EXPECT_EQ(len(s), 5); EXPECT_EQ(hex(sb, 6), "6162636465cc");
    EXPECT_EQ(call("RtlAppendStringToString", {s, ansi("x\x01")}), kTooSmall);
    EXPECT_EQ(call("RtlAppendAsciizToString", {s, 0}), kSuccess);
    const GuestAddr ub = alloc(16);
    const GuestAddr us = counted(0x1111, 10, ub);
    call("RtlUpperString", {us, ansi("ab\xe9\xff\xb5z")});
    EXPECT_EQ(len(us), 6); EXPECT_EQ(hex(ub, 7), "4142e9ffb55acc");
}

// probe "CreateU", "CreateUA", "Dup", "Erase"; detail "CreateUA null".
TEST_P(RtlStringsTest, CreateDuplicateErase) {
    const GuestAddr d = alloc(16);
    EXPECT_EQ(call("RtlCreateUnicodeString", {d, units(u"hello")}), 1u);
    EXPECT_EQ(len(d), 10); EXPECT_EQ(max(d), 12); EXPECT_EQ(heap_size(buf(d)), 12u);
    const GuestAddr untouched = alloc(16, 0xCC);
    EXPECT_EQ(call("RtlCreateUnicodeString", {untouched, units(std::u16string(32767, u'a'))}), 0u);
    EXPECT_EQ(len(untouched), 0xCCCC);
    EXPECT_EQ(call("RtlCreateUnicodeString", {d, units(std::u16string(32766, u'a'))}), 1u);
    EXPECT_EQ(len(d), 65532); EXPECT_EQ(max(d), 65534);
    EXPECT_EQ(call("RtlCreateUnicodeStringFromAsciiz", {d, bytes("h\xe9llo")}), 1u);
    EXPECT_EQ(hex(buf(d), 12), "6800e9006c006c006f000000");
    EXPECT_EQ(call("RtlCreateUnicodeStringFromAsciiz", {d, 0}), 1u);
    EXPECT_EQ(len(d), 0); EXPECT_EQ(max(d), 2); EXPECT_EQ(heap_size(buf(d)), 2u);
    EXPECT_EQ(call("RtlCreateUnicodeStringFromAsciiz", {untouched, bytes(std::string(32767, 'a'))}), 0u);

    const GuestAddr abc = units(u"abc");
    const GuestAddr src = counted(6, 8, abc);
    const u32 flags[] = {0, 1, 2, 3, 4, 0x80000000u};
    const u32 status[] = {kSuccess, kSuccess, kInvalid, kSuccess, kInvalid, kInvalid};
    const u16 maxes[] = {6, 8, 0, 8, 0, 0};
    for (int i = 0; i < 6; ++i) {
        const GuestAddr out = alloc(16, 0xCC);
        EXPECT_EQ(call("RtlDuplicateUnicodeString", {flags[i], src, out}), status[i]) << flags[i];
        if (status[i] == kSuccess) {
            EXPECT_EQ(len(out), 6); EXPECT_EQ(max(out), maxes[i]); EXPECT_EQ(heap_size(buf(out)), maxes[i]);
        } else {
            EXPECT_EQ(len(out), 0xCCCC);
        }
    }
    const GuestAddr empty = counted(0, 10, abc), out = alloc(16, 0xCC);
    EXPECT_EQ(call("RtlDuplicateUnicodeString", {1, empty, out}), kSuccess);
    EXPECT_EQ(max(out), 0); EXPECT_EQ(buf(out), 0u);
    EXPECT_EQ(call("RtlDuplicateUnicodeString", {3, 0, out}), kSuccess);
    EXPECT_EQ(max(out), 2); EXPECT_EQ(hex(buf(out), 2), "0000");
    EXPECT_EQ(call("RtlDuplicateUnicodeString", {0, counted(5, 8, abc), out}), kInvalid);
    EXPECT_EQ(call("RtlDuplicateUnicodeString", {0, counted(8, 6, abc), out}), kInvalid);
    EXPECT_EQ(call("RtlDuplicateUnicodeString", {0, src, 0}), kInvalid);
    const GuestAddr big = alloc(0x10000);
    EXPECT_EQ(call("RtlDuplicateUnicodeString", {1, counted(0xFFFE, 0xFFFE, big), out}), kNameTooLong);
    EXPECT_EQ(call("RtlDuplicateUnicodeString", {0, counted(0xFFFE, 0xFFFE, big), out}), kSuccess);

    const GuestAddr eb = units(u"abcdefgh");
    const GuestAddr e = counted(6, 7, eb);
    call("RtlEraseUnicodeString", {e});
    EXPECT_EQ(len(e), 0); EXPECT_EQ(hex(eb, 9), "000000000000000065");
    const GuestAddr en = counted(6, 10, 0);
    call("RtlEraseUnicodeString", {en});
    EXPECT_EQ(len(en), 6);
}

// probe "FindChar *", "FindSub *".
TEST_P(RtlStringsTest, Search) {
    const GuestAddr s = uni(u"hello world"), pos = alloc(2);
    const struct { std::u16string set; u32 flags, status; u16 pos; } cases[] = {
        {u" o", 0, kSuccess, 10}, {u" o", 1, kSuccess, 14}, {u" o", 2, kSuccess, 2}, {u" o", 3, kSuccess, 20},
        {u"xyz", 0, kNotFound, 0}, {u"O", 0, kNotFound, 0}, {u"O", 4, kSuccess, 10}, {u"O", 5, kSuccess, 14},
        {u"", 0, kNotFound, 0}, {u"", 2, kSuccess, 2}, {u"d", 0, kSuccess, 22}, {u"d", 1, kSuccess, 20},
        {u" o", 8, kInvalid, 0}};
    for (const auto& c : cases) {
        ASSERT_TRUE(memory.write_u16(pos, 0xABCD).is_ok());
        EXPECT_EQ(call("RtlFindCharInUnicodeString", {c.flags, s, uni(c.set), pos}), c.status) << c.flags;
        EXPECT_EQ(memory.read_u16(pos).value(), c.pos) << c.flags;
    }
    EXPECT_EQ(call("RtlFindCharInUnicodeString", {0, counted(9, 9, units(u"hello")), uni(u"o"), pos}), kInvalid);
    EXPECT_EQ(call("RtlFindCharInUnicodeString", {4, uni(u"ABÉC"), uni(u"é"), pos}), kSuccess);
    EXPECT_EQ(memory.read_u16(pos).value(), 6);
    EXPECT_EQ(call("RtlFindCharInUnicodeString", {0, s, uni(u"o"), 0}), kInvalid);

    const GuestAddr full = uni(u"Hello World World");
    const GuestAddr fb = buf(full);
    EXPECT_EQ(call("RtlFindUnicodeSubstring", {full, uni(u"World"), 0}), static_cast<u32>(fb + 12));
    EXPECT_EQ(call("RtlFindUnicodeSubstring", {full, uni(u"world"), 0}), 0u);
    EXPECT_EQ(call("RtlFindUnicodeSubstring", {full, uni(u"world"), 1}), static_cast<u32>(fb + 12));
    EXPECT_EQ(call("RtlFindUnicodeSubstring", {full, uni(u""), 0}), static_cast<u32>(fb));
    EXPECT_EQ(call("RtlFindUnicodeSubstring", {full, uni(u"Hello World World!"), 0}), 0u);
    EXPECT_EQ(call("RtlFindUnicodeSubstring", {full, uni(u"lo W"), 0}), static_cast<u32>(fb + 6));
}

// probe "StrFromGUID*", "GUIDFromStr *"; detail "GUIDFromStr *".
TEST_P(RtlStringsTest, GuidText) {
    const u8 raw[16] = {0x67, 0x45, 0x23, 0x01, 0xab, 0x89, 0xef, 0xcd, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
    const GuestAddr g = alloc(16);
    for (int i = 0; i < 16; ++i) ASSERT_TRUE(memory.write_u8(g + i, raw[i]).is_ok());
    const GuestAddr d = alloc(16);
    EXPECT_EQ(call("RtlStringFromGUID", {g, d}), kSuccess);
    EXPECT_EQ(len(d), 76); EXPECT_EQ(max(d), 78); EXPECT_EQ(heap_size(buf(d)), 78u);
    std::string text;
    for (int i = 0; i < 39; ++i) text.push_back(static_cast<char>(memory.read_u16(buf(d) + 2 * i).value()));
    EXPECT_EQ(text, std::string("{01234567-89ab-cdef-0123-456789abcdef}") + '\0');
    const GuestAddr caller = alloc(80);
    EXPECT_EQ(call("RtlStringFromGUIDEx", {g, counted(0x1111, 76, caller), 0}), kTooSmall);
    EXPECT_EQ(hex(caller, 2), "cccc");
    const GuestAddr c = counted(0x1111, 78, caller);
    EXPECT_EQ(call("RtlStringFromGUIDEx", {g, c, 0}), kSuccess);
    EXPECT_EQ(len(c), 76); EXPECT_EQ(hex(caller + 74, 4), "7d000000");

    const GuestAddr out = alloc(16);
    struct Case { std::u16string s; int bytes; u32 status; const char* guid; };
    const Case cases[] = {
        {u"{01234567-89ab-CDEF-0123-456789ABCDEF}", -1, kSuccess, "67452301ab89efcd0123456789abcdef"},
        {u"01234567-89ab-CDEF-0123-456789ABCDEF", -1, kInvalid, "cccccccccccccccccccccccccccccccc"},
        {u"{01234567-89ab-CDEF-0123-456789ABCDEF}", 74, kInvalid, "67452301ab89efcdcccccccccccccccc"},
        {u"{01234567-89ab-CDEF-0123-456789ABCDEF}x", -1, kInvalid, "67452301ab89efcdcccccccccccccccc"},
        {u"{01234567-89ab-CDEF-0123-456789ABCDEF}", 77, kSuccess, "67452301ab89efcd0123456789abcdef"},
        {std::u16string(u"{01234567-89ab-CDEF-0123-456789ABCDEF}") + u'\0' + u'x', 80, kSuccess, "67452301ab89efcd0123456789abcdef"},
        {u"{01234567-89aX-CDEF-0123-456789ABCDEF}", -1, kInvalid, "67452301cccccccccccccccccccccccc"},
        {u"{01234567 89ab-CDEF-0123-456789ABCDEF}", -1, kInvalid, "67452301cccccccccccccccccccccccc"},
        {u"{1234567-89ab-CDEF-0123-456789ABCDEF0}", -1, kInvalid, "cccccccccccccccccccccccccccccccc"},
        {u"{0x234567-89ab-CDEF-0123-456789ABCDEF}", -1, kInvalid, "cccccccccccccccccccccccccccccccc"},
        {u"{ffffffff-ffff-ffff-ffff-ffffffffffff}", -1, kSuccess, "ffffffffffffffffffffffffffffffff"}};
    for (const auto& k : cases) {
        for (int i = 0; i < 16; ++i) ASSERT_TRUE(memory.write_u8(out + i, 0xCC).is_ok());
        const GuestAddr b = units(k.s);
        const u16 l = static_cast<u16>(k.bytes < 0 ? 2 * k.s.size() : k.bytes);
        EXPECT_EQ(call("RtlGUIDFromString", {counted(l, l, b), out}), k.status);
        EXPECT_EQ(hex(out, 16), k.guid);
    }
}

// probe "Hash *".
TEST_P(RtlStringsTest, Hash) {
    const GuestAddr h = alloc(4);
    const struct { std::u16string s; u32 ci, alg, status, value; } cases[] = {
        {u"", 0, 0, kSuccess, 0}, {u"a", 1, 1, kSuccess, 0x41}, {u"abc", 0, 0, kSuccess, 0x3025f862},
        {u"abc", 1, 1, kSuccess, 0x20440042}, {u"Hello World", 0, 1, kSuccess, 0xc908f484},
        {u"Hello World", 1, 0, kSuccess, 0x32a8d484}, {u"é一", 1, 0, kSuccess, 0x00c97f77},
        {u"ı", 1, 0, kSuccess, 0x131}, {u"abc", 0, 2, kInvalid, 0}, {u"abc", 2, 1, kSuccess, 0x20440042}};
    for (const auto& c : cases) {
        ASSERT_TRUE(memory.write_u32(h, 0xDEADBEEF).is_ok());
        EXPECT_EQ(call("RtlHashUnicodeString", {uni(c.s), c.ci, c.alg, h}), c.status);
        EXPECT_EQ(memory.read_u32(h).value(), c.value);
    }
    EXPECT_EQ(call("RtlHashUnicodeString", {counted(5, 5, units(u"abc")), 0, 1, h}), kSuccess);
    EXPECT_EQ(memory.read_u32(h).value(), 0x00611841u);
    EXPECT_EQ(call("RtlHashUnicodeString", {0, 0, 0, h}), kInvalid);
    EXPECT_EQ(call("RtlHashUnicodeString", {uni(u"a"), 0, 0, 0}), kInvalid);
}

// probe "CharToInt *" / "UStrToInt *"; detail "UStrToInt *".
TEST_P(RtlStringsTest, TextToInteger) {
    const GuestAddr v = alloc(4);
    const struct { const char* s; u32 base, status, value; } cases[] = {
        {"123", 0, kSuccess, 123}, {"0x1A", 0, kSuccess, 0x1a}, {"0X1a", 0, kSuccess, 0}, {"0b101", 0, kSuccess, 5},
        {"0o17", 0, kSuccess, 15}, {"017", 0, kSuccess, 17}, {"-5", 0, kSuccess, 0xfffffffb}, {"+7", 0, kSuccess, 7},
        {"\t42", 0, kSuccess, 42}, {"FF", 16, kSuccess, 0xff}, {"101", 2, kSuccess, 5}, {"19", 8, kSuccess, 1},
        {"4294967296", 0, kSuccess, 0}, {"99999999999", 0, kSuccess, 0x4876e7ff}, {"abc", 0, kSuccess, 0},
        {"12abc", 0, kSuccess, 12}, {"0x", 0, kSuccess, 0}, {"-0x10", 0, kSuccess, 0xfffffff0}, {"--5", 0, kSuccess, 0},
        {"0x1A", 16, kSuccess, 0}, {"\x01" "5", 0, kSuccess, 5}, {"-4294967295", 0, kSuccess, 1},
        {"12", 3, kInvalid, 0xdeadbeef}, {"z", 36, kInvalid, 0xdeadbeef}};
    for (const auto& c : cases) {
        SCOPED_TRACE(c.s);
        ASSERT_TRUE(memory.write_u32(v, 0xDEADBEEF).is_ok());
        EXPECT_EQ(call("RtlCharToInteger", {bytes(c.s), c.base, v}), c.status);
        EXPECT_EQ(memory.read_u32(v).value(), c.value);
        std::u16string w(c.s, c.s + std::strlen(c.s));
        ASSERT_TRUE(memory.write_u32(v, 0xDEADBEEF).is_ok());
        EXPECT_EQ(call("RtlUnicodeStringToInteger", {uni(w), c.base, v}), c.status);
        EXPECT_EQ(memory.read_u32(v).value(), c.status == kSuccess ? c.value : 0u);
    }
    EXPECT_EQ(call("RtlCharToInteger", {bytes(""), 0, v}), kSuccess);
    EXPECT_EQ(call("RtlUnicodeStringToInteger", {uni(u""), 0, v}), kInvalid);
    EXPECT_EQ(call("RtlUnicodeStringToInteger", {counted(3, 3, units(u"12")), 0, v}), kInvalid);
    EXPECT_EQ(call("RtlUnicodeStringToInteger", {counted(4, 4, units(u"1234")), 0, v}), kSuccess);
    EXPECT_EQ(memory.read_u32(v).value(), 12u);
    EXPECT_EQ(call("RtlUnicodeStringToInteger", {uni(u" " u"5"), 0, v}), kSuccess);
    EXPECT_EQ(memory.read_u32(v).value(), 0u);
    call("RtlUnicodeStringToInteger", {uni(u"1"), 0, 0});  // fault 5
    EXPECT_TRUE(raised_av());
}

// probe "IntToChar *", "LIntToChar *", "IntToU *", "Int64ToU *".
TEST_P(RtlStringsTest, IntegerToText) {
    const GuestAddr b = alloc(72);
    auto reset = [&] { for (int i = 0; i < 72; ++i) (void)memory.write_u8(b + i, 0xCC); };
    const struct { u32 v, base; i32 len; u32 status; const char* out; } cases[] = {
        {123, 10, 16, kSuccess, "31323300"}, {123, 0, 16, kSuccess, "31323300"}, {0xABCD, 16, 16, kSuccess, "4142434400"},
        {123, 10, 3, kSuccess, "313233cc"}, {123, 10, 2, kOverflow, "cccc"}, {123, 7, 16, kInvalid, "cc"},
        {123, 10, 0, kOverflow, "cc"}, {123, 10, -1, kOverflow, "cc"}, {0, 10, 16, kSuccess, "3000"},
        {0x80000000u, 10, 16, kSuccess, "3231343734383336343800"}, {123, 36, 16, kInvalid, "cc"}};
    for (const auto& c : cases) {
        reset();
        EXPECT_EQ(call("RtlIntegerToChar", {c.v, c.base, static_cast<u32>(c.len), b}), c.status);
        EXPECT_EQ(hex(b, std::strlen(c.out) / 2), c.out);
    }
    EXPECT_EQ(call("RtlIntegerToChar", {123, 10, 16, 0}), 0xC0000005u);
    EXPECT_FALSE(raised_av());
    const GuestAddr li = alloc(8);
    ASSERT_TRUE(memory.write_u64(li, ~u64{0}).is_ok());
    reset();
    EXPECT_EQ(call("RtlLargeIntegerToChar", {li, 10, 32, b}), kSuccess);
    EXPECT_EQ(hex(b, 21), "313834343637343430373337303935353136313500");
    reset();
    EXPECT_EQ(call("RtlLargeIntegerToChar", {li, 2, 64, b}), kSuccess);
    std::string ones;
    for (int i = 0; i < 64; ++i) ones += "31";
    EXPECT_EQ(hex(b, 64), ones);
    EXPECT_EQ(memory.read_u8(b + 64).value(), 0xCCu);
    reset();
    EXPECT_EQ(call("RtlLargeIntegerToChar", {li, 7, 32, b}), kInvalid);

    const GuestAddr u = alloc(16);
    const struct { u32 v, base; u16 max; u32 status; u16 length; } ucases[] = {
        {123, 10, 8, kSuccess, 6}, {123, 10, 7, kOverflow, 0x1111}, {123, 10, 6, kOverflow, 0x1111},
        {0xABCD, 16, 32, kSuccess, 8}, {123, 7, 32, kInvalid, 0x1111}, {0xFFFFFFFFu, 10, 32, kSuccess, 20}};
    for (const auto& c : ucases) {
        reset();
        ASSERT_TRUE(memory.write_u16(u, 0x1111).is_ok());
        ASSERT_TRUE(memory.write_u16(u + 2, c.max).is_ok());
        ASSERT_TRUE((x64() ? memory.write_u64(u + 8, b) : memory.write_u32(u + 4, static_cast<u32>(b))).is_ok());
        EXPECT_EQ(call("RtlIntegerToUnicodeString", {c.v, c.base, u}), c.status);
        EXPECT_EQ(len(u), c.length);
        reset();
        ASSERT_TRUE(memory.write_u16(u, 0x1111).is_ok());
        if (x64()) EXPECT_EQ(call("RtlInt64ToUnicodeString", {c.v, c.base, u}), c.status);
        else EXPECT_EQ(call("RtlInt64ToUnicodeString", {c.v, 0, c.base, u}), c.status);
        EXPECT_EQ(len(u), c.length);
    }
    reset();
    ASSERT_TRUE(memory.write_u16(u + 2, 64).is_ok());
    if (x64()) EXPECT_EQ(call("RtlInt64ToUnicodeString", {0x8000000000000000ull, 10, u}), kSuccess);
    else EXPECT_EQ(call("RtlInt64ToUnicodeString", {0, 0x80000000u, 10, u}), kSuccess);
    EXPECT_EQ(len(u), 38);
    EXPECT_EQ(hex(b, 6), "390032003200");
}

// probe "Validate *".
TEST_P(RtlStringsTest, Validate) {
    const GuestAddr b = alloc(4);
    const struct { u16 l, m; bool buf; u32 status; } cases[] = {
        {6, 8, true, kSuccess}, {7, 8, true, kInvalid}, {8, 6, true, kInvalid}, {0, 0, false, kSuccess},
        {2, 2, false, kInvalid}, {6, 7, true, kInvalid}, {0, 2, false, kInvalid}, {0, 0, true, kSuccess},
        {0xfffe, 0xfffe, true, kSuccess}, {0xffff, 0xffff, true, kInvalid}, {0, 0xffff, true, kInvalid}};
    for (const auto& c : cases) {
        const GuestAddr s = counted(c.l, c.m, c.buf ? b : 0);
        EXPECT_EQ(call("RtlValidateUnicodeString", {0, s}), c.status);
        EXPECT_EQ(call("RtlValidateUnicodeString", {1, s}), kInvalid);
    }
    EXPECT_EQ(call("RtlValidateUnicodeString", {0, 0}), kSuccess);
    EXPECT_EQ(call("RtlValidateUnicodeString", {1, 0}), kInvalid);
}

// probe "Synth*" and detail "DbcsToUN *" / "UToDbcs *": caller CPTABLEINFO.
TEST_P(RtlStringsTest, CustomCodePages) {
    const u32 mb_off = x64() ? 32 : 28, step = ptr();
    auto table = [&](u16 max_char, GuestAddr mb, GuestAddr wc, GuestAddr offsets) {
        const GuestAddr info = alloc(64, 0);
        EXPECT_TRUE(memory.write_u16(info + 2, max_char).is_ok());
        for (auto [i, p] : {std::pair<u32, GuestAddr>{0, mb}, {1, wc}, {3, offsets}}) {
            EXPECT_TRUE((x64() ? memory.write_u64(info + mb_off + i * step, p)
                               : memory.write_u32(info + mb_off + i * step, static_cast<u32>(p))).is_ok());
        }
        return info;
    };
    // SBCS: 0x80..0xFF -> U+0480..U+04FF, unmapped Unicode -> '#'.
    const GuestAddr mb = alloc(512), wc = alloc(65536, '#');
    for (u32 i = 0; i < 256; ++i) {
        const u16 w = static_cast<u16>(i < 0x80 ? i : 0x400 + i);
        ASSERT_TRUE(memory.write_u16(mb + 2 * i, w).is_ok());
        ASSERT_TRUE(memory.write_u8(wc + w, static_cast<u8>(i)).is_ok());
    }
    const GuestAddr sbcs = table(1, mb, wc, 0);
    const GuestAddr out = alloc(32), n = alloc(4);
    EXPECT_EQ(call("RtlCustomCPToUnicodeN", {sbcs, out, 16, n, bytes("a\x80\xff"), 3}), kSuccess);
    EXPECT_EQ(memory.read_u32(n).value(), 6u); EXPECT_EQ(hex(out, 6), "61008004ff04");
    const GuestAddr w = units(u"aҀӿbѡ");
    EXPECT_EQ(call("RtlUnicodeToCustomCPN", {sbcs, out, 16, n, w, 10}), kSuccess);
    EXPECT_EQ(hex(out, 5), "6180ff6223");
    EXPECT_EQ(call("RtlUpcaseUnicodeToCustomCPN", {sbcs, out, 16, n, w, 10}), kSuccess);
    EXPECT_EQ(hex(out, 5), "4180fe4223");
    // DBCS: lead 0x81 (DBCSOffsets[0x81] = 256), trail t -> U+4E00 + t for t >= 0x40.
    const GuestAddr dmb = alloc(512), offs = alloc(1024, 0), dwc = alloc(131072, 0);
    for (u32 i = 0; i < 256; ++i) ASSERT_TRUE(memory.write_u16(dmb + 2 * i, static_cast<u16>(i == 0x81 ? 0 : i)).is_ok());
    ASSERT_TRUE(memory.write_u16(offs + 2 * 0x81, 256).is_ok());
    for (u32 t = 0; t < 256; ++t) ASSERT_TRUE(memory.write_u16(offs + 2 * (256 + t), static_cast<u16>(t >= 0x40 ? 0x4e00 + t : 0x30fb)).is_ok());
    for (u32 i = 0; i < 65536; ++i) ASSERT_TRUE(memory.write_u16(dwc + 2 * i, '?').is_ok());
    for (u32 i = 0; i < 0x80; ++i) ASSERT_TRUE(memory.write_u16(dwc + 2 * i, static_cast<u16>(i)).is_ok());
    for (u32 t = 0x40; t < 256; ++t) ASSERT_TRUE(memory.write_u16(dwc + 2 * (0x4e00 + t), static_cast<u16>(0x8100 | t)).is_ok());
    const GuestAddr dbcs = table(2, dmb, dwc, offs);
    const GuestAddr in = bytes("a\x81\x41\x81\x42");
    EXPECT_EQ(call("RtlCustomCPToUnicodeN", {dbcs, out, 16, n, in, 5}), kSuccess);
    EXPECT_EQ(memory.read_u32(n).value(), 6u); EXPECT_EQ(hex(out, 6), "6100414e424e");
    EXPECT_EQ(call("RtlCustomCPToUnicodeN", {dbcs, out, 16, n, in, 4}), kSuccess);
    EXPECT_EQ(hex(out, 6), "6100414e0000");
    EXPECT_EQ(call("RtlCustomCPToUnicodeN", {dbcs, out, 16, n, bytes("\x81\x10"), 2}), kSuccess);
    EXPECT_EQ(hex(out, 2), "fb30");
    EXPECT_EQ(call("RtlCustomCPToUnicodeN", {dbcs, out, 4, n, in, 5}), kOverflow);
    EXPECT_EQ(memory.read_u32(n).value(), 4u);
    const GuestAddr dw = units(u"a乁乂ሴb");
    EXPECT_EQ(call("RtlUnicodeToCustomCPN", {dbcs, out, 16, n, dw, 10}), kSuccess);
    EXPECT_EQ(memory.read_u32(n).value(), 7u); EXPECT_EQ(hex(out, 7), "61814181423f62");
    EXPECT_EQ(call("RtlUnicodeToCustomCPN", {dbcs, out, 2, n, dw, 10}), kOverflow);
    EXPECT_EQ(memory.read_u32(n).value(), 1u);
    EXPECT_EQ(call("RtlUnicodeToCustomCPN", {dbcs, out, 4, n, dw, 10}), kOverflow);
    EXPECT_EQ(memory.read_u32(n).value(), 3u);
}

struct TextCase { const char* tag; const char* hex; i32 size; u32 ret; u32 mask; };
const TextCase kTextCases[] = {
#include "rtl_is_text_unicode_cases.inc"
};

// Every buffer of the four probes' IsText families (generated table).
TEST_P(RtlStringsTest, IsTextUnicodeMatchesWindows) {
    ASSERT_GT(std::size(kTextCases), 1400u);
    const GuestAddr b = alloc(600), result = alloc(4);
    for (const auto& c : kTextCases) {
        SCOPED_TRACE(c.tag);
        const usize n = std::strlen(c.hex) / 2;
        for (usize i = 0; i < n; ++i) {
            const unsigned v = std::stoul(std::string(c.hex + 2 * i, 2), nullptr, 16);
            ASSERT_TRUE(memory.write_u8(b + i, static_cast<u8>(v)).is_ok());
        }
        ASSERT_TRUE(memory.write_u32(result, 0xFFFF).is_ok());
        EXPECT_EQ(call("RtlIsTextUnicode", {b, static_cast<u32>(c.size), result}), c.ret);
        EXPECT_EQ(memory.read_u32(result).value(), c.mask);
    }
    // Masked requests and a NULL Result (probe "IsText ascii16 ... [bit]").
    const GuestAddr t = units(u"Hello World, this is a test.");
    EXPECT_EQ(call("RtlIsTextUnicode", {t, 56, 0}), 1u);
    ASSERT_TRUE(memory.write_u32(result, 0x0010).is_ok());
    EXPECT_EQ(call("RtlIsTextUnicode", {t, 56, result}), 0u);
    EXPECT_EQ(memory.read_u32(result).value(), 0u);
    ASSERT_TRUE(memory.write_u32(result, 0x1000).is_ok());
    EXPECT_EQ(call("RtlIsTextUnicode", {t, 56, result}), 1u);
    EXPECT_EQ(memory.read_u32(result).value(), 0x1000u);
    ASSERT_TRUE(memory.write_u32(result, 0).is_ok());
    EXPECT_EQ(call("RtlIsTextUnicode", {t, 1, result}), 0u);
    EXPECT_EQ(memory.read_u32(result).value(), 5u);
    EXPECT_EQ(call("RtlIsTextUnicode", {0, 0, 0}), 0u);   // fault 36
    call("RtlIsTextUnicode", {0, 10, 0});                 // fault 18
    EXPECT_TRUE(raised_av());
}

}  // namespace
