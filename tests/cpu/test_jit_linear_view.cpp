// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Direct accesses (direct_access.hpp). Under VITREO_JIT_VIEW=1 translated x64
// code reaches guest memory at the guest address itself, in one instruction,
// and the protection of that mapping is the only check. An access the
// hardware refuses is made some other way, and the site keeps to that way.
//
// Every access form runs on every kind of page and of address that treats it
// differently, with live flags, once on the fresh site and once on the site
// its first fault changed, against the interpreter: registers, flags, vector
// registers, memory, and the exception with its RIP. A store that faults has
// written nothing (Intel SDM Vol. 3A 6.15).

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <unistd.h>

#include "core/cpu/decode/decoder.hpp"
#include "core/cpu/interpreter/interpreter.hpp"
#include "core/cpu/jit/block_cache.hpp"
#include "core/cpu/jit/direct_access.hpp"
#include "core/cpu/jit/jit_code_arena.hpp"
#include "core/cpu/jit/jit_compile_memo.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/jit_context.hpp"
#include "core/cpu/jit/jit_helpers.hpp"
#include "core/cpu/jit/linear_fault.hpp"
#include "core/cpu/jit/stencils.hpp"
#include "core/cpu/seh/seh32.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "jit_dispatch_execute.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::jit_detail;

