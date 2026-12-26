// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_oleaut32_record_exports.cpp
/// @brief #36/#37/#38/#41/#44/#45 SAFEARRAY descriptor and record-info
///        exports, #164 QueryPathOfRegTypeLib, #228 VarCyFromDec and #323
///        GetRecordInfoFromTypeInfo against the Windows 11 x64 recording
///        tools/oracle_probe/oleaut32_ordinals_probe.expected.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>

#include "capsule/registry/registry.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/com/oleaut32/oleaut32.hpp"
#include "winapi/com/oleaut32/oleaut32_internal2.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"

#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kEPointer = 0x80004003u;
constexpr u32 kTypeELibNotRegistered = 0x8002801Du;

std::vector<std::string> expected_lines() {
    std::ifstream f(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/oleaut32_ordinals_probe.expected");
    std::vector<std::string> out;
    for (std::string l; std::getline(f, l);) out.push_back(l);
    return out;
}

u64 field(const std::string& line, const std::string& key) {
    const auto p = line.find(" " + key + "=");
    EXPECT_NE(p, std::string::npos) << key << " in " << line;
    if (p == std::string::npos) return 0;
    return std::strtoull(line.c_str() + p + key.size() + 2, nullptr, 16);
}

constexpr GuestAddr kFnQi = 0xA0001;
constexpr GuestAddr kFnAddRef = 0xA0002;
constexpr GuestAddr kFnRelease = 0xA0003;

class OleAut32RecordExportsTest : public ::testing::Test {
protected:
    GuestMemory memory;
    HandleTable handles;
    VirtualMemoryManager vmm{memory};
    HeapManager heap_mgr{vmm, memory, handles};
    ComTaskMemoryManager task_memory{heap_mgr};
    OleAut32Manager mgr;
    cpu::CpuState cpu;
    capsule::Registry registry;
    std::map<GuestAddr, int> addrefs, releases;

    static constexpr GuestAddr kData = 0x10000;
    static constexpr GuestAddr kStack = 0x20000;
    static constexpr GuestAddr kVtbl = 0x10F00;
    static constexpr GuestAddr kOut = 0x10E00;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(kData, 0x20000, MemoryProtection::ReadWrite).is_ok());
        cpu.init_long_mode();
        cpu.gpr.rsp = kStack + 0x800;
        mgr.set_task_memory(&task_memory);
        mgr.set_registry(&registry);
        mgr.set_guest_call([this](GuestAddr fn, const u64* args, usize n, bool) -> u64 {
            if (n == 0) return 0;
            const GuestAddr obj = static_cast<GuestAddr>(args[0]);
            if (fn == kFnAddRef) return ++addrefs[obj];
            if (fn == kFnRelease) return ++releases[obj];
            return 0;
        });
        (void)memory.write_u64(kVtbl, kFnQi);
        (void)memory.write_u64(kVtbl + 8, kFnAddRef);
        (void)memory.write_u64(kVtbl + 16, kFnRelease);
    }

    Marshaler mk(u64 a0 = 0, u64 a1 = 0, u64 a2 = 0, u64 a3 = 0) {
        cpu.gpr.rcx = a0;
        cpu.gpr.rdx = a1;
        cpu.gpr.r8 = a2;
        cpu.gpr.r9 = a3;
        Marshaler m(memory);
        m.attach_cpu(cpu);
        return m;
    }
    u32 ret(Marshaler& m) { return static_cast<u32>(m.cpu()->gpr.rax); }

    u32 alloc_desc_ex(u16 vt, u32 dims, GuestAddr out) {
        auto m = mk(vt, dims, out);
        oleaut32::impl_SafeArrayAllocDescriptorEx(m, mgr);
        return ret(m);
    }
    GuestAddr out_ptr() { return memory.read_u64(kOut).value_or(0); }
};

} // namespace

