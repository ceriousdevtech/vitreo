// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// A 32-bit guest's accesses through its JIT view
// (jit_memory_emit_direct32.cpp): one instruction off a register that holds
// the view's base plus a guest register, shared by the accesses near it. An
// access the view refuses is made some other way, and the site keeps to it.
//
// Random programs of the forms that take that way run in both tiers against
// the interpreter, twice each (the second time on the sites the first run
// changed): registers, flags, vector registers, memory, and the exception with
// its RIP. Their pointers start at every edge there is: across 16 bytes, across
// pages, onto translated code, onto a watched page, off the end of a region, at
// both ends of the 4 GiB, and nowhere.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "core/cpu/decode/decoder.hpp"
#include "core/cpu/interpreter/interpreter.hpp"
#include "core/cpu/jit/block_cache.hpp"
#include "core/cpu/jit/direct_access.hpp"
#include "core/cpu/jit/jit_code_arena.hpp"
#include "core/cpu/jit/jit_compile_memo.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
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

using Bytes = std::vector<u8>;

constexpr u8 EAX = 0, ECX = 1, EDX = 2, EBX = 3, ESP = 4, EBP = 5, ESI = 6, EDI = 7;

constexpr usize kReservation = usize{4} << 30;
constexpr GuestAddr kPage = 0x4000;  // a host page
constexpr GuestAddr kLow = 0x10000;  // the first page there can be
constexpr GuestAddr kCode = 0x01000000;
constexpr usize kCodeSize = 0x800000;
constexpr GuestAddr kProgram = 0x08000000;  // the random programs, one at a time
constexpr GuestAddr kData = 0x20000000;
constexpr usize kDataPages = 3;
constexpr GuestAddr kWatched = kData + 2 * kPage;
constexpr GuestAddr kEnd = kData + kDataPages * kPage;  // nothing from here on
constexpr GuestAddr kStack = 0x30000000;
constexpr usize kStackSize = 2 * kPage;
constexpr GuestAddr kHigh = 0xFFFF0000;  // the last pages of the 4 GiB
constexpr usize kHighSize = 0x10000;

enum class Tier { First, Optimizing };