namespace {

constexpr u8 RAX = static_cast<u8>(RegIndex::RAX);
constexpr u8 RCX = static_cast<u8>(RegIndex::RCX);
constexpr u8 RDX = static_cast<u8>(RegIndex::RDX);
constexpr u8 RBX = static_cast<u8>(RegIndex::RBX);
constexpr u8 RSP = static_cast<u8>(RegIndex::RSP);
constexpr u8 RSI = static_cast<u8>(RegIndex::RSI);

constexpr usize kReservation = usize{1} << 41;
constexpr GuestAddr kCode = kLinearJitViewLow + 0x40000000ull;
constexpr usize kCodeSize = 0x300000;
constexpr GuestAddr kHostPageMask = (GuestAddr{1} << kLinearHostPageShift) - 1;

// The data region, by host page (16 KiB):
//   0, 1, 3, 9  RW
//   2           mixed: guest pages RW, NOACCESS, READONLY, RW
//   4           NOACCESS
//   5, 6        READONLY
//   7           RW, watched for writes
//   8           not mapped
constexpr GuestAddr kData = kLinearJitViewLow + 0x80000000ull;
constexpr GuestAddr kPage = 0x4000;
// Where an executable without relocations lies: a part of the view of its own.
//   0  RW
//   1  mixed: guest pages RW, READONLY, RW, RW
//   2  READONLY
//   3  RW
constexpr GuestAddr kImage = 0x140000000ull;
constexpr GuestAddr kImageEnd = kImage + 4 * kPage;
constexpr GuestAddr kMixed = kData + 2 * kPage;
constexpr GuestAddr kNone = kData + 4 * kPage;
constexpr GuestAddr kReadOnly = kData + 5 * kPage;
constexpr GuestAddr kWatched = kData + 7 * kPage;
constexpr GuestAddr kUnmapped = kData + 8 * kPage;
constexpr usize kDataPages = 10;
// Below the view: the same in one RW and one mixed host page.
constexpr GuestAddr kBelow = 0x70000000ull;
constexpr GuestAddr kBelowMixed = kBelow + kPage;

using Bytes = std::vector<u8>;

struct Form {
    const char* name;
    Bytes code;
    int width;
    /// What the pointer register holds, less the address of the access.
    i64 bias{0};
    u8 pointer{RBX};
    /// RAX starts as the value in memory (a compare that succeeds).
    bool rax_is_memory{false};
};

const std::vector<Form>& forms() {
    static const std::vector<Form> f = {
        {"mov al,[rbx]", {0x8A, 0x03}, 1},
        {"mov ax,[rbx]", {0x66, 0x8B, 0x03}, 2},
        {"mov eax,[rbx]", {0x8B, 0x03}, 4},
        {"mov rax,[rbx]", {0x48, 0x8B, 0x03}, 8},
        {"mov rbx,[rbx]", {0x48, 0x8B, 0x1B}, 8},
        {"movzx eax,byte [rbx]", {0x0F, 0xB6, 0x03}, 1},
        {"movsx rax,word [rbx]", {0x48, 0x0F, 0xBF, 0x03}, 2},
        {"movsxd rax,[rbx]", {0x48, 0x63, 0x03}, 4},
        {"mov rax,[rbx+16]", {0x48, 0x8B, 0x43, 0x10}, 8, -0x10},
        {"mov rax,[rbx-8]", {0x48, 0x8B, 0x43, 0xF8}, 8, 8},
        {"mov eax,[rbx+1230h]", {0x8B, 0x83, 0x30, 0x12, 0x00, 0x00}, 4, -0x1230},
        {"mov rax,[rbx+rsi*8]", {0x48, 0x8B, 0x04, 0xF3}, 8, -0x18},
        {"mov [rbx],al", {0x88, 0x03}, 1},
        {"mov [rbx],ax", {0x66, 0x89, 0x03}, 2},
        {"mov [rbx],eax", {0x89, 0x03}, 4},
        {"mov [rbx],rax", {0x48, 0x89, 0x03}, 8},
        {"mov [rbx],rbx", {0x48, 0x89, 0x1B}, 8},
        {"mov [rbx+16],rax", {0x48, 0x89, 0x43, 0x10}, 8, -0x10},
        {"mov [rbx+1230h],eax", {0x89, 0x83, 0x30, 0x12, 0x00, 0x00}, 4, -0x1230},
        {"mov [rbx+rsi*8],rax", {0x48, 0x89, 0x04, 0xF3}, 8, -0x18},
        {"mov byte [rbx],5Ah", {0xC6, 0x03, 0x5A}, 1},
        {"mov dword [rbx+8],imm", {0xC7, 0x43, 0x08, 0x78, 0x56, 0x34, 0x12}, 4, -8},
        {"mov qword [rbx],0", {0x48, 0xC7, 0x03, 0x00, 0x00, 0x00, 0x00}, 8},
        {"push rax", {0x50}, 8, 8, RSP},
        {"pop rax", {0x58}, 8, 0, RSP},
        {"add rax,[rbx]", {0x48, 0x03, 0x03}, 8},
        {"cmp [rbx],eax", {0x39, 0x03}, 4},
        {"add [rbx],rax", {0x48, 0x01, 0x03}, 8},
        {"add [rbx],eax", {0x01, 0x03}, 4},
        {"sub dword [rbx],1", {0x83, 0x2B, 0x01}, 4},
        {"and [rbx],eax", {0x21, 0x03}, 4},
        {"inc qword [rbx]", {0x48, 0xFF, 0x03}, 8},
        {"add [rbx],al", {0x00, 0x03}, 1},
        {"lock add [rbx],rax", {0xF0, 0x48, 0x01, 0x03}, 8},
        {"lock add [rbx],eax", {0xF0, 0x01, 0x03}, 4},
        {"lock sub [rbx],eax", {0xF0, 0x29, 0x03}, 4},
        {"lock or [rbx],eax", {0xF0, 0x09, 0x03}, 4},
        {"lock and [rbx],rax", {0xF0, 0x48, 0x21, 0x03}, 8},
        {"lock xor [rbx],eax", {0xF0, 0x31, 0x03}, 4},
        {"lock inc dword [rbx]", {0xF0, 0xFF, 0x03}, 4},
        {"lock xadd [rbx],rax", {0xF0, 0x48, 0x0F, 0xC1, 0x03}, 8},
        {"xchg [rbx],rax", {0x48, 0x87, 0x03}, 8},
        {"xchg [rbx],eax", {0x87, 0x03}, 4},
        {"lock cmpxchg [rbx],rsi (differs)", {0xF0, 0x48, 0x0F, 0xB1, 0x33}, 8},
        {"lock cmpxchg [rbx],rsi (equal)", {0xF0, 0x48, 0x0F, 0xB1, 0x33}, 8, 0, RBX, true},
        {"lock cmpxchg [rbx],esi (equal)", {0xF0, 0x0F, 0xB1, 0x33}, 4, 0, RBX, true},
        {"movss xmm1,[rbx]", {0xF3, 0x0F, 0x10, 0x0B}, 4},
        {"movsd xmm1,[rbx]", {0xF2, 0x0F, 0x10, 0x0B}, 8},
        {"movss [rbx],xmm1", {0xF3, 0x0F, 0x11, 0x0B}, 4},
        {"movsd [rbx],xmm1", {0xF2, 0x0F, 0x11, 0x0B}, 8},
        {"movq xmm1,[rbx]", {0xF3, 0x0F, 0x7E, 0x0B}, 8},
        {"movd xmm1,[rbx]", {0x66, 0x0F, 0x6E, 0x0B}, 4},
        {"cvtsi2sd xmm1,dword [rbx]", {0xF2, 0x0F, 0x2A, 0x0B}, 4},
        {"addsd xmm1,[rbx]", {0xF2, 0x0F, 0x58, 0x0B}, 8},
        {"movdqu xmm1,[rbx]", {0xF3, 0x0F, 0x6F, 0x0B}, 16},
        {"movups xmm1,[rbx+16]", {0x0F, 0x10, 0x4B, 0x10}, 16, -0x10},
        {"movups xmm1,[rbx+1238h]", {0x0F, 0x10, 0x8B, 0x38, 0x12, 0x00, 0x00}, 16, -0x1238},
        {"movaps xmm1,[rbx]", {0x0F, 0x28, 0x0B}, 16},
        {"movdqu [rbx],xmm1", {0xF3, 0x0F, 0x7F, 0x0B}, 16},
        {"movups [rbx+16],xmm1", {0x0F, 0x11, 0x4B, 0x10}, 16, -0x10},
        {"movups [rbx+8],xmm1", {0x0F, 0x11, 0x4B, 0x08}, 16, -8},
        {"movaps [rbx],xmm1", {0x0F, 0x29, 0x0B}, 16},
        {"paddd xmm1,[rbx]", {0x66, 0x0F, 0xFE, 0x0B}, 16},
        {"vmovdqu ymm1,[rbx]", {0xC5, 0xFE, 0x6F, 0x0B}, 32},
        {"vmovdqu [rbx],ymm1", {0xC5, 0xFE, 0x7F, 0x0B}, 32},
        {"vmovdqu [rbx+32],ymm1", {0xC5, 0xFE, 0x7F, 0x4B, 0x20}, 32, -0x20},
    };
    return f;
}

struct Target {
    const char* name;
    GuestAddr (*address)(GuestAddr width);
    /// The access can leave one unit of memory for another only if it is
    /// wider than a byte.
    bool crossing{false};
};

const Target kTargets[] = {
    {"uniform page", [](GuestAddr) { return kData + 0x100; }},
    {"uniform page, unaligned", [](GuestAddr) { return kData + 0x201; }},
    {"across 16 bytes", [](GuestAddr w) { return kData + 0x300 - w / 2; }, true},
    {"across 4 KiB", [](GuestAddr w) { return kData + 0x1000 - w / 2; }, true},
    {"across two RW host pages", [](GuestAddr w) { return kData + kPage - w / 2; }, true},
    {"mixed page, RW part", [](GuestAddr) { return kMixed + 0x100; }},
    {"mixed page, NOACCESS part", [](GuestAddr) { return kMixed + 0x1020; }},
    {"mixed page, READONLY part", [](GuestAddr) { return kMixed + 0x2020; }},
    {"mixed page, RW into NOACCESS", [](GuestAddr w) { return kMixed + 0x1000 - w / 2; }, true},
    {"mixed page, READONLY into RW", [](GuestAddr w) { return kMixed + 0x3000 - w / 2; }, true},
    {"mixed page into the next", [](GuestAddr w) { return kMixed + kPage - w / 2; }, true},
    {"RW page into a NOACCESS page", [](GuestAddr w) { return kNone - w / 2; }, true},
    {"NOACCESS page", [](GuestAddr) { return kNone + 0x40; }},
    {"READONLY page", [](GuestAddr) { return kReadOnly + 0x40; }},
    {"READONLY into a watched page", [](GuestAddr w) { return kWatched - w / 2; }, true},
    {"watched page", [](GuestAddr) { return kWatched + 0x1040; }},
    {"watched page into nothing", [](GuestAddr w) { return kUnmapped - w / 2; }, true},
    {"image", [](GuestAddr) { return kImage + 0x100; }},
    {"image, across 16 bytes", [](GuestAddr w) { return kImage + 0x300 - w / 2; }, true},
    {"image, mixed page, RW part", [](GuestAddr) { return kImage + kPage + 0x100; }},
    {"image, mixed page, READONLY part", [](GuestAddr) { return kImage + kPage + 0x1100; }},
    {"image, READONLY page", [](GuestAddr) { return kImage + 2 * kPage + 0x40; }},
    {"over the end of the image", [](GuestAddr w) { return kImageEnd - w / 2; }, true},
    {"behind the image", [](GuestAddr) { return kImageEnd + 0x40; }},
    {"nothing mapped", [](GuestAddr) { return kUnmapped + 0x40; }},
    {"below the view", [](GuestAddr) { return kBelow + 0x80; }},
    {"below the view, across 16 bytes", [](GuestAddr w) { return kBelow + 0x90 - w / 2; }, true},
    {"below the view, mixed page, RW part", [](GuestAddr) { return kBelowMixed + 0x80; }},
    {"below the view, mixed page, READONLY", [](GuestAddr) { return kBelowMixed + 0x1080; }},
    {"null page", [](GuestAddr) { return GuestAddr{0x40}; }},
    {"not canonical", [](GuestAddr) { return GuestAddr{0x00AD000000000040}; }},
};

class JitLinearViewTest : public ::testing::Test {
protected:
    // The suite needs both switches, but must hand the process back exactly
    // as it found it: a ctest rerun runs later suites (JitParity64Test) under
    // these same variables, and unsetting them silently ran those without the
    // JIT view.
    static void SetUpTestSuite() {
        save("VITREO_JIT_LINEAR64", s_prev_linear64);
        save("VITREO_JIT_VIEW", s_prev_view);
        setenv("VITREO_JIT_LINEAR64", "1", 1);
        setenv("VITREO_JIT_VIEW", "1", 1);
        ASSERT_TRUE(install_linear_fault_handler());
    }

