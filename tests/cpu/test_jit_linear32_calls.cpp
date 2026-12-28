// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// 32-bit calls and returns. A CALL leaves its return address and the host
// address behind its BL in a table that the callee's RET finds by ESP
// (VITREO_JIT_SHADOW_RSPIDX), and a trace goes on behind a CALL, into a small
// function and through a JMP (VITREO_JIT_CALL_CONT_INLINE), as in long mode.
//
// Random programs of a few functions run in both tiers against the
// interpreter: calls of every form, arguments either side takes off the stack,
// returns that go somewhere else than their CALL said, a stack that is unwound
// past its callers, loops, and stores into functions that have run.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "core/cpu/decode/decoder.hpp"
#include "core/cpu/decode/guest_mapped_reader.hpp"
#include "core/cpu/interpreter/interpreter.hpp"
#include "core/cpu/jit/block_cache.hpp"
#include "core/cpu/jit/jit_code_arena.hpp"
#include "core/cpu/jit/jit_compile_memo.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/jit_helpers.hpp"
#include "core/cpu/jit/linear_fault.hpp"
#include "core/memory/guest_memory.hpp"
#include "jit_dispatch_execute.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;

namespace {

using Bytes = std::vector<u8>;

constexpr u8 EAX = 0, ECX = 1, EDX = 2, EBX = 3, ESP = 4, EBP = 5, ESI = 6, EDI = 7;

constexpr usize kReservation = usize{4} << 30;
constexpr GuestAddr kHostPage = 0x4000;
constexpr GuestAddr kProgram = 0x08000000;  // the programs, one at a time
constexpr usize kProgramSize = 0x4000;
constexpr GuestAddr kData = 0x20000000;
constexpr usize kDataSize = 0x4000;
constexpr GuestAddr kStack = 0x30000000;
constexpr usize kStackSize = 0x8000;
constexpr GuestAddr kStop = 0x7FFF0000;  // where a finished program returns to

/// Offsets from ESI, which every program keeps at kData.
constexpr u32 kSavedEsp = 0x80;
constexpr u32 kFunctions = 0x100;
constexpr u32 kCounters = 0x200;

class CallProgram {
public:
    explicit CallProgram(u64 seed, GuestAddr at) : m_at(at), m_random(seed) {
        const u32 count = 2 + below(5);
        m_functions.resize(count);
        for (Function& f : m_functions) {
            f.label = label();
            f.arguments = below(3);
            f.takes_arguments = below(2) != 0;
            f.skips = below(8) == 0;
        }
        m_done = label();
        // main: remember ESP ; body ; done: ESP back ; ret
        op_mem(0x89, ESP, kSavedEsp);
        body(0, 3);
        bind(m_done);
        op_mem(0x8B, ESP, kSavedEsp);
        bytes({0xC3});
        for (u32 i = 0; i < count; ++i) {
            while (below(3) != 0) bytes({0xCC});
            function(i);
        }
        for (const Fixup& f : m_fixups) {
            const u32 to = m_labels[f.to];
            const u32 value = f.absolute ? static_cast<u32>(m_at) + to + f.add
                                         : to - (f.at + 4);
            for (u32 b = 0; b < 4; ++b) m_code[f.at + b] = static_cast<u8>(value >> (8 * b));
        }
    }
    [[nodiscard]] const Bytes& code() const { return m_code; }
    [[nodiscard]] std::vector<u32> functions() const {
        std::vector<u32> out;
        for (const Function& f : m_functions) {
            out.push_back(static_cast<u32>(m_at) + m_labels[f.label]);
        }
        return out;
    }

private:
    struct Function {
        u32 label;
        u32 arguments;
        bool takes_arguments;  ///< ret n ; else the caller moves ESP
        bool skips;            ///< returns one byte past its return address
    };
    struct Fixup {
        u32 at;
        u32 to;
        bool absolute;
        u32 add;
    };

    u32 below(u32 n) { return static_cast<u32>(m_random() % n); }
    void bytes(std::initializer_list<u8> b) { m_code.insert(m_code.end(), b); }
    void imm32(u32 v) {
        for (int i = 0; i < 4; ++i) m_code.push_back(static_cast<u8>(v >> (8 * i)));
    }
    u32 label() {
        m_labels.push_back(~0u);
        return static_cast<u32>(m_labels.size() - 1);
    }
    void bind(u32 l) { m_labels[l] = static_cast<u32>(m_code.size()); }
    void refer(u32 l, bool absolute, u32 add = 0) {
        m_fixups.push_back({static_cast<u32>(m_code.size()), l, absolute, add});
        imm32(0);
    }
    u8 reg() { return static_cast<u8>(below(3)); }  // EAX, ECX, EDX
    void op_mem(u8 op, u8 r, u32 offset) {  // op r,[esi+offset]
        bytes({op, static_cast<u8>(0x80 | (r << 3) | ESI)});
        imm32(offset);
    }