// ALLOCDESCEX vt=... cDims=2: fFeatures, cbElements and the hidden area.
TEST_F(OleAut32RecordExportsTest, AllocDescriptorExMatchesWindows) {
    const auto lines = expected_lines();
    int checked = 0;
    for (usize i = 0; i + 1 < lines.size(); ++i) {
        const std::string& l = lines[i];
        if (l.rfind("ALLOCDESCEX vt=", 0) != 0 || l.find(" cDims=2 ") == std::string::npos) continue;
        const std::string& d = lines[i + 1];
        const u16 vt = static_cast<u16>(field(l, "vt"));
        (void)memory.write_u64(kOut, 0x1111);
        ASSERT_EQ(alloc_desc_ex(vt, 2, kOut), field(l, "hr")) << l;
        const GuestAddr psa = out_ptr();
        EXPECT_EQ(memory.read_u16(psa).value(), field(d, "cDims")) << d;
        EXPECT_EQ(memory.read_u16(psa + 2).value(), field(d, "fFeatures")) << d;
        EXPECT_EQ(memory.read_u32(psa + 4).value(), field(d, "cbElements")) << d;
        EXPECT_EQ(memory.read_u32(psa + 8).value(), field(d, "cLocks")) << d;
        EXPECT_EQ(memory.read_u64(psa + 16).value(), 0u) << d;  // pvData
        EXPECT_EQ(memory.read_u32(psa - 4).value(), field(d, "hdr[-4]")) << d;
        EXPECT_EQ(memory.read_u32(psa - 8).value(), field(d, "hdr[-8]")) << d;
        EXPECT_EQ(memory.read_u32(psa - 12).value(), field(d, "hdr[-12]")) << d;
        EXPECT_EQ(memory.read_u32(psa - 16).value(), field(d, "hdr[-16]")) << d;
        ++checked;
    }
    EXPECT_EQ(checked, 29);
}

// ALLOCDESCEX vt=3 cDims=0/1/3c/ffff/10000/10000000 and nullout; plain
// SafeArrayAllocDescriptor leaves fFeatures 0.
TEST_F(OleAut32RecordExportsTest, AllocDescriptorDimensionsAndNullOut) {
    for (const auto& [dims, hr] : std::vector<std::pair<u32, u32>>{
             {0, kEInvalidArg}, {1, 0}, {0x3c, 0}, {0xffff, 0}, {0x10000, kEInvalidArg}, {0x10000000, kEInvalidArg}}) {
        (void)memory.write_u64(kOut, 0x1111);
        EXPECT_EQ(alloc_desc_ex(3, dims, kOut), hr) << dims;
        if (hr == 0) {
            EXPECT_EQ(memory.read_u16(out_ptr()).value(), dims);
            EXPECT_EQ(memory.read_u16(out_ptr() + 2).value(), 0x80u);
        } else {
            EXPECT_EQ(out_ptr(), 0x1111u);
        }
    }
    EXPECT_EQ(alloc_desc_ex(3, 1, 0), kEPointer);
    auto m = mk(1, kOut);
    oleaut32::impl_SafeArrayAllocDescriptor(m, mgr);
    EXPECT_EQ(ret(m), 0u);
    EXPECT_EQ(memory.read_u16(out_ptr() + 2).value(), 0u);
    EXPECT_EQ(memory.read_u32(out_ptr() - 4).value(), 0u);
}

// ALLOCDATA: a fresh zeroed block every call, even for 0 bytes; NULL psa.
TEST_F(OleAut32RecordExportsTest, AllocDataAllocatesEveryCall) {
    ASSERT_EQ(alloc_desc_ex(3, 1, kOut), 0u);
    const GuestAddr psa = out_ptr();
    (void)memory.write_u32(psa + 24, 5);
    (void)memory.write_u32(psa + 28, static_cast<u32>(-2));
    auto m = mk(psa);
    oleaut32::impl_SafeArrayAllocData(m, mgr);
    EXPECT_EQ(ret(m), 0u);
    const GuestAddr first = memory.read_u64(psa + 16).value();
    EXPECT_NE(first, 0u);
    EXPECT_EQ(memory.read_u32(psa + 4).value(), 0u);  // cbElements stays 0
    auto again = mk(psa);
    oleaut32::impl_SafeArrayAllocData(again, mgr);
    EXPECT_EQ(ret(again), 0u);
    EXPECT_NE(memory.read_u64(psa + 16).value(), first);  // same_ptr=0
    auto null = mk(0);
    oleaut32::impl_SafeArrayAllocData(null, mgr);
    EXPECT_EQ(ret(null), kEInvalidArg);
}