    static void TearDownTestSuite() {
        restore("VITREO_JIT_VIEW", s_prev_view);
        restore("VITREO_JIT_LINEAR64", s_prev_linear64);
    }

    static void save(const char* name, std::optional<std::string>& slot) {
        const char* v = std::getenv(name);
        slot = v != nullptr ? std::optional<std::string>(v) : std::nullopt;
    }
    static void restore(const char* name, const std::optional<std::string>& slot) {
        if (slot) setenv(name, slot->c_str(), 1);
        else unsetenv(name);
    }
    static inline std::optional<std::string> s_prev_linear64;
    static inline std::optional<std::string> s_prev_view;

    void SetUp() override {
        // Test cases reuse guest VAs for different bytes.
        JitCompileMemo::clear_compile_memo();
        JitCompileMemo::disable_compile_memo();
        reset_direct_refusals_for_test();
        // A chunk of its own: what ran before may have used up the room for
        // checked variants.
        (void)JitCodeArena::retire_arena_chunks(JitCodeArena::arena_chunk_count(), /*force=*/true);
        m_memory = std::make_unique<GuestMemory>();
        ASSERT_TRUE(m_memory->enable_linear_reservation(kReservation));
        ASSERT_TRUE(m_memory->enable_linear_hardware_protection());
        ASSERT_TRUE(m_memory->enable_linear_jit_view(kImage, kImageEnd));
        ASSERT_TRUE(register_linear_reservation(m_memory->linear_base(), kReservation));
        ASSERT_TRUE(register_linear_jit_view(
            m_memory->linear_jit_view_low(), m_memory->linear_size(),
            m_memory->linear_jit_view_image_low(), m_memory->linear_jit_view_image_high()));
        const auto rw = MemoryProtection::ReadWrite;
        ASSERT_TRUE(m_memory->map_region(kCode, kCodeSize, rw));
        ASSERT_TRUE(m_memory->map_region(kData, 8 * kPage, rw));
        ASSERT_TRUE(m_memory->map_region(kData + 9 * kPage, kPage, rw));
        ASSERT_TRUE(m_memory->map_region(kBelow, 2 * kPage, rw));
        ASSERT_TRUE(m_memory->map_region(kImage, kImageEnd - kImage, rw));
        for (GuestAddr a = kImage; a < kImageEnd; a += 8) {
            ASSERT_TRUE(m_memory->write_u64(a, 0x0101010101010101ull * (a / 8 & 0x7F)));
        }
        protect(kImage + kPage + 0x1000, 0x1000, MemoryProtection::Read);
        protect(kImage + 2 * kPage, kPage, MemoryProtection::Read);
        for (GuestAddr a = 0; a < 8 * kPage; a += 8) {
            ASSERT_TRUE(m_memory->write_u64(kData + a, 0x0101010101010101ull * (a / 8 & 0x7F)));
        }
        for (GuestAddr a = 0; a < 2 * kPage; a += 8) {
            ASSERT_TRUE(m_memory->write_u64(kBelow + a, 0x0101010101010101ull * (a / 8 & 0x7F)));
        }
        protect(kMixed + 0x1000, 0x1000, MemoryProtection::None);
        protect(kMixed + 0x2000, 0x1000, MemoryProtection::Read);
        protect(kNone, kPage, MemoryProtection::None);
        protect(kReadOnly, 2 * kPage, MemoryProtection::Read);
        protect(kBelowMixed + 0x1000, 0x1000, MemoryProtection::Read);
        write_watch::register_region(kWatched, kPage, m_dirty.data(), m_armed.data(),
                                     /*executable=*/false);
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        m_cache = std::make_unique<BlockCache>();
        m_jit->set_block_cache(m_cache.get());
        m_code_at = kCode;
    }