    /// Reads, or leaves alone, the flags of what came before it.
    void neutral() {
        const u8 a = reg(), b = reg(), cc = static_cast<u8>(below(16));
        const u8 pair = static_cast<u8>(0xC0 | (a << 3) | b);
        const u32 spot = 4 * below(24);
        switch (below(9)) {
        case 0: return bytes({0x89, pair});                                             // mov
        case 1: return bytes({0x0F, static_cast<u8>(0x90 | cc), static_cast<u8>(0xC0 | a)});  // setcc
        case 2: return bytes({0x0F, static_cast<u8>(0x40 | cc), pair});                 // cmovcc
        case 3: return bytes({0x0F, 0xB6, pair});                                       // movzx
        case 4: return bytes({0xF7, static_cast<u8>(0xD0 | a)});                        // not
        case 5: return op_mem(0x8B, a, spot);
        case 6: return op_mem(0x89, a, spot);
        case 7: bytes({static_cast<u8>(0xB8 | a)}); return imm32(below(1000));
        default: return bytes({0x8D, static_cast<u8>(0x40 | (a << 3) | b), 0x05});      // lea
        }
    }

    /// Sets the flags a branch is to read.
    void compare() {
        const u8 a = reg(), b = reg();
        const u8 pair = static_cast<u8>(0xC0 | (a << 3) | b);
        switch (below(12)) {
        case 0: return bytes({0x85, pair});                                             // test
        case 1: return bytes({0x39, pair});                                             // cmp
        case 2: return bytes({0x01, pair});                                             // add
        case 3: return bytes({0x29, pair});                                             // sub
        case 4: return bytes({0x21, pair});                                             // and
        case 5: return bytes({0x11, pair});                                             // adc
        case 6: return bytes({0x19, pair});                                             // sbb
        case 7: return bytes({0xF7, static_cast<u8>(0xD8 | a)});                        // neg
        case 8: return bytes({static_cast<u8>(0x48 | a)});                              // dec
        case 9: return op_mem(0x3B, a, 4 * below(24));                                  // cmp r,[m]
        case 10:                                                                        // comiss
            bytes({0x0F, 0x2F, static_cast<u8>(0x80 | (below(2) << 3) | ESI)});
            return imm32(4 * below(24));
        default:
            return bytes({0x83, static_cast<u8>(0xF8 | a), static_cast<u8>(below(64))});  // cmp r,n
        }
    }

    void single() {  // cvtsi2ss, movss, addss, mulss, movss to memory, cvttss2si
        const u8 a = reg(), x = static_cast<u8>(below(2));
        const auto memory = [&](u8 op) {
            bytes({0xF3, 0x0F, op, static_cast<u8>(0x80 | (x << 3) | ESI)});
            imm32(4 * below(24));
        };
        switch (below(6)) {
        case 0: return bytes({0xF3, 0x0F, 0x2A, static_cast<u8>(0xC0 | (x << 3) | a)});
        case 1: return memory(0x10);
        case 2: return memory(0x58);
        case 3: return memory(0x59);
        case 4: return memory(0x11);
        default: return bytes({0xF3, 0x0F, 0x2C, static_cast<u8>(0xC0 | (a << 3) | x)});
        }
    }

    void plain() {
        const u8 a = reg(), b = reg();
        const u32 spot = 4 * below(24);
        switch (below(20)) {
        case 14: case 15: return neutral();
        case 16: return compare();
        case 17: return single();
        case 18: return bytes({0xD1, static_cast<u8>(0xE0 | (below(2) << 3) | a)});  // shl, shr by 1
        case 0: return bytes({0x01, static_cast<u8>(0xC0 | (a << 3) | b)});          // add
        case 1: return bytes({0x31, static_cast<u8>(0xC0 | (a << 3) | b)});          // xor
        case 2: return bytes({0x89, static_cast<u8>(0xC0 | (a << 3) | b)});          // mov
        case 3: bytes({static_cast<u8>(0xB8 | a)}); return imm32(below(1000));
        case 4: return bytes({0x83, static_cast<u8>(0xC0 | a), static_cast<u8>(below(128))});
        case 5: return bytes({0x83, static_cast<u8>(0xE8 | a), static_cast<u8>(below(128))});
        case 6: return bytes({static_cast<u8>(0x40 | a)});                            // inc
        case 7: return bytes({0x39, static_cast<u8>(0xC0 | (a << 3) | b)});          // cmp
        case 8: return bytes({0x85, static_cast<u8>(0xC0 | (a << 3) | b)});          // test
        case 9: case 10: return op_mem(0x8B, a, spot);
        case 11: return op_mem(0x89, a, spot);
        case 12: return op_mem(0x01, a, spot);                                         // add [m],r
        default: return bytes({0x8D, static_cast<u8>(0x40 | (a << 3) | b), 0x05});    // lea
        }
    }

