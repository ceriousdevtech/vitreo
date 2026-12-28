// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_bad_pointer.cpp
/// @brief IsBadReadPtr and its family, and QueryWorkingSetEx, replayed against
///        what is_bad_ptr_probe and query_working_set_ex_probe printed on
///        Windows (x86 and x64).

#include "../advapi32/advapi_thunk_harness.hpp"

#include "capsule/vfs/vfs.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"

#include <algorithm>
#include <string>
#include <unistd.h>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

constexpr GuestAddr kData = advapi_test::kData;
constexpr u32 kPage = 0x1000;
constexpr u32 kReserve = 0x2000, kCommit = 0x1000, kRelease = 0x8000;

class PointerChecks : public advapi_test::AdvapiThunkHarness {
protected:
    capsule::Vfs vfs;
    Kernel32ExtManager k32{memory, vfs};
    std::vector<std::string> printed;

    void SetUp() override {
        AdvapiThunkHarness::SetUp();
        k32.set_handle_table(&handles);
        k32.set_virtual_memory_manager(&vmm);
        exports = create_kernel32_ext_thunks(k32);
    }

    GuestAddr pages(u32 second) {
        const GuestAddr p = vmm.virtual_alloc(0, kPage * 2, kReserve, PAGE_READWRITE);
        EXPECT_EQ(vmm.virtual_alloc(p, kPage, kCommit, PAGE_READWRITE), p);
        const std::vector<Byte> a(kPage, 'a'), b(kPage, 'b');
        EXPECT_TRUE(memory.write_bytes(p, a.data(), a.size()).is_ok());
        if (second != 0) {
            EXPECT_EQ(vmm.virtual_alloc(p + kPage, kPage, kCommit, PAGE_READWRITE), p + kPage);
            EXPECT_TRUE(memory.write_bytes(p + kPage, b.data(), b.size()).is_ok());
            u32 old = 0;
            EXPECT_TRUE(vmm.virtual_protect(p + kPage, kPage, second, &old));
        }
        return p;
    }
    u32 protection(GuestAddr at) {
        VirtualAllocationQuery info{};
        return vmm.virtual_query(at, info) && info.state == kCommit ? info.protect : 0;
    }
    void row(const std::string& function, const char* what, GuestAddr at, u64 size) {
        set_last_error(0x1234);
        const u64 bad = call(function.c_str(), {at, size});
        std::string line = function + " " + what + " = " + std::to_string(static_cast<u32>(bad));
        if (get_last_error() != 0x1234) line += " gle " + std::to_string(get_last_error());
        printed.push_back(line);
    }
};