    void TearDown() override {
        // A process gives the view up for good; later suites need it.
        reset_direct_refusals_for_test();
        write_watch::unregister_region(kWatched);
        m_jit.reset();
        if (m_memory) {
            unregister_linear_jit_view();
            unregister_linear_reservation(m_memory->linear_base());
        }
    }

    void protect(GuestAddr at, usize size, MemoryProtection to) {
        ASSERT_TRUE(m_memory->protect_region(at, size, to));
    }

    BasicBlock build(const Bytes& code, GuestAddr at) {
        BasicBlock b;
        b.start_addr = at;
        b.is_64bit = true;
        MemoryByteReader r(code.data(), code.size());
        while (r.remaining() > 0) {
            DecodedInstruction i;
            if (decode_instruction(r, DecodeMode::Mode64, i) != DecodeError::Success) break;
            b.instructions.push_back(i);
        }
        EXPECT_EQ(r.position(), code.size()) << "the test's bytes do not decode";
        b.byte_length = static_cast<u32>(r.position());
        b.instruction_count = static_cast<u32>(b.instructions.size());
        return b;
    }

    // A new address per block, so that each block has fresh sites. The last
    // 512 bytes of each host page stay free (code_tail).
    GuestAddr place(const Bytes& code) {
        m_code_at += 0x40;
        if ((m_code_at & kHostPageMask) >= kPage - 0x240) {
            m_code_at = (m_code_at + kPage) & ~kHostPageMask;
        }
        EXPECT_LT(m_code_at + code.size(), kCode + kCodeSize);
        EXPECT_TRUE(m_memory->write_bytes(m_code_at, code.data(), code.size()));
        return m_code_at;
    }

    /// Data on the host page of the code at @p rip.
    static GuestAddr code_tail(GuestAddr rip) { return (rip & ~kHostPageMask) + kPage - 0x200; }

    struct Compiled {
        GuestAddr rip{0};
        u32 length{0};
        u32 instructions{0};
        CompiledBlock block{};
    };

    // cmp rcx,rdx ; @p access ; setb r8b ; sete r9b ; adc r10,0
    Compiled compile_with_flags(const Bytes& access) {
        Bytes code = {0x48, 0x39, 0xD1};
        code.insert(code.end(), access.begin(), access.end());
        const Bytes flags = {0x41, 0x0F, 0x92, 0xC0, 0x41, 0x0F, 0x94, 0xC1,
                             0x49, 0x83, 0xD2, 0x00};
        code.insert(code.end(), flags.begin(), flags.end());
        return compile(code);
    }

    Compiled compile(const Bytes& code) {
        Compiled c;
        c.rip = place(code);
        const BasicBlock block = build(code, c.rip);
        c.length = block.byte_length;
        c.instructions = block.instruction_count;
        CompiledBlock* const compiled = m_jit->compile(block);
        EXPECT_NE(compiled, nullptr);
        if (compiled != nullptr) c.block = *compiled;
        return c;
    }

    CpuState initial(const Compiled& c, const Form& f, GuestAddr at) {
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = c.rip;
        for (u8 r = 0; r < 16; ++r) cpu.gpr.set64(r, 0x5A5A000000000000ull | (u64{r} << 8));
        cpu.gpr.set64(RAX, 0xF1E2D3C4B5A69788ull);
        cpu.gpr.set64(RCX, 1);  // CMP 1, 2: CF, SF, AF
        cpu.gpr.set64(RDX, 2);
        cpu.gpr.set64(RSI, 3);
        cpu.gpr.set64(f.pointer, at + static_cast<u64>(f.bias));
        if (f.rax_is_memory) {
            u64 value = 0;
            if (m_memory->read_bytes(at, reinterpret_cast<u8*>(&value),
                                     static_cast<usize>(f.width))) {
                cpu.gpr.set64(RAX, value);
            }
        }
        for (u32 v = 0; v < 16; ++v) {
            for (u32 i = 0; i < 16; ++i) {
                cpu.sse.xmm[v].u8_[i] = static_cast<u8>(0x30 + v + i);
                cpu.avx.ymm_high[v].u8_[i] = static_cast<u8>(0x90 + v + i);
            }
        }
        cpu.flags.rflags = 0x202u;
        cpu.jit_iters = 0xFFFFFFFFu;
        return cpu;
    }

    // Every guest page of the data regions and the tail of the code page.
    using Snapshot = std::vector<std::pair<GuestAddr, Bytes>>;
    Snapshot snapshot(const Compiled& c) {
        Snapshot out;
        const auto add = [&](GuestAddr at, usize size) {
            Bytes b(size);
            if (m_memory->read_bytes(at, b.data(), size)) out.emplace_back(at, std::move(b));
        };
        for (GuestAddr a = 0; a < kDataPages * kPage; a += 0x1000) add(kData + a, 0x1000);
        for (GuestAddr a = 0; a < 2 * kPage; a += 0x1000) add(kBelow + a, 0x1000);
        for (GuestAddr a = kImage; a < kImageEnd; a += 0x1000) add(a, 0x1000);
        add(code_tail(c.rip), 0x200);
        return out;
    }
    void put_back(const Snapshot& before) {
        for (const auto& [at, now] : snapshot_of(before)) {
            const auto it = std::find_if(before.begin(), before.end(),
                                         [&](const auto& e) { return e.first == at; });
            if (it->second != now) {
                EXPECT_TRUE(m_memory->write_bytes(at, it->second.data(), it->second.size()));
            }
        }
    }
    Snapshot snapshot_of(const Snapshot& pages) {
        Snapshot out;
        for (const auto& [at, bytes] : pages) {
            Bytes b(bytes.size());
            EXPECT_TRUE(m_memory->read_bytes(at, b.data(), b.size()));
            out.emplace_back(at, std::move(b));
        }
        return out;
    }

    struct Outcome {
        CpuState cpu;
        bool raised{false};
        bool page_fault{false};
        u32 code{0};
        u64 kind{0};
        u64 address{0};
        Snapshot memory;
    };