    /// `mov eax,imm32` starts a function: its immediate is what other code
    /// writes to.
    void function(u32 index) {
        const Function f = m_functions[index];
        bind(f.label);
        bytes({0xB8});
        imm32(0x1000 + index);
        const bool framed = below(2) != 0;
        if (framed) bytes({0x55, 0x89, 0xE5});  // push ebp ; mov ebp,esp
        if (f.arguments != 0 && below(2) != 0) {  // mov ecx,[esp+n]
            bytes({0x8B, 0x4C, 0x24, static_cast<u8>(framed ? 8 : 4)});
        }
        body(index + 1, below(4));
        if (framed) {
            if (below(2) != 0) bytes({0x89, 0xEC, 0x5D});  // mov esp,ebp ; pop ebp
            else bytes({0xC9});                            // leave
        }
        const u32 release = f.takes_arguments ? 4 * f.arguments : 0;
        if (f.skips) bytes({0x83, 0x04, 0x24, 0x01});  // add dword [esp],1
        switch (below(12)) {
        case 0:  // pop edx ; add esp,n ; jmp edx
            bytes({0x5A, 0x83, 0xC4, static_cast<u8>(release), 0xFF, 0xE2});
            return;
        case 1:  // pop edx ; push edx ; ret n
            bytes({0x5A, 0x52});
            break;
        case 2:  // the stack is unwound past every caller
            bytes({0x83, 0xF8, static_cast<u8>(below(64)), 0x0F, 0x82});  // cmp eax,n ; jb done
            refer(m_done, false);
            break;
        default: break;
        }
        if (release != 0 || below(8) == 0) bytes({0xC2, static_cast<u8>(release), 0x00});
        else bytes({0xC3});
    }

    void call(u32 from) {
        if (from >= m_functions.size()) return plain();
        const u32 index = from + below(static_cast<u32>(m_functions.size()) - from);
        const Function& f = m_functions[index];
        for (u32 i = 0; i < f.arguments; ++i) bytes({static_cast<u8>(0x50 | reg())});
        switch (below(8)) {
        case 0:  // mov edx,f ; call edx
            bytes({0xBA});
            refer(f.label, true);
            bytes({0xFF, 0xD2});
            break;
        case 1: case 2:  // call [esi+4*index+...]
            bytes({0xFF, static_cast<u8>(0x80 | (2 << 3) | ESI)});
            imm32(kFunctions + 4 * index);
            break;
        case 3: {  // push back ; jmp f ; back:
            const u32 back = label();
            bytes({0x68});
            refer(back, true);
            bytes({0xE9});
            refer(f.label, false);
            bind(back);
            break;
        }
        default:
            bytes({0xE8});
            refer(f.label, false);
            break;
        }
        if (f.skips) bytes({static_cast<u8>(0x40 | reg())});  // never runs
        if (!f.takes_arguments && f.arguments != 0) {
            bytes({0x83, 0xC4, static_cast<u8>(4 * f.arguments)});
        }
    }

    void body(u32 callees, u32 depth) {
        const u32 count = 1 + below(5);
        for (u32 i = 0; i < count; ++i) statement(callees, depth);
    }