TEST_P(PointerChecks, AnswerWhatWindowsAnswers) {
    static const struct { const char* name; u32 protect; } kinds[] = {
        {"RESERVED", 0}, {"NOACCESS", PAGE_NOACCESS}, {"READONLY", PAGE_READONLY},
        {"READWRITE", PAGE_READWRITE}, {"EXECUTE", PAGE_EXECUTE}, {"EXECUTE_READ", PAGE_EXECUTE_READ},
        {"EXECUTE_READWRITE", PAGE_EXECUTE_READWRITE}, {"GUARD", PAGE_READWRITE | PAGE_GUARD},
        {"GUARD_READONLY", PAGE_READONLY | PAGE_GUARD}};
    static const std::string names[] = {"IsBadReadPtr", "IsBadWritePtr", "IsBadHugeReadPtr",
                                        "IsBadHugeWritePtr", "IsBadCodePtr", "IsBadStringPtrA",
                                        "IsBadStringPtrW"};
    for (const auto& kind : kinds) {
        printed.push_back(std::string("== second page ") + kind.name);
        for (int f = 0; f < 7; ++f) {
            GuestAddr p = pages(kind.protect), q = p + kPage;
            const u32 before = protection(q);
            row(names[f], "in", q, 1);
            if (protection(q) != before) {
                char text[64];
                std::snprintf(text, sizeof text, "  protection %x -> %x", before, protection(q));
                printed.push_back(text);
            }
            if (f == 0 || f == 1 || f == 5) row(names[f], "in, again", q, 1);
            EXPECT_TRUE(vmm.virtual_free(p, 0, kRelease));
            p = pages(kind.protect);
            q = p + kPage;
            if (f == 0 || f == 1) {
                row(names[f], "up to", p, kPage);
                row(names[f], "across", q - 1, 2);
            } else if (f >= 5) {
                const u32 unit = f == 5 ? 1 : 2;
                row(names[f], "up to", p, kPage / unit);
                row(names[f], "across", p, kPage / unit + 1);
            }
            EXPECT_TRUE(vmm.virtual_free(p, 0, kRelease));
        }
    }
    printed.push_back("== ranges");
    const GuestAddr p = pages(PAGE_NOACCESS), q = p + kPage;
    const u64 all = is64 ? ~u64{0} : u64{0xFFFFFFFF};
    row("IsBadReadPtr", "NULL 0", 0, 0);
    row("IsBadReadPtr", "NULL 1", 0, 1);
    row("IsBadWritePtr", "NULL 0", 0, 0);
    row("IsBadWritePtr", "NULL 1", 0, 1);
    row("IsBadCodePtr", "NULL", 0, 0);
    row("IsBadStringPtrA", "NULL 0", 0, 0);
    row("IsBadStringPtrA", "NULL 1", 0, 1);
    row("IsBadStringPtrW", "NULL 0", 0, 0);
    row("IsBadStringPtrW", "NULL 1", 0, 1);
    row("IsBadReadPtr", "bad page 0", q, 0);
    row("IsBadWritePtr", "bad page 0", q, 0);
    row("IsBadStringPtrA", "bad page 0", q, 0);
    row("IsBadReadPtr", "past the end of the address space", p, all);
    row("IsBadWritePtr", "past the end of the address space", p, all);
    row("IsBadReadPtr", "-1 1", all, 1);
    row("IsBadReadPtr", "0x10 1", 0x10, 1);
    ASSERT_TRUE(memory.write_u8(q - 1, 0).is_ok());
    row("IsBadStringPtrA", "ends before the bad page", p, kPage + 100);
    row("IsBadStringPtrA", "ends before the bad page, no limit", p, all);
    ASSERT_TRUE(memory.write_u8(q - 1, 'a').is_ok());
    row("IsBadStringPtrA", "runs into the bad page, no limit", p, all);
    ASSERT_TRUE(memory.write_u16(q - 2, 0).is_ok());
    row("IsBadStringPtrW", "ends before the bad page", p, kPage);
    row("IsBadStringPtrW", "ends before the bad page, no limit", p, all);
    ASSERT_TRUE(memory.write_u16(q - 2, 0x6161).is_ok());
    row("IsBadStringPtrW", "runs into the bad page, no limit", p, all);
    row("IsBadStringPtrW", "half a character in the bad page", q - 1, 1);
    // The probe's own code: a page to read and execute.
    const GuestAddr code = vmm.virtual_alloc(0, kPage, kReserve | kCommit, PAGE_EXECUTE_READ);
    row("IsBadReadPtr", "main", code, 1);
    row("IsBadWritePtr", "main", code, 1);
    row("IsBadCodePtr", "main", code, 0);

    const auto want = advapi_test::read_expected(expected_file("is_bad_ptr_probe").c_str());
    ASSERT_GT(want.size(), 150u);
    ASSERT_EQ(printed.size(), want.size());
    for (usize i = 0; i < want.size(); ++i) EXPECT_EQ(printed[i], want[i]) << "line " << i + 1;
}