// SETRECINFO: FADF_RECORD arrays only; the pointer before the descriptor,
// AddRef'd; NULL clears (and releases) it; GetRecordInfo hands it back.
TEST_F(OleAut32RecordExportsTest, SetRecordInfoStoresTheReference) {
    const GuestAddr ri = kData + 0x800;
    (void)memory.write_u64(ri, kVtbl);
    ASSERT_EQ(alloc_desc_ex(36, 1, kOut), 0u);
    const GuestAddr psa = out_ptr();
    EXPECT_EQ(memory.read_u16(psa + 2).value(), 0x20u);
    auto set = mk(psa, ri);
    oleaut32::impl_SafeArraySetRecordInfo(set, mgr);
    EXPECT_EQ(ret(set), 0u);
    EXPECT_EQ(memory.read_u64(psa - 8).value(), ri);
    EXPECT_EQ(addrefs[ri], 1);
    auto get = mk(psa, kOut);
    oleaut32::impl_SafeArrayGetRecordInfo(get, mgr);
    EXPECT_EQ(ret(get), 0u);
    EXPECT_EQ(out_ptr(), ri);
    auto clear = mk(psa, 0);
    oleaut32::impl_SafeArraySetRecordInfo(clear, mgr);
    EXPECT_EQ(ret(clear), 0u);
    EXPECT_EQ(memory.read_u64(psa - 8).value(), 0u);
    EXPECT_EQ(releases[ri], 1);
    auto get_null = mk(psa, kOut);
    oleaut32::impl_SafeArrayGetRecordInfo(get_null, mgr);
    EXPECT_EQ(ret(get_null), 0u);
    EXPECT_EQ(out_ptr(), 0u);
    for (const u16 vt : {u16{3}, u16{12}}) {
        ASSERT_EQ(alloc_desc_ex(vt, 1, kOut), 0u);
        auto bad = mk(out_ptr(), ri);
        oleaut32::impl_SafeArraySetRecordInfo(bad, mgr);
        EXPECT_EQ(ret(bad), kEInvalidArg) << vt;
    }
    auto plain = mk(1, kOut);
    oleaut32::impl_SafeArrayAllocDescriptor(plain, mgr);
    auto bad_plain = mk(out_ptr(), ri);
    oleaut32::impl_SafeArraySetRecordInfo(bad_plain, mgr);
    EXPECT_EQ(ret(bad_plain), kEInvalidArg);
    auto null_psa = mk(0, ri);
    oleaut32::impl_SafeArraySetRecordInfo(null_psa, mgr);
    EXPECT_EQ(ret(null_psa), kEInvalidArg);
}

// Every VARCYFROMDEC line: hr, and cy when it succeeded.
TEST_F(OleAut32RecordExportsTest, VarCyFromDecMatchesWindows) {
    int checked = 0;
    for (const auto& l : expected_lines()) {
        if (l.rfind("VARCYFROMDEC ", 0) != 0) continue;
        u8 scale = 0, sign = 0;
        u32 hi = 0;
        u64 lo = 7;
        if (l.find("wReserved") == std::string::npos) {
            scale = static_cast<u8>(field(l, "scale"));
            sign = static_cast<u8>(field(l, "sign"));
            hi = static_cast<u32>(field(l, "hi"));
            lo = field(l, "lo");
        }
        i64 cy = 0x5a5a5a5a5a5a5a5all;
        EXPECT_EQ(oleaut32::var_cy_from_dec(scale, sign, hi, lo, cy), field(l, "hr")) << l;
        EXPECT_EQ(static_cast<u64>(cy), field(l, "cy")) << l;
        ++checked;
    }
    EXPECT_EQ(checked, 24);
}