class JitLinear32ViewTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        save("VITREO_JIT_LINEAR", s_prev_linear);
        save("VITREO_JIT_VIEW", s_prev_view);
        setenv("VITREO_JIT_LINEAR", "1", 1);
        setenv("VITREO_JIT_VIEW", "1", 1);
        ASSERT_TRUE(install_linear_fault_handler());
    }
    static void TearDownTestSuite() {
        restore("VITREO_JIT_VIEW", s_prev_view);
        restore("VITREO_JIT_LINEAR", s_prev_linear);
    }
    static void save(const char* name, std::optional<std::string>& slot) {
        const char* v = std::getenv(name);
        slot = v != nullptr ? std::optional<std::string>(v) : std::nullopt;
    }
    static void restore(const char* name, const std::optional<std::string>& slot) {
        if (slot) setenv(name, slot->c_str(), 1);
        else unsetenv(name);
    }
    static inline std::optional<std::string> s_prev_linear;
    static inline std::optional<std::string> s_prev_view;

    void SetUp() override {
        JitCompileMemo::clear_compile_memo();
        JitCompileMemo::disable_compile_memo();
        reset_direct_refusals_for_test();
        // Room for checked variants, whatever ran before.
        (void)JitCodeArena::retire_arena_chunks(JitCodeArena::arena_chunk_count(), /*force=*/true);
        m_memory = std::make_unique<GuestMemory>();
        ASSERT_TRUE(m_memory->enable_linear_reservation(kReservation));
        ASSERT_TRUE(m_memory->enable_linear32_jit_view());
        ASSERT_TRUE(register_linear_reservation(m_memory->linear_base(), kReservation));
        ASSERT_TRUE(register_linear32_jit_view(m_memory->linear_jit_view_base()));
        const auto rw = MemoryProtection::ReadWrite;
        ASSERT_TRUE(m_memory->map_region(kLow, kPage, rw));
        ASSERT_TRUE(m_memory->map_region(kCode, kCodeSize, rw));
        ASSERT_TRUE(m_memory->map_region(kData, kDataPages * kPage, rw));
        ASSERT_TRUE(m_memory->map_region(kStack, kStackSize, rw));
        ASSERT_TRUE(m_memory->map_region(kHigh, kHighSize, rw));
        write_watch::register_region(kWatched, kPage, m_dirty.data(), m_armed.data(),
                                     /*executable=*/false);
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        m_cache = std::make_unique<BlockCache>();
        m_jit->set_block_cache(m_cache.get());
    }

    void TearDown() override {
        JitCompiler::set_ir_tier_threshold_for_test(-1);
        reset_direct_refusals_for_test();
        write_watch::unregister_region(kWatched);
        m_jit.reset();
        if (m_memory) {
            unregister_linear_jit_view();
            unregister_linear_reservation(m_memory->linear_base());
        }
    }

    static void use(Tier tier) {
        JitCompiler::set_ir_tier_threshold_for_test(tier == Tier::First ? 1'000'000 : 0);
    }

    struct Compiled {
        GuestAddr rip{0};
        u32 length{0};
        u32 instructions{0};
        CompiledBlock block{};
    };

    static BasicBlock build(const Bytes& code, GuestAddr at) {
        BasicBlock b;
        b.start_addr = at;
        MemoryByteReader r(code.data(), code.size());
        while (r.remaining() > 0) {
            DecodedInstruction i;
            if (decode_instruction(r, DecodeMode::Mode32, i) != DecodeError::Success) break;
            b.instructions.push_back(i);
        }
        EXPECT_EQ(r.position(), code.size()) << "the test's bytes do not decode";
        b.byte_length = static_cast<u32>(r.position());
        b.instruction_count = static_cast<u32>(b.instructions.size());
        return b;
    }

    // Each block at an address of its own.
    Compiled compile(const Bytes& code) {
        const GuestAddr at = m_code_at;
        m_code_at += (code.size() + 63) & ~usize{63};
        EXPECT_LT(m_code_at, kCode + kCodeSize / 2);
        return compile(code, at);
    }
    Compiled compile(const Bytes& code, GuestAddr at) {
        Compiled c;
        c.rip = at;
        EXPECT_TRUE(m_memory->write_bytes(c.rip, code.data(), code.size()));
        const BasicBlock block = build(code, c.rip);
        c.length = block.byte_length;
        c.instructions = block.instruction_count;
        CompiledBlock* const compiled = m_jit->compile(block);
        if (compiled != nullptr) c.block = *compiled;
        return c;
    }

    static CpuState initial(GuestAddr rip) {
        CpuState cpu;
        cpu.init_protected_mode();
        cpu.rip = rip;
        for (u8 r = 0; r < 8; ++r) cpu.gpr.set32(r, 0x5A5A0000u | (u32{r} << 8));
        cpu.gpr.set32(ESP, static_cast<u32>(kStack + kPage));
        for (u32 v = 0; v < 8; ++v) {
            for (u32 i = 0; i < 16; ++i) cpu.sse.xmm[v].u8_[i] = static_cast<u8>(0x30 + 16 * v + i);
        }
        cpu.flags.rflags = 0x202u;
        cpu.jit_iters = 0xFFFFFFFFu;
        return cpu;
    }

    using Snapshot = std::vector<std::pair<GuestAddr, Bytes>>;
    /// What a program can reach: the data, and with @p rip the two host pages it
    /// lies at the start of.
    Snapshot snapshot(GuestAddr rip) {
        Snapshot out;
        const auto add = [&](GuestAddr at, usize size) {
            Bytes b(size);
            EXPECT_TRUE(m_memory->read_bytes(at, b.data(), size));
            out.emplace_back(at, std::move(b));
        };
        add(kLow, kPage);
        add(kData, kDataPages * kPage);
        add(kStack, kStackSize);
        add(kHigh, kHighSize);
        if (rip >= kProgram) add(rip + 0x100, 2 * kPage - 0x100);
        return out;
    }
    void put(const Snapshot& s) {
        for (const auto& [at, bytes] : s) {
            EXPECT_TRUE(m_memory->write_bytes(at, bytes.data(), bytes.size()));
        }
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
        out.memory = snapshot(c.rip);
        return out;
    }
    Outcome execute(const Compiled& c, const CpuState& from) {
        Outcome out;
        out.cpu = from;
        CompiledBlock block = c.block;
        (void)test::execute_like_dispatcher(*m_jit, block, out.cpu);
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
        out.memory = snapshot(c.rip);
        return out;
    }

    /// Empty when both came to the same.
    static std::string difference(const Outcome& want, const Outcome& got) {
        std::ostringstream s;
        s << std::hex;
        if (want.raised != got.raised) {
            s << (got.raised ? "raised " : "did not raise ") << (got.raised ? got.code : want.code)
              << " at " << (got.raised ? got.address : want.address) << "; ";
        } else if (want.raised) {
            if (want.code != got.code) s << "code " << got.code << " for " << want.code << "; ";
            if (want.page_fault && (want.kind != got.kind || want.address != got.address)) {
                s << "fault " << got.kind << "@" << got.address << " for " << want.kind << "@"
                  << want.address << "; ";
            }
        }
        if (want.cpu.rip != got.cpu.rip) {
            s << "rip " << got.cpu.rip << " for " << want.cpu.rip << "; ";
        }
        for (u8 r = 0; r < 8; ++r) {
            if (want.cpu.gpr.get32(r) != got.cpu.gpr.get32(r)) {
                s << "r" << unsigned{r} << " " << got.cpu.gpr.get32(r) << " for "
                  << want.cpu.gpr.get32(r) << "; ";
            }
        }
        // Not in a fault's context: a 32-bit block does not keep the record of
        // flags that the faulting instruction would have replaced.
        if (!want.raised && ((want.cpu.flags.rflags ^ got.cpu.flags.rflags) & 0x8D5u) != 0) {
            s << "flags " << (got.cpu.flags.rflags & 0x8D5u) << " for "
              << (want.cpu.flags.rflags & 0x8D5u) << "; ";
        }
        for (u32 v = 0; v < 8; ++v) {
            if (std::memcmp(&got.cpu.sse.xmm[v], &want.cpu.sse.xmm[v], 16) != 0) {
                s << "xmm" << v << "; ";
            }
        }
        for (usize i = 0; i < want.memory.size() && i < got.memory.size(); ++i) {
            const Bytes& a = want.memory[i].second;
            const Bytes& b = got.memory[i].second;
            const auto diff = std::mismatch(a.begin(), a.end(), b.begin());
            if (diff.first != a.end()) {
                s << "memory at "
                  << want.memory[i].first + static_cast<u64>(diff.first - a.begin()) << ": "
                  << unsigned{*diff.second} << " for " << unsigned{*diff.first} << "; ";
            }
        }
        return s.str();
    }

    static std::vector<u32> words(const CompiledBlock& b) {
        std::vector<u32> w(b.code_size / 4);
        std::memcpy(w.data(), b.code, w.size() * 4);
        return w;
    }
    /// The accesses in the program's part of a block, in order: those whose
    /// base register an ADD off X15 has filled.
    static std::vector<DirectAccess> accesses(const CompiledBlock& b) {
        std::vector<DirectAccess> out;
        std::array<bool, 32> view{};
        for (const u32 w : words(b)) {
            if ((w & 0xFFE0FFE0u) == (arm64::add_x_uxtw(0, 15, 0) & 0xFFE0FFE0u)) {
                view[w & 31u] = true;
            } else if (const DirectAccess a = decode_direct32_access(w); a && view[a.base]) {
                out.push_back(a);
            }
        }
        return out;
    }
    static usize sums(const CompiledBlock& b) {
        const std::vector<u32> w = words(b);
        return static_cast<usize>(std::count_if(w.begin(), w.end(), [](u32 x) {
            return (x & 0xFFE0FFE0u) == (arm64::add_x_uxtw(0, 15, 0) & 0xFFE0FFE0u);
        }));
    }

    std::array<u8, 8> m_dirty{};
    std::array<u8, 8> m_armed{};
    std::unique_ptr<GuestMemory> m_memory;
    std::unique_ptr<JitCompiler> m_jit;
    std::unique_ptr<BlockCache> m_cache;
    GuestAddr m_code_at{kCode};
};