    void statement(u32 callees, u32 depth) {
        const u32 kind = depth == 0 ? below(9) : below(16);
        if (kind < 5) return plain();
        if (kind < 8) return call(callees);
        if (kind == 8) {  // a store into a function: mov byte [f+1+n],imm
            if (callees >= m_functions.size() || below(3) != 0) return plain();
            const u32 index = callees + below(static_cast<u32>(m_functions.size()) - callees);
            bytes({0xC6, 0x05});
            refer(m_functions[index].label, true, 1 + below(2));
            return bytes({static_cast<u8>(below(256))});
        }
        const u8 cc = static_cast<u8>(below(16));
        if (kind < 12) {  // cmp ; jcc over: ... over:
            const u32 over = label();
            compare();
            for (u32 n = below(3); n != 0; --n) neutral();
            bytes({0x0F, static_cast<u8>(0x80 | cc)});
            refer(over, false);
            if (below(3) == 0) {  // another one reads the same flags
                if (below(2) != 0) neutral();
                bytes({0x0F, static_cast<u8>(0x80 | below(16))});
                refer(over, false);
            }
            body(callees, depth - 1);
            return bind(over);
        }
        if (kind < 14) {  // if (cc) ... else ...
            const u32 other = label(), end = label();
            bytes({0x85, static_cast<u8>(0xC0 | (reg() << 3) | reg()), 0x0F,
                   static_cast<u8>(0x80 | cc)});
            refer(other, false);
            body(callees, depth - 1);
            bytes({0xE9});
            refer(end, false);
            bind(other);
            body(callees, depth - 1);
            return bind(end);
        }
        if (m_loops == 6) return plain();
        const u32 counter = kCounters + 4 * m_loops++;  // mov dword [counter],n ; top: ...
        bytes({0xC7, static_cast<u8>(0x80 | ESI)});
        imm32(counter);
        imm32(2 + below(3));
        const u32 top = label();
        bind(top);
        body(callees, depth - 1);
        bytes({0xFF, static_cast<u8>(0x80 | (1 << 3) | ESI)});  // dec dword [counter]
        imm32(counter);
        bytes({0x0F, 0x85});  // jnz top
        refer(top, false);
    }

    GuestAddr m_at;
    std::mt19937_64 m_random;
    Bytes m_code;
    std::vector<u32> m_labels;
    std::vector<Fixup> m_fixups;
    std::vector<Function> m_functions;
    u32 m_done{0};
    u32 m_loops{0};
};

struct ScopedEnv {
    ScopedEnv(const char* name, const char* value) : m_name(name) {
        if (const char* v = std::getenv(name)) m_before = v;
        setenv(name, value, 1);
    }
    ~ScopedEnv() {
        if (m_before) setenv(m_name, m_before->c_str(), 1);
        else unsetenv(m_name);
    }
    const char* m_name;
    std::optional<std::string> m_before;
};

enum class Tier { First, Optimizing };

class JitLinear32CallTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() { ASSERT_TRUE(install_linear_fault_handler()); }

    void SetUp() override {
        JitCompileMemo::clear_compile_memo();
        JitCompileMemo::disable_compile_memo();
        m_memory = std::make_unique<GuestMemory>();
        ASSERT_TRUE(m_memory->enable_linear_reservation(kReservation));
        ASSERT_TRUE(m_memory->enable_linear32_jit_view());
        ASSERT_TRUE(register_linear_reservation(m_memory->linear_base(), kReservation));
        ASSERT_TRUE(register_linear32_jit_view(m_memory->linear_jit_view_base()));
        ASSERT_TRUE(m_memory->map_region(kData, kDataSize, MemoryProtection::ReadWrite));
        ASSERT_TRUE(m_memory->map_region(kStack, kStackSize, MemoryProtection::ReadWrite));
        // Writes are reported to translated code only where code may run.
        ASSERT_TRUE(m_memory->map_region(kProgram, kProgramSize,
                                         MemoryProtection::ReadWriteExecute));
        JitCompiler::enable_jit_link();
        JitCompiler::set_inline_cont_in_cold_code_for_test(true);
        renew();
    }
    void TearDown() override {
        JitCompiler::set_inline_cont_in_cold_code_for_test(false);
        JitCompiler::disable_jit_link();
        JitCompiler::set_ir_tier_threshold_for_test(-1);
        m_jit.reset();
        m_cache.reset();
        if (m_memory) {
            unregister_linear_jit_view();
            unregister_linear_reservation(m_memory->linear_base());
        }
    }
    /// A compiler and a cache without a past.
    void renew() {
        m_jit.reset();
        m_cache = std::make_unique<BlockCache>();
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        m_jit->set_block_cache(m_cache.get());
    }
    static void use(Tier tier) {
        JitCompiler::set_ir_tier_threshold_for_test(tier == Tier::First ? 1'000'000 : 0);
    }