    // Interpret the block from where @p out stands to its end.
    void interpret_rest(const Compiled& c, Outcome& out) {
        Interpreter interp(out.cpu, *m_memory);
        for (u32 i = 0; i < c.instructions && out.cpu.rip >= c.rip &&
                        out.cpu.rip < c.rip + c.length; ++i) {
            if (interp.step() == ExecResult::Exception) {
                const ExecContext& ctx = interp.context();
                out.raised = true;
                out.page_fault = ctx.exception == CpuException::PageFault;
                out.code = cpu_exception_to_status(ctx.exception);
                out.kind = ctx.exception_error;
                out.address = ctx.exception_addr;
                break;
            }
        }
    }

    Outcome interpret(const Compiled& c, const CpuState& from) {
        Outcome out;
        out.cpu = from;
        interpret_rest(c, out);
        out.cpu.materialize_lazy_flags();
        out.memory = snapshot(c);
        return out;
    }

    // As the dispatcher does: a block may end early, behind any instruction.
    Outcome execute(JitCompiler& jit, const Compiled& c, const CpuState& from) {
        Outcome out;
        out.cpu = from;
        CompiledBlock block = c.block;
        (void)test::execute_like_dispatcher(jit, block, out.cpu);
        if (out.cpu.pending_raise.active &&
            out.cpu.pending_raise.code == CpuState::kPendingReinterpretInstruction) {
            out.cpu.pending_raise.active = false;  // an exchange over code
        }
        if (out.cpu.pending_raise.active) {
            out.raised = true;
            out.code = out.cpu.pending_raise.code;
            out.kind = out.cpu.pending_raise.args[0];
            out.address = out.cpu.pending_raise.args[1];
        } else {
            interpret_rest(c, out);
        }
        out.cpu.materialize_lazy_flags();
        return out;
    }

    static void expect_same(const Outcome& want, const Outcome& got) {
        ASSERT_EQ(got.raised, want.raised);
        if (want.raised) {
            EXPECT_EQ(got.code, want.code);
            if (want.page_fault) {
                EXPECT_EQ(got.kind, want.kind) << "read or write";
                EXPECT_EQ(got.address, want.address);
            }
        }
        EXPECT_EQ(got.cpu.rip, want.cpu.rip);
        for (u8 r = 0; r < 16; ++r) {
            EXPECT_EQ(got.cpu.gpr.get64(r), want.cpu.gpr.get64(r)) << "GPR " << unsigned{r};
        }
        EXPECT_EQ(got.cpu.flags.rflags & 0x8D5u, want.cpu.flags.rflags & 0x8D5u);
        for (u32 v = 0; v < 16; ++v) {
            EXPECT_EQ(std::memcmp(&got.cpu.sse.xmm[v], &want.cpu.sse.xmm[v], 16), 0) << "XMM" << v;
            EXPECT_EQ(std::memcmp(&got.cpu.avx.ymm_high[v], &want.cpu.avx.ymm_high[v], 16), 0)
                << "YMM" << v << " high";
        }
    }

    static void expect_same_memory(const Snapshot& want, const Snapshot& got) {
        ASSERT_EQ(got.size(), want.size());
        for (usize i = 0; i < want.size(); ++i) {
            ASSERT_EQ(got[i].first, want[i].first);
            const auto diff = std::mismatch(want[i].second.begin(), want[i].second.end(),
                                            got[i].second.begin());
            EXPECT_EQ(diff.first, want[i].second.end())
                << "memory differs at 0x" << std::hex
                << want[i].first + static_cast<u64>(diff.first - want[i].second.begin());
        }
    }

    // Runs @p f at @p at twice against the interpreter.
    void check(const Form& f, GuestAddr at_or_tail, bool in_code_page = false) {
        const Compiled c = compile_with_flags(f.code);
        ASSERT_NE(c.block.code, nullptr);
        const GuestAddr at = in_code_page ? code_tail(c.rip) + at_or_tail : at_or_tail;
        const CpuState from = initial(c, f, at);
        const Snapshot before = snapshot(c);
        const Outcome want = interpret(c, from);
        put_back(before);
        for (int run = 0; run < 2; ++run) {
            SCOPED_TRACE(run == 0 ? "fresh site" : "second run");
            const Outcome got = execute(*m_jit, c, from);
            expect_same(want, got);
            expect_same_memory(want.memory, snapshot(c));
            put_back(before);
        }
    }

    static std::vector<u32> hot_words(const CompiledBlock& b) {
        std::vector<u32> w(b.code_size / 4);
        std::memcpy(w.data(), b.code, w.size() * 4);
        return w;
    }
    static std::vector<DirectAccess> direct_accesses(const CompiledBlock& b) {
        std::vector<DirectAccess> out;
        for (const u32 w : hot_words(b)) {
            if (const DirectAccess a = decode_direct_access(w)) out.push_back(a);
        }
        return out;
    }
    static usize check_map_loads(const CompiledBlock& b) {
        const std::vector<u32> w = hot_words(b);
        return static_cast<usize>(std::count_if(w.begin(), w.end(), [](u32 x) {
            return (x & 0xFFE0FFE0u) == (arm64::ldrb_reg(0, 15, 0) & 0xFFE0FFE0u);
        }));
    }

    // The start of a hole of the host's address space above the window.
    static GuestAddr host_hole_above_the_window() {
        mach_vm_address_t at = kReservation;
        for (;;) {
            mach_vm_address_t start = at;
            mach_vm_size_t size = 0;
            natural_t depth = 0;
            vm_region_submap_info_data_64_t info{};
            mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
            if (mach_vm_region_recurse(mach_task_self(), &start, &size, &depth,
                                       reinterpret_cast<vm_region_recurse_info_t>(&info),
                                       &count) != KERN_SUCCESS ||
                start >= at + 0x100000) {
                return at + 0x40000;
            }
            at = start + size;
        }
    }