/// One random program.
class Program {
public:
    explicit Program(u64 seed) : m_random(seed) {
        const u32 count = 3 + below(12);
        for (u32 i = 0; i < count; ++i) instruction();
        switch (below(6)) {
        case 0: bytes({0xC3}); break;                                      // ret
        case 1: bytes({0xC2, 0x08, 0x00}); break;                          // ret 8
        case 2: bytes({0xE8}); imm32(0x100); break;                        // call rel32
        case 3: bytes({0xFF}); operand(2); break;                          // call [m]
        case 4: bytes({0xFF, static_cast<u8>(0xD0 | reg())}); break;       // call r
        default: break;
        }
    }
    [[nodiscard]] const Bytes& code() const { return m_code; }

    void pointers(CpuState& cpu, GuestAddr tail) {
        for (const u8 r : {EBX, ESI, EDI, EBP}) cpu.gpr.set32(r, pointer(tail));
        // Small indices.
        for (const u8 r : {EAX, ECX, EDX}) {
            if (below(2) != 0) cpu.gpr.set32(r, below(0x40));
        }
        if (below(4) == 0) cpu.gpr.set32(ESP, pointer(tail));
        else cpu.gpr.set32(ESP, static_cast<u32>(kStack + kPage + 4 * below(8)));
        cpu.flags.rflags = 0x202u | (below(2) != 0 ? 1u : 0u);
    }

private:
    u32 below(u32 n) { return static_cast<u32>(m_random() % n); }
    void bytes(std::initializer_list<u8> b) { m_code.insert(m_code.end(), b); }
    void imm32(u32 v) {
        for (int i = 0; i < 4; ++i) m_code.push_back(static_cast<u8>(v >> (8 * i)));
    }