    /// The block at @p at, as a block decoder cuts them: up to a branch, but
    /// past the forward Jccs that go no further than 128 bytes and through the
    /// short forward JMPs, which stay as a NOP over what they skip.
    std::optional<BasicBlock> decode(GuestAddr at) {
        BasicBlock b;
        b.start_addr = at;
        GuestMappedByteReader reader(*m_memory, at);
        GuestAddr rip = at;
        for (u32 n = 0; n < 64; ++n) {
            DecodedInstruction i;
            if (decode_instruction(reader, DecodeMode::Mode32, i) != DecodeError::Success) break;
            const Opcode op = i.opcode;
            if (op == Opcode::JMP_REL8 || op == Opcode::JMP_REL32) {
                const i64 gap = static_cast<i64>(i.operands[0].imm);
                if (gap < 0 || gap > 100) {
                    b.instructions.push_back(i);
                    rip = at + reader.position();
                    break;
                }
                (void)reader.skip(static_cast<usize>(gap));
                DecodedInstruction over{};
                over.opcode = Opcode::NOP;
                over.length = static_cast<u8>(i.length + gap);
                b.instructions.push_back(over);
                rip = at + reader.position();
                continue;
            }
            b.instructions.push_back(i);
            rip = at + reader.position();
            if (ends(op)) break;
            if (jit_detail::jcc_condition_code(op) == 0xFF) continue;
            const i64 by = static_cast<i64>(i.operands[0].imm);
            if (by <= 0 || by > 128) break;
        }
        if (b.instructions.empty()) return std::nullopt;
        b.byte_length = static_cast<u32>(rip - at);
        b.instruction_count = static_cast<u32>(b.instructions.size());
        return b;
    }
    static bool ends(Opcode op) {
        return op == Opcode::JMP_RM32 || op == Opcode::CALL_REL32 || op == Opcode::CALL_RM32 ||
               op == Opcode::RET_NEAR || op == Opcode::RET_NEAR_IMM16 || op == Opcode::INT_3;
    }
    /// The translation the dispatcher would run at @p at.
    std::optional<CompiledBlock> translation(GuestAddr at) {
        BasicBlock* cached = m_cache->lookup(at);
        if (cached == nullptr) {
            std::optional<BasicBlock> fresh = decode(at);
            if (!fresh) return std::nullopt;
            cached = m_cache->insert(std::move(*fresh));
        }
        if (cached->compiled_code == nullptr) {
            CompiledBlock* const compiled = m_jit->compile(*cached);
            if (compiled == nullptr) return std::nullopt;
            m_jit->publish_compiled_block(*cached, *compiled);
        }
        return compiled_from_cache(*cached);
    }

    CpuState initial(GuestAddr rip) {
        CpuState cpu;
        cpu.init_protected_mode();
        cpu.rip = rip;
        for (u8 r = 0; r < 8; ++r) cpu.gpr.set32(r, 0x10u * r);
        cpu.gpr.set32(ESI, static_cast<u32>(kData));
        cpu.gpr.set32(ESP, static_cast<u32>(kStack + kStackSize - 0x100));
        EXPECT_TRUE(m_memory->write_u32(kStack + kStackSize - 0x100, static_cast<u32>(kStop)));
        cpu.flags.rflags = 0x202u;
        return cpu;
    }
    void put(GuestAddr at, const Bytes& code) {
        ASSERT_TRUE(m_memory->write_bytes(at, code.data(), code.size()));
    }
    Bytes get(GuestAddr at, usize size) {
        Bytes out(size);
        EXPECT_TRUE(m_memory->read_bytes(at, out.data(), size));
        return out;
    }