/// The attribute word, printed as the probe does.
std::string attributes(const std::string& tag, u64 ok, u64 flags) {
    char text[200];
    std::snprintf(text, sizeof text,
                  "%s: ok=%d gle=%x same=1 valid=%d share=%d prot=%03x shared=%d large=%d bad=%d node=%d",
                  tag.c_str(), static_cast<int>(ok), get_last_error(), static_cast<int>(flags & 1),
                  static_cast<int>(flags >> 1 & 7), static_cast<int>(flags >> 4 & 0x7FF),
                  static_cast<int>(flags >> 15 & 1), static_cast<int>(flags >> 22 & 1),
                  static_cast<int>(flags >> 31 & 1), static_cast<int>(flags >> 16 & 0x3F));
    return text;
}

TEST_P(PointerChecks, WorkingSetExDescribesEachAddress) {
    const auto want = advapi_test::read_expected(expected_file("query_working_set_ex_probe").c_str());
    ASSERT_GT(want.size(), 50u);
    const auto expect = [&](const std::string& line) {
        EXPECT_NE(std::find(want.begin(), want.end(), line), want.end()) << line;
    };
    const u32 ptr = is64 ? 8 : 4;
    const u64 self = is64 ? ~u64{0} : u64{0xFFFFFFFF};
    const auto page = [&](const std::string& tag, GuestAddr at) {
        write_ptr(kData, at);
        write_ptr(kData + ptr, ~u64{0});
        set_last_error(0xDEAD);
        const u64 ok = call("K32QueryWorkingSetEx", {self, kData, 2 * ptr});
        EXPECT_EQ(read_ptr(kData), at);
        expect(attributes(tag, ok, read_ptr(kData + ptr)));
    };
    static const struct { const char* name; u32 protect; } kinds[] = {
        {"readonly", PAGE_READONLY}, {"readwrite", PAGE_READWRITE}, {"execute", PAGE_EXECUTE},
        {"execute_read", PAGE_EXECUTE_READ},
        {"execute_readwrite", PAGE_EXECUTE_READWRITE}};
    for (const auto& kind : kinds) {
        const GuestAddr p = vmm.virtual_alloc(0, kPage, kReserve | kCommit, PAGE_READWRITE);
        ASSERT_TRUE(memory.write_u8(p, 1).is_ok());
        u32 old = 0;
        ASSERT_TRUE(vmm.virtual_protect(p, kPage, kind.protect, &old));
        page(std::string("private[") + kind.name + "]/touched", p);
        page(std::string("private[") + kind.name + "]/touched+123", p + 123);
    }
    const GuestAddr reserved = vmm.virtual_alloc(0, 0x10000, kReserve, PAGE_NOACCESS);
    page("reserved", reserved);
    ASSERT_TRUE(vmm.virtual_free(reserved, 0, kRelease));
    page("free", reserved);
    page("null", 0);

    const auto answer = [&](const char* tag, u64 process, GuestAddr pv, u64 cb) {
        set_last_error(0xDEAD);
        const u64 ok = call("K32QueryWorkingSetEx", {process, pv, cb});
        expect(std::string(tag) + ": ok=" + std::to_string(ok) + " gle=" + std::to_string(get_last_error()));
    };
    answer("cb-zero", self, kData, 0);
    answer("cb-short", self, kData, 2 * ptr - 1);
    answer("cb-odd", self, kData, 2 * ptr + 1);
    answer("pv-null", self, 0, 2 * ptr);
    answer("pv-null-zero", self, 0, 0);
    answer("pv-bad", self, 0x1000, 2 * ptr);
    answer("process-null", 0, kData, 2 * ptr);
    answer("process-bad", 0x7FF0, kData, 2 * ptr);
    answer("process-bad+cb-zero", 0x7FF0, kData, 0);
    ipc::ProcessObject process;
    process.pid = ::getpid();
    answer("process-limited", handles.allocate(HandleType::Process, &process, 0, 0x1000), kData, 2 * ptr);
    answer("process-vm-read", handles.allocate(HandleType::Process, &process, 0, 0x0010), kData, 2 * ptr);
    answer("process-query", handles.allocate(HandleType::Process, &process, 0, 0x0400), kData, 2 * ptr);
}

INSTANTIATE_TEST_SUITE_P(BothBitnesses, PointerChecks, ::testing::Values(true, false),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