    u32 pointer(GuestAddr tail) {
        static constexpr GuestAddr kSpots[] = {
            kData + 0x100, kData + 0x800, kData + kPage, kWatched, kWatched + 0x1000, kEnd,
            kLow, kLow + 0x40, kStack + kPage, kHigh + 0x40, 0x1'0000'0000ull, 0x40000000,
        };
        if (below(5) < 3) return static_cast<u32>(kData) + 0x100 + 0x404 * below(8);
        const u32 n = below(std::size(kSpots) + 1);
        const GuestAddr at = n < std::size(kSpots) ? kSpots[n] : tail + 0x40;
        const u32 by = below(3) == 0 ? below(64) - 32 : 4 * (below(16) - 8);
        return static_cast<u32>(at) + by;
    }

    /// Mostly EAX, ECX and EDX, so that the pointers live for a while.
    u8 reg() {
        static constexpr u8 kPool[] = {EAX, ECX, EDX, EAX, ECX, EDX, EAX, ECX,
                                       EDX, EBX, ESI, EDI, EBP};
        return kPool[below(std::size(kPool))];
    }
    /// ModRM and what follows it, for a memory operand beside @p field.
    void operand(u8 field) {
        static constexpr u8 kBases[] = {EBX, ESI, EDI, EBP, ESP, EBX, ESP};
        const u8 f = static_cast<u8>(field << 3);
        const u32 kind = below(16);
        if (kind == 0) {  // [abs]
            m_code.push_back(static_cast<u8>(f | 5));
            static constexpr u32 kSpots[] = {0x20000040, 0x20000044, 0x20003FFE, 0x2000004E,
                                             0x20008010, 0xFFFFFFF8, 0x40000000};
            return imm32(kSpots[below(std::size(kSpots))]);
        }
        const u8 base = kBases[below(std::size(kBases))];
        const u32 far = below(8);
        const bool wide = far <= 2;
        const u8 mod = wide ? 0x80 : 0x40;
        const bool index = kind == 1;
        if (index || base == ESP) {
            m_code.push_back(static_cast<u8>(mod | f | 4));
            const u8 scaled = index ? static_cast<u8>((below(4) << 6) | (below(3) << 3)) : u8{0x20};
            m_code.push_back(static_cast<u8>(scaled | base));
        } else {
            m_code.push_back(static_cast<u8>(mod | f | base));
        }
        static constexpr u32 kFar[] = {0x200, 0u - 0x1000u, 0x1230};
        if (wide) imm32(kFar[far] + 4 * below(8));
        else m_code.push_back(static_cast<u8>(4 * (below(40) - 16)));
    }