    struct Outcome {
        CpuState cpu;
        bool finished{false};
        u32 entries{0};
        Bytes data, stack, code;
    };
    void finish(Outcome& out) {
        out.finished = out.cpu.rip == kStop;
        out.cpu.materialize_lazy_flags();
        out.data = get(kData, kDataSize);
        out.stack = get(kStack, kStackSize);
        out.code = get(kProgram, kProgramSize);
    }
    Outcome interpret(CpuState from, u32 most) {
        Outcome out;
        out.cpu = from;
        Interpreter interp(out.cpu, *m_memory);
        for (u32 i = 0; i < most && out.cpu.rip != kStop; ++i) {
            if (interp.step() == ExecResult::Exception) break;
        }
        finish(out);
        return out;
    }
    Outcome execute(CpuState from) {
        Outcome out;
        out.cpu = from;
        for (; out.entries < 100'000 && out.cpu.rip != kStop; ++out.entries) {
            std::optional<CompiledBlock> block = translation(out.cpu.rip);
            if (block) {
                (void)test::execute_like_dispatcher(*m_jit, *block, out.cpu);
                if (!out.cpu.pending_raise.active) continue;
                if (out.cpu.pending_raise.code != CpuState::kPendingReinterpretInstruction) break;
                out.cpu.pending_raise.active = false;
            }
            Interpreter interp(out.cpu, *m_memory);
            if (interp.step() == ExecResult::Exception) break;
        }
        finish(out);
        return out;
    }
    static std::string difference(const Outcome& want, const Outcome& got) {
        std::ostringstream s;
        s << std::hex;
        if (want.cpu.rip != got.cpu.rip) {
            s << "rip " << got.cpu.rip << " for " << want.cpu.rip << "; ";
        }
        for (u8 r = 0; r < 8; ++r) {
            if (want.cpu.gpr.get32(r) != got.cpu.gpr.get32(r)) {
                s << "r" << unsigned{r} << " " << got.cpu.gpr.get32(r) << " for "
                  << want.cpu.gpr.get32(r) << "; ";
            }
        }
        if (((want.cpu.flags.rflags ^ got.cpu.flags.rflags) & 0x8D5u) != 0) {
            s << "flags " << (got.cpu.flags.rflags & 0x8D5u) << " for "
              << (want.cpu.flags.rflags & 0x8D5u) << "; ";
        }
        const auto memory = [&](const char* name, const Bytes& a, const Bytes& b) {
            const auto at = std::mismatch(a.begin(), a.end(), b.begin());
            if (at.first != a.end()) s << name << "+" << at.first - a.begin() << "; ";
        };
        memory("data", want.data, got.data);
        memory("stack", want.stack, got.stack);
        memory("code", want.code, got.code);
        return s.str();
    }

    std::unique_ptr<GuestMemory> m_memory;
    std::unique_ptr<JitCompiler> m_jit;
    std::unique_ptr<BlockCache> m_cache;
};