// QUERYPATH: stdole2's registration on Windows (TypeLib\{00020430-...}
// 2.0\0\win32|win64 = System32\stdole2.tlb, 1.0\0\win32 = stdole32.tlb), and
// the recorded version / LCID matching against it.
TEST_F(OleAut32RecordExportsTest, QueryPathOfRegTypeLibMatchesWindows) {
    const std::wstring lib = L"TypeLib\\{00020430-0000-0000-C000-000000000046}";
    auto put = [&](const std::wstring& key, const std::wstring& path) {
        auto h = registry.open_key(capsule::HKEY_CLASSES_ROOT, key, true);
        ASSERT_TRUE(h.is_ok());
        ASSERT_TRUE(registry.set_value(h.value(), L"", capsule::RegValue{capsule::RegType::Sz, path}).is_ok());
        registry.close_key(h.value());
    };
    put(lib + L"\\2.0\\0\\win32", L"C:\\Windows\\System32\\stdole2.tlb");
    put(lib + L"\\2.0\\0\\win64", L"C:\\Windows\\System32\\stdole2.tlb");
    put(lib + L"\\1.0\\0\\win32", L"C:\\Windows\\System32\\stdole32.tlb");
    // IID_StdOle {00020430-0000-0000-C000-000000000046} / IID_IDispatch.
    const GuestAddr stdole = kData + 0x900, idisp = kData + 0x920;
    const u8 g1[16] = {0x30, 0x04, 0x02, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    const u8 g2[16] = {0x00, 0x04, 0x02, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    ASSERT_TRUE(memory.write_bytes(stdole, g1, 16).is_ok());
    ASSERT_TRUE(memory.write_bytes(idisp, g2, 16).is_ok());
    const std::map<std::string, std::tuple<GuestAddr, u16, u16, u32>> cases{
        {"stdole2_2.0_lcid0", {stdole, 2, 0, 0}}, {"stdole2_2.0_lcid409", {stdole, 2, 0, 0x409}},
        {"stdole2_2.0_lcid407", {stdole, 2, 0, 0x407}}, {"stdole2_2.1", {stdole, 2, 1, 0}},
        {"stdole2_1.0", {stdole, 1, 0, 0}}, {"stdole2_3.0", {stdole, 3, 0, 0}},
        {"stdole2_ffff.ffff", {stdole, 0xffff, 0xffff, 0}}, {"stdole2_0.0", {stdole, 0, 0, 0}},
        {"IID_IDispatch_as_libid", {idisp, 2, 0, 0}},
    };
    int checked = 0;
    for (const auto& l : expected_lines()) {
        if (l.rfind("QUERYPATH ", 0) != 0) continue;
        const std::string name = l.substr(10, l.find(' ', 10) - 10);
        if (name == "nullout") {
            (void)memory.write_u64(cpu.gpr.rsp + 0x28, 0);  // fifth argument
            auto m = mk(stdole, 2, 0, 0);
            EXPECT_EQ(mgr.query_path_of_reg_type_lib(m), field(l, "hr"));
            ++checked;
            continue;
        }
        const auto [g, maj, min, lcid] = cases.at(name);
        (void)memory.write_u64(kOut, 0x1111);
        (void)memory.write_u64(cpu.gpr.rsp + 0x28, kOut);  // fifth argument
        auto m = mk(g, maj, min, lcid);
        const u32 hr = mgr.query_path_of_reg_type_lib(m);
        EXPECT_EQ(hr, field(l, "hr")) << l;
        if (hr == 0) {
            const GuestAddr b = out_ptr();
            const u32 bytes = memory.read_u32(b - 4).value();
            EXPECT_EQ(bytes, field(l, "bytelen")) << l;
            std::string hex;
            for (u32 i = 0; i < bytes / 2; ++i) {
                char t[8];
                std::snprintf(t, sizeof(t), "%04x", memory.read_u16(b + i * 2).value());
                hex += t;
            }
            EXPECT_EQ(hex, l.substr(l.rfind(' ') + 1)) << l;
        } else {
            EXPECT_EQ(out_ptr(), field(l, "out")) << l;
        }
        ++checked;
    }
    EXPECT_EQ(checked, 10);
}

// GETRECINFO null_ti / null_out: E_INVALIDARG, the out pointer untouched.
TEST_F(OleAut32RecordExportsTest, GetRecordInfoFromTypeInfoNullArguments) {
    (void)memory.write_u64(kOut, 0x1111);
    auto m = mk(0, kOut);
    oleaut32::impl_GetRecordInfoFromTypeInfo(m, mgr);
    EXPECT_EQ(ret(m), kEInvalidArg);
    EXPECT_EQ(out_ptr(), 0x1111u);
    auto n = mk(kData + 0x800, 0);
    oleaut32::impl_GetRecordInfoFromTypeInfo(n, mgr);
    EXPECT_EQ(ret(n), kEInvalidArg);
}