    void instruction() {
        const u8 r = reg();
        const u8 low = static_cast<u8>(below(8));  // AL..BH
        switch (below(45)) {
        case 0: case 1: case 2: case 3: bytes({0x8B}); return operand(r);
        case 4: case 5: case 6: case 7: bytes({0x89}); return operand(r);
        case 8: bytes({0xC7}); operand(0); return imm32(below(2) != 0 ? 0 : 0x12345678);
        case 9: bytes({0x8A}); return operand(low);
        case 10: bytes({0x88}); return operand(low);
        case 11: bytes({0xC6}); operand(0); return bytes({0x7E});
        case 12: bytes({0x66, 0x8B}); return operand(r);
        case 13: bytes({0x66, 0x89}); return operand(r);
        case 14: bytes({0x0F, static_cast<u8>(0xB6 + below(2))}); return operand(r);
        case 15: bytes({0x0F, static_cast<u8>(0xBE + below(2))}); return operand(r);
        case 16: case 17: {  // op r,[m]
            static constexpr u8 kOps[] = {0x03, 0x0B, 0x23, 0x2B, 0x33, 0x3B};
            bytes({kOps[below(6)]});
            return operand(r);
        }
        case 18: case 19: {  // op [m],r ; test [m],r
            static constexpr u8 kOps[] = {0x01, 0x09, 0x21, 0x29, 0x31, 0x39, 0x85};
            bytes({kOps[below(7)]});
            return operand(r);
        }
        case 20: case 21: {  // op [m],imm8
            static constexpr u8 kOps[] = {0, 1, 4, 5, 6, 7};
            bytes({0x83});
            operand(kOps[below(6)]);
            return bytes({static_cast<u8>(below(256))});
        }
        case 22: bytes({0xFF}); return operand(static_cast<u8>(below(2)));      // inc, dec [m]
        case 23: bytes({0xF7}); return operand(static_cast<u8>(2 + below(2)));  // not, neg [m]
        case 24: {  // op [m],r8 ; op r8,[m]
            static constexpr u8 kOps[] = {0x00, 0x08, 0x20, 0x28, 0x30, 0x38, 0x84,
                                          0x02, 0x0A, 0x22, 0x2A, 0x32, 0x3A};
            bytes({kOps[below(13)]});
            return operand(low);
        }
        case 25: bytes({0x80}); operand(7); return bytes({0x31});               // cmp byte [m]
        case 26: case 27: case 28: return bytes({static_cast<u8>(0x50 | below(8))});
        case 29: bytes({0x68}); return imm32(below(2) != 0 ? 0 : 0xCAFEBABE);
        case 30: return bytes({0x6A, static_cast<u8>(below(256))});
        case 31: bytes({0xFF}); return operand(6);                              // push [m]
        case 32: case 33: return bytes({static_cast<u8>(0x58 | r)});
        case 34: return below(8) == 0 ? bytes({0x5C}) : bytes({0xC9});          // pop esp ; leave
        case 35: return bytes({0x83, static_cast<u8>((below(2) != 0 ? 0xC4 : 0xEC)),
                               static_cast<u8>(4 * below(8))});                 // add/sub esp
        case 36: return bytes({0x83, static_cast<u8>(0xC0 | r), static_cast<u8>(4 * below(4))});
        case 37: return bytes({0x89, 0xE5});                                    // mov ebp,esp
        case 38: bytes({0x8D}); return operand(r);                              // lea
        case 39: bytes({0xF3, 0x0F, static_cast<u8>(0x10 + below(2))}); return operand(low);
        case 40: bytes({0x66, 0x0F, static_cast<u8>(below(2) != 0 ? 0x6E : 0x7E)});
                 return operand(low);                                           // movd
        case 41: if (below(2) != 0) bytes({0xF3, 0x0F, 0x7E}); else bytes({0x66, 0x0F, 0xD6});
                 return operand(low);                                           // movq
        case 42: bytes({0x0F, static_cast<u8>(0x92 + below(4))});
                 return operand(0);                                             // setb.. [m]
        case 43: bytes({static_cast<u8>(0xA0 + below(4))});
                 return imm32(0x20000040 + 4 * below(4) + below(2));            // mov eax,[abs]
        default: bytes({0x87}); return operand(r);                              // xchg
        }
    }