TEST_F(JitLinear32CallTest, RandomProgramsMatchTheInterpreter) {
    const char* const only = std::getenv("VITREO_TEST_CALL32_SEED");
    const char* const many = std::getenv("VITREO_TEST_CALL32_COUNT");
    const u64 first = only != nullptr ? std::strtoull(only, nullptr, 0) : 1;
    const u64 count = only != nullptr ? 1 : many != nullptr ? std::strtoull(many, nullptr, 0) : 1500;
    const u64 parts = JitCompiler::inline_cont_registered_for_test();
    u32 failures = 0, ran = 0;
    u64 entries = 0;
    for (u64 seed = first; seed < first + count && failures < 5; ++seed) {
        const CallProgram program(seed, kProgram);
        ASSERT_LT(program.code().size(), kProgramSize);
        Bytes code(kProgramSize, 0xCC);
        std::copy(program.code().begin(), program.code().end(), code.begin());
        Bytes data(kDataSize);
        for (usize i = 0; i < 0x80; ++i) data[i] = static_cast<u8>(i * 7);
        const std::vector<u32> functions = program.functions();
        std::memcpy(data.data() + kFunctions, functions.data(), functions.size() * 4);
        const auto reset = [&] {
            put(kData, data);
            put(kStack, Bytes(kStackSize));
            // Only what a run changed: an untouched page keeps its translations.
            if (get(kProgram, kProgramSize) != code) put(kProgram, code);
        };
        for (const Tier tier : {Tier::First, Tier::Optimizing}) {
            use(tier);
            renew();
            reset();
            const Outcome want = interpret(initial(kProgram), 200'000);
            if (!want.finished) break;  // too long a program
            ++ran;
            reset();
            // Functions that have run are part of their callers' traces.
            if (seed % 2 != 0) {
                for (usize i = functions.size(); i-- > 0;) (void)translation(functions[i]);
            }
            for (int run = 0; run < 3; ++run) {
                reset();
                const Outcome got = execute(initial(kProgram));
                entries += got.entries;
                const std::string diff = difference(want, got);
                if (diff.empty()) continue;
                ++failures;
                std::ostringstream listing;
                listing << std::hex;
                for (const u8 b : program.code()) listing << (b < 16 ? "0" : "") << unsigned{b} << ' ';
                ADD_FAILURE() << "seed " << seed << (tier == Tier::First ? ", tier 0" : ", tier 1")
                              << ", run " << run << ": " << diff << "\n  " << listing.str();
                break;
            }
        }
    }
    const u64 made = JitCompiler::inline_cont_registered_for_test() - parts;
    if (only == nullptr) {
        EXPECT_GT(ran, count);
        EXPECT_GT(made, count) << "hardly a trace";
    }
    std::printf("[call32] %llu programs, %u runs compared, %llu trace parts, %llu entries\n",
                static_cast<unsigned long long>(count), ran * 3,
                static_cast<unsigned long long>(made), static_cast<unsigned long long>(entries));
}

Bytes rel5(u8 op, GuestAddr at, GuestAddr to) {
    const u32 d = static_cast<u32>(to - (at + 5));
    return {op, static_cast<u8>(d), static_cast<u8>(d >> 8), static_cast<u8>(d >> 16),
            static_cast<u8>(d >> 24)};
}
Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

// main: push 5 ; call f ; inc edx ; push 6 ; call [esi+100h] ; add edx,eax ; ret
// f: mov eax,[esp+4] ; add eax,2 ; ret 4
// Entered once, a warm program runs to its end: every RET came back into the
// trace, and used up what its CALL had left in the table.
TEST_F(JitLinear32CallTest, CallsAndReturnsStayInOneChain) {
    const GuestAddr f = kProgram + 0x400;
    const Bytes main = cat({{0x6A, 0x05}, rel5(0xE8, kProgram + 2, f), {0x42, 0x6A, 0x06},
                            {0xFF, 0x96, 0x00, 0x01, 0x00, 0x00}, {0x01, 0xC2, 0xC3}});
    for (const Tier tier : {Tier::First, Tier::Optimizing}) {
        for (const bool callee_first : {false, true}) {
            SCOPED_TRACE(::testing::Message() << (tier == Tier::First ? "tier 0" : "tier 1")
                                              << (callee_first ? ", f has run" : ""));
            use(tier);
            renew();
            put(kProgram, Bytes(kProgramSize, 0xCC));
            put(kProgram, main);
            put(f, {0x8B, 0x44, 0x24, 0x04, 0x83, 0xC0, 0x02, 0xC2, 0x04, 0x00});
            ASSERT_TRUE(m_memory->write_u32(kData + kFunctions, static_cast<u32>(f)));
            const u64 before = JitCompiler::inline_cont_registered_for_test();
            if (callee_first) ASSERT_TRUE(translation(f).has_value());
            Outcome got;
            for (int run = 0; run < 4; ++run) got = execute(initial(kProgram));
            EXPECT_TRUE(got.finished);
            EXPECT_EQ(got.cpu.gpr.get32(EAX), 8u);
            EXPECT_EQ(got.cpu.gpr.get32(EDX), 0x20u + 1 + 8);
            EXPECT_EQ(got.cpu.gpr.get32(ESP), kStack + kStackSize - 0x100 + 4);
            EXPECT_EQ(got.entries, 1u);
            EXPECT_GE(JitCompiler::inline_cont_registered_for_test(),
                      before + (callee_first ? 3 : 2));
            EXPECT_EQ(m_jit->shadow_tab_live_entries_for_test(), 0u);
        }
    }
}

// A program whose returns do not go where its CALLs came from takes them
// nowhere else: f returns to g, g to main's caller.
//   main: push stop ; push g ; jmp f     f: mov eax,1 ; ret     g: inc eax ; ret
TEST_F(JitLinear32CallTest, ReturnsWithoutACallGoWhereTheStackSays) {
    const GuestAddr f = kProgram + 0x400, g = kProgram + 0x480;
    for (const Tier tier : {Tier::First, Tier::Optimizing}) {
        SCOPED_TRACE(tier == Tier::First ? "tier 0" : "tier 1");
        use(tier);
        renew();
        put(kProgram, Bytes(kProgramSize, 0xCC));
        put(kProgram, cat({rel5(0x68, 0, kStop + 5), rel5(0x68, 0, g + 5), rel5(0xE9, kProgram + 10, f)}));
        put(f, {0xB8, 1, 0, 0, 0, 0xC3});
        put(g, {0x40, 0xC3});
        for (int run = 0; run < 3; ++run) {
            const Outcome got = execute(initial(kProgram));
            EXPECT_TRUE(got.finished);
            EXPECT_EQ(got.cpu.gpr.get32(EAX), 2u);
        }
    }
}

// The code a CALL returns to is changed by its callee: what comes back runs
// the new bytes, whether the old ones were part of the caller's trace or not.
//   main: call f ; mov edx,1 ; ret     f: inc dword [esi] ; mov al,[esi] ; mov [main+6],al ; ret
TEST_F(JitLinear32CallTest, ACalleeRewritesTheCodeItReturnsTo) {
    const GuestAddr f = kProgram + 0x400;
    for (const Tier tier : {Tier::First, Tier::Optimizing}) {
        SCOPED_TRACE(tier == Tier::First ? "tier 0" : "tier 1");
        use(tier);
        renew();
        put(kProgram, Bytes(kProgramSize, 0xCC));
        put(kProgram, cat({rel5(0xE8, kProgram, f), {0xBA, 1, 0, 0, 0, 0xC3}}));
        Bytes writer = cat({{0xFF, 0x06, 0x8A, 0x06, 0xA2}, rel5(0, 0, kProgram + 6 + 5), {0xC3}});
        writer.erase(writer.begin() + 5);  // rel5's opcode
        put(f, writer);
        ASSERT_TRUE(m_memory->write_u32(kData, 40));
        for (u32 run = 1; run < 6; ++run) {
            const Outcome got = execute(initial(kProgram));
            EXPECT_TRUE(got.finished);
            EXPECT_EQ(got.cpu.gpr.get32(EDX), 40u + run);
        }
    }
}

// A stub whose jump is changed in place while it is part of the trace that is
// running, as a managed runtime does when a method is compiled: the next call
// goes to the new target. Its jump follows a call to a function that is one
// RET, and every kind of store a program would use changes it.
//   main: call [esi+100h] ; ret
//   stub: mov eax,7 ; nop ; call r ; jmp first        r: ret
//   first: <store> ; jmp eax (the stub again)          second: mov edx,2 ; ret
TEST_F(JitLinear32CallTest, AStubPatchedInPlaceGoesToItsNewTarget) {
    const GuestAddr stub = kProgram + 0x40C, r = kProgram + 0x500;
    const GuestAddr first = kProgram + 0x600, second = kProgram + 0x700;
    const GuestAddr jump = stub + 11;  // the JMP; its displacement is not aligned
    const u32 before = static_cast<u32>(first - (jump + 5));
    const u32 after = static_cast<u32>(second - (jump + 5));
    const auto imm = [](u32 v) {
        return Bytes{static_cast<u8>(v), static_cast<u8>(v >> 8), static_cast<u8>(v >> 16),
                     static_cast<u8>(v >> 24)};
    };
    const Bytes at = imm(static_cast<u32>(jump + 1));
    const struct { const char* name; Bytes code; } stores[] = {
        {"mov [at], imm32", cat({{0xC7, 0x05}, at, imm(after)})},
        {"mov [at], ecx", cat({{0xB9}, imm(after), {0x89, 0x0D}, at})},
        {"xchg [at], ecx", cat({{0xB9}, imm(after), {0x87, 0x0D}, at})},
        {"lock cmpxchg [at], ecx", cat({{0xB8}, imm(before), {0xB9}, imm(after),
                                        {0xF0, 0x0F, 0xB1, 0x0D}, at})},
        {"lock xor [at], imm32", cat({{0xF0, 0x81, 0x35}, at, imm(before ^ after)})},
        {"lock cmpxchg8b", cat({{0xB8}, imm(before), {0xBA, 0xCC, 0xCC, 0xCC, 0xCC, 0xBB}, imm(after),
                                {0xB9, 0xCC, 0xCC, 0xCC, 0xCC, 0xF0, 0x0F, 0xC7, 0x0D}, at})},
    };
    for (const Tier tier : {Tier::First, Tier::Optimizing}) {
        for (const auto& store : stores) {
            for (const int warm : {0, 1}) {
                SCOPED_TRACE(::testing::Message() << store.name << (tier == Tier::First ? ", tier 0" : ", tier 1")
                                                  << (warm ? ", parts have run" : ""));
                use(tier);
                renew();
                put(kProgram, Bytes(kProgramSize, 0xCC));
                put(kProgram, {0xFF, 0x96, 0x00, 0x01, 0x00, 0x00, 0xC3});
                ASSERT_TRUE(m_memory->write_u32(kData + kFunctions, static_cast<u32>(stub)));
                put(stub, cat({{0xB8, 7, 0, 0, 0, 0x90}, rel5(0xE8, stub + 6, r), rel5(0xE9, jump, first)}));
                put(r, {0xC3});
                put(first, cat({store.code, {0xB8}, imm(static_cast<u32>(stub)), {0xFF, 0xE0}}));
                put(second, {0xBA, 2, 0, 0, 0, 0xC3});
                if (warm != 0) {
                    for (const GuestAddr a : {second, first, r, stub}) (void)translation(a);
                }
                for (int run = 0; run < 3; ++run) {
                    const Outcome got = execute(initial(kProgram));
                    EXPECT_TRUE(got.finished);
                    EXPECT_LT(got.entries, 50u);
                    EXPECT_EQ(got.cpu.gpr.get32(EDX), 2u);
                    EXPECT_EQ(got.cpu.gpr.get32(EAX), 7u);
                }
            }
        }
    }
}

}  // namespace