    std::array<u8, 8> m_dirty{};
    std::array<u8, 8> m_armed{};
    std::unique_ptr<GuestMemory> m_memory;
    std::unique_ptr<JitCompiler> m_jit;
    std::unique_ptr<BlockCache> m_cache;
    GuestAddr m_code_at{kCode};
};

TEST_F(JitLinearViewTest, EveryFormMatchesTheInterpreterEverywhere) {
    for (const Form& f : forms()) {
        for (const Target& t : kTargets) {
            if (t.crossing && f.width == 1) continue;
            SCOPED_TRACE(::testing::Message() << f.name << ": " << t.name);
            check(f, t.address(static_cast<GuestAddr>(f.width)));
            if (HasFatalFailure()) return;
        }
        const GuestAddr hole = host_hole_above_the_window();
        SCOPED_TRACE(::testing::Message() << f.name << ": above the window");
        check(f, hole);
        if (HasFatalFailure()) return;
    }
}

TEST_F(JitLinearViewTest, EveryFormMatchesTheInterpreterOnAPageWithCode) {
    for (const Form& f : forms()) {
        for (const GuestAddr offset : {GuestAddr{0x40}, GuestAddr{0x7D}}) {
            SCOPED_TRACE(::testing::Message() << f.name << " +" << offset);
            check(f, offset, /*in_code_page=*/true);
            if (HasFatalFailure()) return;
        }
    }
}

// Two threads take the first fault of one site together, and go on using it
// while the other may still be in the handler with the word it has fetched.
TEST_F(JitLinearViewTest, TwoThreadsTakeTheFirstFaultTogether) {
    constexpr int kThreads = 2;
    std::array<std::unique_ptr<JitCompiler>, kThreads> jits;
    std::array<std::unique_ptr<BlockCache>, kThreads> caches;
    for (int t = 0; t < kThreads; ++t) {
        jits[t] = std::make_unique<JitCompiler>(*m_memory);
        caches[t] = std::make_unique<BlockCache>();
        jits[t]->set_block_cache(caches[t].get());
    }
    for (const Form& f : forms()) {
        for (const Target& t : kTargets) {
            if (t.crossing && f.width == 1) continue;
            SCOPED_TRACE(::testing::Message() << f.name << ": " << t.name);
            const Compiled c = compile_with_flags(f.code);
            ASSERT_NE(c.block.code, nullptr);
            // Neighbouring slots of one kind of page; a crossing has one.
            const GuestAddr first = t.address(static_cast<GuestAddr>(f.width));
            const auto slot = [&](int thread) {
                return t.crossing ? first : first + static_cast<GuestAddr>(thread) * 0x40;
            };
            const Snapshot before = snapshot(c);
            std::array<Outcome, kThreads> want;
            std::array<CpuState, kThreads> from;
            for (int i = 0; i < kThreads; ++i) {
                from[i] = initial(c, f, slot(i));
                want[i] = interpret(c, from[i]);
                put_back(before);
            }
            // Two read-modify-writes of one place have no single outcome.
            const bool shared_update = t.crossing && !want[0].raised &&
                                       want[0].memory != before;
            std::array<Outcome, kThreads> got;
            std::atomic<int> ready{0};
            std::vector<std::thread> threads;
            for (int i = 0; i < kThreads; ++i) {
                threads.emplace_back([&, i] {
                    ready.fetch_add(1, std::memory_order_acq_rel);
                    while (ready.load(std::memory_order_acquire) < kThreads) {
                    }
                    got[i] = execute(*jits[i], c, from[i]);
                });
            }
            for (std::thread& th : threads) th.join();
            for (int i = 0; i < kThreads; ++i) {
                SCOPED_TRACE(::testing::Message() << "thread " << i);
                if (shared_update) {
                    EXPECT_FALSE(got[i].raised);
                    EXPECT_EQ(got[i].cpu.rip, want[i].cpu.rip);
                } else {
                    expect_same(want[i], got[i]);
                }
            }
            put_back(before);
            if (HasFailure()) return;
        }
    }
}

TEST_F(JitLinearViewTest, ConcurrentFirstFaultsPatchTheSiteOnce) {
    constexpr int kThreads = 8;
    const Compiled c = compile({0x48, 0x89, 0x03});  // mov [rbx],rax
    ASSERT_NE(c.block.code, nullptr);
    std::vector<std::unique_ptr<JitCompiler>> jits;
    for (int t = 0; t < kThreads; ++t) jits.push_back(std::make_unique<JitCompiler>(*m_memory));
    const u64 patches = direct_site_patch_count();
    std::atomic<int> wrong{0};
    std::atomic<int> ready{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            const GuestAddr slot = kMixed + 0x200 + 8 * static_cast<GuestAddr>(t);
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (ready.load(std::memory_order_acquire) < kThreads) {
            }
            for (u64 i = 0; i < 2000; ++i) {
                CpuState cpu;
                cpu.init_long_mode();
                cpu.rip = c.rip;
                cpu.jit_iters = 0xFFFFFFFFu;
                cpu.gpr.set64(RBX, slot);
                cpu.gpr.set64(RAX, (static_cast<u64>(t) << 32) | i);
                CompiledBlock block = c.block;
                if (jits[static_cast<usize>(t)]->execute(block, cpu) != JitExecResult::Continue ||
                    cpu.pending_raise.active ||
                    m_memory->read_u64(slot).value_or(~0ull) != cpu.gpr.get64(RAX)) {
                    wrong.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (std::thread& th : threads) th.join();
    EXPECT_EQ(wrong.load(), 0);
    EXPECT_EQ(direct_site_patch_count(), patches + 1);
}

TEST_F(JitLinearViewTest, AnAccessIsOneWord) {
    struct Case {
        const char* name;
        Bytes code;
        usize words;
        DirectAccess::Kind kind;
        i32 disp;
    };
    using K = DirectAccess::Kind;
    const Case cases[] = {
        {"mov rax,[rbx]", {0x48, 0x8B, 0x03}, 1, K::Load, 0},
        {"mov eax,[rbx+40h]", {0x8B, 0x43, 0x40}, 1, K::Load, 0x40},
        {"mov rax,[rbx-8]", {0x48, 0x8B, 0x43, 0xF8}, 1, K::Load, -8},
        {"mov [rbx+18h],rdx", {0x48, 0x89, 0x53, 0x18}, 1, K::Store, 0x18},
        {"mov [rbx+18h],dl", {0x88, 0x53, 0x18}, 1, K::Store, 0x18},
        {"mov dword [rbx+18h],0", {0xC7, 0x43, 0x18, 0, 0, 0, 0}, 1, K::Store, 0x18},
        {"movdqu xmm1,[rbx]", {0xF3, 0x0F, 0x6F, 0x0B}, 1, K::LoadQ, 0},
        {"vmovdqu ymm1,[rbx]", {0xC5, 0xFE, 0x6F, 0x0B}, 1, K::LoadPair, 0},
        {"lock xadd [rbx],rax", {0xF0, 0x48, 0x0F, 0xC1, 0x03}, 1, K::Atomic, 0},
        {"lock cmpxchg [rbx],rsi", {0xF0, 0x48, 0x0F, 0xB1, 0x33}, 1, K::Cas, 0},
    };
    for (const Case& k : cases) {
        SCOPED_TRACE(k.name);
        const Compiled c = compile(k.code);
        ASSERT_NE(c.block.code, nullptr);
        EXPECT_EQ(check_map_loads(c.block), 0u) << "the check map is still asked";
        const std::vector<DirectAccess> a = direct_accesses(c.block);
        ASSERT_EQ(a.size(), k.words);
        EXPECT_EQ(a[0].kind, k.kind);
        EXPECT_EQ(a[0].disp, k.disp);
    }
}

// A run of fields too far from their object's base for the instruction shares
// the one sum that reaches them.
TEST_F(JitLinearViewTest, FarFieldsShareOneSum) {
    // mov rax,[rbx+1230h] ; mov rcx,[rbx+1238h] ; mov [rbx+1240h],rdx
    const Compiled c = compile({0x48, 0x8B, 0x83, 0x30, 0x12, 0x00, 0x00,
                                0x48, 0x8B, 0x8B, 0x38, 0x12, 0x00, 0x00,
                                0x48, 0x89, 0x93, 0x40, 0x12, 0x00, 0x00});
    ASSERT_NE(c.block.code, nullptr);
    EXPECT_EQ(direct_accesses(c.block).size(), 3u);
    const Form f{"fields", {}, 8, -0x1230};
    for (const GuestAddr at : {kData + 0x100, kMixed + 0x100, kNone + 0x100, kReadOnly + 0x100}) {
        SCOPED_TRACE(::testing::Message() << std::hex << at);
        const CpuState from = initial(c, f, at);
        const Snapshot before = snapshot(c);
        const Outcome want = interpret(c, from);
        put_back(before);
        const Outcome got = execute(*m_jit, c, from);
        expect_same(want, got);
        expect_same_memory(want.memory, snapshot(c));
        put_back(before);
    }
}

TEST_F(JitLinearViewTest, AUniformPageNeverFaults) {
    const u64 patches = direct_site_patch_count();
    for (const Form& f : forms()) {
        SCOPED_TRACE(f.name);
        const Compiled c = compile_with_flags(f.code);
        ASSERT_NE(c.block.code, nullptr);
        const Outcome got = execute(*m_jit, c, initial(c, f, kData + 0x100));
        EXPECT_FALSE(got.raised);
    }
    EXPECT_EQ(direct_site_patch_count(), patches);
}

TEST_F(JitLinearViewTest, AStoreOverATranslationInvalidatesIt) {
    const Bytes victim = {0xB8, 0x11, 0x22, 0x33, 0x44, 0xC3};
    const Bytes stores[] = {
        {0x48, 0x89, 0x03},              // mov [rbx],rax
        {0x48, 0x87, 0x03},              // xchg [rbx],rax
        {0xF3, 0x0F, 0x7F, 0x0B},        // movdqu [rbx],xmm1
        {0x0F, 0x29, 0x0B},              // movaps [rbx],xmm1
        {0xC5, 0xFE, 0x7F, 0x0B},        // vmovdqu [rbx],ymm1
    };
    GuestAddr page = kCode + kCodeSize / 2;
    for (const Bytes& code : stores) {
        SCOPED_TRACE(::testing::PrintToString(code));
        const Compiled c = compile(code);
        ASSERT_NE(c.block.code, nullptr);
        for (int run = 0; run < 2; ++run, page += kPage) {
            ASSERT_TRUE(m_memory->write_bytes(page, victim.data(), victim.size()));
            const BasicBlock v = build(victim, page);
            ASSERT_NE(m_jit->compile(v), nullptr);
            m_cache->insert(v);
            ASSERT_EQ(m_cache->size(), 1u);
            const Form f{"store", {}, 8};
            const Outcome got = execute(*m_jit, c, initial(c, f, page));
            EXPECT_FALSE(got.raised);
            EXPECT_EQ(m_cache->size(), 0u) << "the translation outlived its bytes, run " << run;
            m_cache->clear();
        }
    }
}

TEST_F(JitLinearViewTest, AStoreToAWatchedPageIsReported) {
    for (const Bytes& code : {Bytes{0x48, 0x89, 0x03}, Bytes{0xF0, 0x48, 0x01, 0x03},
                              Bytes{0xF3, 0x0F, 0x7F, 0x0B}, Bytes{0xC5, 0xFE, 0x7F, 0x0B}}) {
        SCOPED_TRACE(::testing::PrintToString(code));
        const Compiled c = compile(code);
        ASSERT_NE(c.block.code, nullptr);
        for (int run = 0; run < 2; ++run) {
            m_dirty.fill(0);
            const Form f{"store", {}, 8};
            const Outcome got = execute(*m_jit, c, initial(c, f, kWatched + 0x2040));
            EXPECT_FALSE(got.raised);
            EXPECT_TRUE(write_watch::test_bit(m_dirty.data(), 2)) << "run " << run;
        }
    }
}

// A page the guest opens and closes again: the variant looks each time.
TEST_F(JitLinearViewTest, AChangedSiteFollowsItsPagesProtection) {
    const Compiled c = compile({0x48, 0x89, 0x03});  // mov [rbx],rax
    ASSERT_NE(c.block.code, nullptr);
    const Form f{"store", {}, 8};
    const GuestAddr at = kNone + 0x80;
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        Outcome got = execute(*m_jit, c, initial(c, f, at));
        ASSERT_TRUE(got.raised);
        EXPECT_EQ(got.code, 0xC0000005u);
        EXPECT_EQ(got.address, at);
        EXPECT_EQ(got.cpu.rip, c.rip);
        protect(kNone, kPage, MemoryProtection::ReadWrite);
        got = execute(*m_jit, c, initial(c, f, at));
        EXPECT_FALSE(got.raised);
        EXPECT_EQ(m_memory->read_u64(at).value_or(0), 0xF1E2D3C4B5A69788ull);
        protect(kNone, kPage, MemoryProtection::None);
    }
}

// An access across 16 bytes is refused in the checked form too: no reason to
// go back to it.
TEST_F(JitLinearViewTest, CrossingAccessesDoNotEndDirectAccess) {
    const Form f{"store", {}, 8};
    for (u32 i = 0; i < 16896; ++i) {
        const Compiled c = compile({0x48, 0x89, 0x03});  // mov [rbx],rax
        ASSERT_NE(c.block.code, nullptr);
        ASSERT_FALSE(execute(*m_jit, c, initial(c, f, kData + 0x10C)).raised);
    }
    EXPECT_FALSE(direct_access_given_up());
}

// A program whose data lies on partly committed pages stops being translated
// for the view; what it already has goes on working. The file it was given then
// says so to its later processes.
TEST_F(JitLinearViewTest, AProgramMostlyRefusedIsNoLongerTranslatedForTheView) {
    const Form f{"store", {}, 8};
    const std::string memo =
        "/tmp/vitreo-view-refused-" + std::to_string(::getpid());
    ASSERT_NE(::access(memo.c_str(), F_OK), 0);
    remember_direct_refusals_in(memo);
    std::vector<Compiled> sites;
    u32 ran = 0;
    while (!direct_access_given_up() && ran < 32768) {
        ASSERT_NE(::access(memo.c_str(), F_OK), 0);
        const Compiled c = compile({0x48, 0x89, 0x03});  // mov [rbx],rax
        ASSERT_NE(c.block.code, nullptr);
        ASSERT_FALSE(execute(*m_jit, c, initial(c, f, kMixed + 0x108)).raised);
        if (ran++ % 2048 == 0) sites.push_back(c);
    }
    remember_direct_refusals_in({});
    ASSERT_TRUE(direct_access_given_up());
    EXPECT_GE(ran, 16384u);
    EXPECT_EQ(::unlink(memo.c_str()), 0);
    const Compiled late = compile({0x48, 0x8B, 0x03});  // mov rax,[rbx]
    ASSERT_NE(late.block.code, nullptr);
    EXPECT_EQ(direct_accesses(late.block).size(), 0u);
    sites.push_back(compile({0x48, 0x89, 0x03}));
    for (const Compiled& c : sites) {
        ASSERT_NE(c.block.code, nullptr);
        for (const GuestAddr at : {kMixed + 0x300, kData + 0x300}) {
            ASSERT_TRUE(m_memory->write_u64(at, 0));
            EXPECT_FALSE(execute(*m_jit, c, initial(c, f, at)).raised);
            EXPECT_EQ(m_memory->read_u64(at).value_or(0), 0xF1E2D3C4B5A69788ull);
        }
    }
}

TEST_F(JitLinearViewTest, ThePatchLogNamesTheInstructionAndTheAddress) {
    char path[] = "/tmp/vitreo-direct-patch-XXXXXX";
    const int fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    close(fd);
    std::optional<std::string> prev_log;
    save("VITREO_JIT_VIEW_PATCH_LOG", prev_log);
    setenv("VITREO_JIT_VIEW_PATCH_LOG", path, 1);
    const Compiled c = compile({0x48, 0x89, 0x03});  // mov [rbx],rax
    ASSERT_NE(c.block.code, nullptr);
    const Form f{"store", {}, 8};
    EXPECT_FALSE(execute(*m_jit, c, initial(c, f, kMixed + 0x108)).raised);
    restore("VITREO_JIT_VIEW_PATCH_LOG", prev_log);
    std::ifstream in(path);
    std::stringstream text;
    text << in.rdbuf();
    unlink(path);
    std::ostringstream want_rip, want_ea;
    want_rip << "rip=0x" << std::hex << c.rip;
    want_ea << "ea=0x" << std::hex << (kMixed + 0x108);
    EXPECT_NE(text.str().find(want_rip.str()), std::string::npos) << text.str();
    EXPECT_NE(text.str().find(want_ea.str()), std::string::npos) << text.str();
}

// What the first refused access of a site costs, and the later ones.
TEST_F(JitLinearViewTest, DISABLED_FirstFaultCost) {
    using Clock = std::chrono::steady_clock;
    constexpr int kSites = 400;
    std::vector<Compiled> blocks;
    for (int i = 0; i < kSites; ++i) blocks.push_back(compile({0x48, 0x89, 0x03}));
    const Form f{"store", {}, 8};
    std::array<std::vector<double>, 3> ns;
    for (const Compiled& c : blocks) {
        const CpuState from = initial(c, f, kMixed + 0x100);
        const CpuState plain = initial(c, f, kData + 0x100);
        for (usize phase = 0; phase < ns.size(); ++phase) {
            CpuState cpu = phase == 0 ? plain : from;  // direct, first fault, variant
            CompiledBlock block = c.block;
            const auto start = Clock::now();
            (void)m_jit->execute(block, cpu);
            ns[phase].push_back(std::chrono::duration<double, std::nano>(Clock::now() - start).count());
        }
    }
    const char* const names[] = {"direct", "first fault", "variant"};
    for (usize phase = 0; phase < ns.size(); ++phase) {
        std::sort(ns[phase].begin(), ns[phase].end());
        std::printf("[direct] %-12s median %.0f ns\n", names[phase], ns[phase][kSites / 2]);
    }
}

}  // namespace