    std::mt19937_64 m_random;
    Bytes m_code;
};

std::string listing(const Bytes& code) {
    std::ostringstream s;
    s << std::hex;
    for (const u8 b : code) s << (b < 16 ? "0" : "") << unsigned{b} << ' ';
    return s.str();
}

std::string registers(const CpuState& cpu) {
    static constexpr const char* kNames[] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    std::ostringstream s;
    s << std::hex;
    for (u8 r = 0; r < 8; ++r) s << kNames[r] << '=' << cpu.gpr.get32(r) << ' ';
    return s.str();
}

TEST_F(JitLinear32ViewTest, RandomProgramsMatchTheInterpreter) {
    const char* const only = std::getenv("VITREO_TEST_VIEW32_SEED");
    const char* const many = std::getenv("VITREO_TEST_VIEW32_COUNT");
    const u64 first = only != nullptr ? std::strtoull(only, nullptr, 0) : 1;
    const u64 count = only != nullptr ? 1 : many != nullptr ? std::strtoull(many, nullptr, 0) : 6000;
    // Nothing is mapped but what a snapshot has.
    ASSERT_TRUE(m_memory->unmap_region(kCode, kCodeSize));
    GuestAddr at = kProgram;
    ASSERT_TRUE(m_memory->map_region(at, 2 * kPage, MemoryProtection::ReadWrite));
    Snapshot fresh = snapshot(at);
    for (auto& [start, bytes] : fresh) {
        for (usize i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<u8>((start + i) * 31 + 7);
    }
    u32 failures = 0;
    u32 raised = 0;
    u32 direct = 0;
    for (u64 seed = first; seed < first + count && failures < 5; ++seed) {
        for (const Tier tier : {Tier::First, Tier::Optimizing}) {
            Program program(seed);
            ASSERT_LT(program.code().size(), 0x100u);
            // Two fresh pages, so that nothing it can reach has a past.
            ASSERT_TRUE(m_memory->unmap_region(at, 2 * kPage));
            at = at + 4 * kPage < kData ? at + 2 * kPage : kProgram;
            ASSERT_TRUE(m_memory->map_region(at, 2 * kPage, MemoryProtection::ReadWrite));
            use(tier);
            const Compiled c = compile(program.code(), at);
            if (c.block.code == nullptr) continue;
            direct += static_cast<u32>(accesses(c.block).size());
            CpuState from = initial(c.rip);
            program.pointers(from, at + kPage);
            fresh.back().first = at + 0x100;
            put(fresh);
            const Outcome want = interpret(c, from);
            raised += want.raised;
            for (int run = 0; run < 2; ++run) {
                put(fresh);
                const std::string diff = difference(want, execute(c, from));
                if (diff.empty()) continue;
                ++failures;
                ADD_FAILURE() << "seed " << seed << (tier == Tier::First ? ", tier 0" : ", tier 1")
                              << ", run " << run << ": " << diff << "\n  " << listing(program.code())
                              << "at " << std::hex << c.rip << "\n  " << registers(from);
                break;
            }
        }
    }
    if (only == nullptr) {
        // The programs reach what they are for.
        EXPECT_GT(raised, count / 20);
        EXPECT_LT(raised, 2 * count * 3 / 4);
        EXPECT_GT(direct, count);
    }
    std::printf("[view32] %llu programs, %u raised, %u direct accesses, %llu sites changed\n",
                static_cast<unsigned long long>(count), raised, direct,
                static_cast<unsigned long long>(direct_site_patch_count()));
}

TEST_F(JitLinear32ViewTest, AccessesNearEachOtherShareOneSum) {
    struct Case {
        const char* name;
        Bytes code;
        usize sums;
        std::vector<i32> disps;
    };
    const Case cases[] = {
        {"push eax ; push ecx ; push 5 ; push edx", {0x50, 0x51, 0x6A, 0x05, 0x52}, 1,
         {-4, -8, -12, -16}},
        {"pop eax ; pop ecx ; pop edx", {0x58, 0x59, 0x5A}, 1, {0, 4, 8}},
        {"mov eax,[ebx+8] ; mov ecx,[ebx+0Ch] ; mov [ebx+10h],edx",
         {0x8B, 0x43, 0x08, 0x8B, 0x4B, 0x0C, 0x89, 0x53, 0x10}, 1, {8, 12, 16}},
        {"mov eax,[ebx+1230h] ; mov ecx,[ebx+1238h]",
         {0x8B, 0x83, 0x30, 0x12, 0, 0, 0x8B, 0x8B, 0x38, 0x12, 0, 0}, 1, {0, 8}},
        {"mov eax,[ebx+12340h] ; mov [ebx+12344h],0",
         {0x8B, 0x83, 0x40, 0x23, 1, 0, 0xC7, 0x83, 0x44, 0x23, 1, 0, 0, 0, 0, 0}, 1, {0, 4}},
        {"mov eax,[20000040h] ; mov ecx,[20000048h]",
         {0xA1, 0x40, 0, 0, 0x20, 0x8B, 0x0D, 0x48, 0, 0, 0x20}, 1, {0, 8}},
        {"mov eax,[ebx] ; mov ebx,[ebx+4] ; mov ecx,[ebx]",
         {0x8B, 0x03, 0x8B, 0x5B, 0x04, 0x8B, 0x0B}, 2, {0, 4, 0}},
    };
    for (const Case& k : cases) {
        for (const Tier tier : {Tier::First, Tier::Optimizing}) {
            SCOPED_TRACE(::testing::Message() << k.name << (tier == Tier::First ? " 0" : " 1"));
            use(tier);
            const Compiled c = compile(k.code);
            ASSERT_NE(c.block.code, nullptr);
            EXPECT_EQ(sums(c.block), k.sums);
            std::vector<i32> disps;
            for (const DirectAccess& a : accesses(c.block)) disps.push_back(a.disp);
            EXPECT_EQ(disps, k.disps);
        }
    }
}

TEST_F(JitLinear32ViewTest, AStoreOverATranslationInvalidatesIt) {
    const Bytes victim = {0xB8, 0x11, 0x22, 0x33, 0x44, 0xC3};
    GuestAddr page = kCode + kCodeSize / 2;
    for (const Bytes& code : {Bytes{0x89, 0x03}, Bytes{0x66, 0x89, 0x03}, Bytes{0x88, 0x03},
                              Bytes{0xF3, 0x0F, 0x11, 0x03}}) {
        SCOPED_TRACE(listing(code));
        const Compiled c = compile(code);
        ASSERT_NE(c.block.code, nullptr);
        for (int run = 0; run < 2; ++run, page += kPage) {
            ASSERT_TRUE(m_memory->write_bytes(page, victim.data(), victim.size()));
            const BasicBlock v = build(victim, page);
            ASSERT_NE(m_jit->compile(v), nullptr);
            m_cache->insert(v);
            ASSERT_EQ(m_cache->size(), 1u);
            CpuState from = initial(c.rip);
            from.gpr.set32(EBX, static_cast<u32>(page));
            EXPECT_FALSE(execute(c, from).raised);
            EXPECT_EQ(m_cache->size(), 0u) << "the translation outlived its bytes, run " << run;
            m_cache->clear();
        }
    }
}

TEST_F(JitLinear32ViewTest, AStoreToAWatchedPageIsReported) {
    const Compiled c = compile({0x89, 0x03});  // mov [ebx],eax
    ASSERT_NE(c.block.code, nullptr);
    for (int run = 0; run < 2; ++run) {
        m_dirty.fill(0);
        CpuState from = initial(c.rip);
        from.gpr.set32(EBX, static_cast<u32>(kWatched + 0x2040));
        EXPECT_FALSE(execute(c, from).raised);
        EXPECT_TRUE(write_watch::test_bit(m_dirty.data(), 2)) << "run " << run;
    }
}

// The view follows the guest's memory: what is given back faults, and what is
// committed there again is the new memory.
TEST_F(JitLinear32ViewTest, MemoryThatComesAndGoes) {
    constexpr GuestAddr kSpot = 0x50000000;
    const Compiled load = compile({0x8B, 0x03});   // mov eax,[ebx]
    const Compiled store = compile({0x89, 0x0B});  // mov [ebx],ecx
    ASSERT_NE(load.block.code, nullptr);
    ASSERT_NE(store.block.code, nullptr);
    CpuState at_load = initial(load.rip);
    CpuState at_store = initial(store.rip);
    at_load.gpr.set32(EBX, static_cast<u32>(kSpot + 0x80));
    at_store.gpr.set32(EBX, static_cast<u32>(kSpot + 0x80));
    for (u32 round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        EXPECT_TRUE(execute(load, at_load).raised);
        const Outcome refused = execute(store, at_store);
        EXPECT_TRUE(refused.raised);
        EXPECT_EQ(refused.code, 0xC0000005u);
        EXPECT_EQ(refused.kind, 1u);
        EXPECT_EQ(refused.address, kSpot + 0x80);
        EXPECT_EQ(refused.cpu.rip, store.rip);
        ASSERT_TRUE(m_memory->map_region(kSpot, kPage, MemoryProtection::ReadWrite));
        at_store.gpr.set32(ECX, 0x1000 + round);
        EXPECT_EQ(execute(load, at_load).cpu.gpr.get32(EAX), 0u) << "not fresh memory";
        EXPECT_FALSE(execute(store, at_store).raised);
        EXPECT_EQ(m_memory->read_u32(kSpot + 0x80).value_or(0), 0x1000 + round);
        EXPECT_EQ(execute(load, at_load).cpu.gpr.get32(EAX), 0x1000 + round);
        ASSERT_TRUE(m_memory->unmap_region(kSpot, kPage));
    }
}

// A program that is refused much stops being translated for the view; what it
// has goes on working beside what comes after.
TEST_F(JitLinear32ViewTest, CodeForTheViewAndCodeWithoutItRunSideBySide) {
    const Bytes code = {0x50, 0x8B, 0x43, 0x04, 0x89, 0x43, 0x08, 0x59};
    const Compiled with = compile(code);
    reset_direct_refusals_for_test(/*given_up=*/true);
    const Compiled without = compile(code);
    ASSERT_NE(with.block.code, nullptr);
    ASSERT_NE(without.block.code, nullptr);
    EXPECT_EQ(accesses(with.block).size(), 4u);
    EXPECT_EQ(accesses(without.block).size(), 0u);
    for (const Compiled* c : {&with, &without, &with}) {
        CpuState from = initial(c->rip);
        from.gpr.set32(EBX, static_cast<u32>(kData + 0x20));
        ASSERT_TRUE(m_memory->write_u32(kData + 0x24, 0xABCD0123));
        ASSERT_TRUE(m_memory->write_u32(kData + 0x28, 0));
        const Outcome got = execute(*c, from);
        EXPECT_FALSE(got.raised);
        EXPECT_EQ(m_memory->read_u32(kData + 0x28).value_or(0), 0xABCD0123u);
        EXPECT_EQ(got.cpu.gpr.get32(ECX), from.gpr.get32(EAX));
        EXPECT_EQ(got.cpu.gpr.get32(ESP), from.gpr.get32(ESP));
    }
}

}  // namespace
