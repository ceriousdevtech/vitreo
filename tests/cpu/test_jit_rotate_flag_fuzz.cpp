// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Seeded differential fuzz of ROL/ROR, with the memory-by-immediate forms
// lowered natively (rotate_lowering_override.hpp), against the interpreter.
//
// Each case is a short program: flag producers, one to three rotates of 8- to
// 64-bit memory or register operands by an immediate, CL or 1, and flag
// consumers between and after them, sometimes ending in a Jcc diamond whose
// two arms write different markers. Both engines run it from the same state
// until RIP reaches its end; the JIT is entered one block at a time as the
// dispatcher would. GPRs, RIP, CF/PF/ZF/SF/OF and the whole mapped region must
// then match. AF is compared, in the flags and in what PUSHF and LAHF saved,
// only where the last writer before that point defines it: shifts and the
// logical ops leave it undefined (Intel SDM Vol. 2), rotates leave it alone.
//
// VITREO_TEST_ROTATE_FUZZ_ITERATIONS=<n> runs n cases per test instead of the
// default; VITREO_TEST_ROTATE_FUZZ_SEED=<s> replaces the base seed. Case i
// uses seed base + i, so a reported case reruns alone with SEED set to its
// seed and ITERATIONS=1.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "core/cpu/decode/decoder.hpp"
#include "core/cpu/interpreter/interpreter.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/rotate_lowering_override.hpp"
#include "core/memory/guest_memory.hpp"
#include "jit_dispatch_execute.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;

namespace {

constexpr GuestAddr kRegion = 0x1000;
constexpr usize kRegionSize = 0x10000;
constexpr GuestAddr kCode = 0x1000;
constexpr GuestAddr kData = 0x9000;
constexpr usize kDataSize = 0x100;
constexpr u64 kStackTop = 0x10000;
constexpr u8 kMarkerDisp = 0x7F;

constexpr u64 kFlagAf = 0x10;
constexpr u64 kComparedFlags = 0x8C5;  // CF PF ZF SF OF
constexpr u64 kSeededFlags = kComparedFlags | kFlagAf;

constexpr u64 kDefaultSeed = 0x524F54465A5A0000ull;
constexpr u64 kDefaultIterations = 300;

// Register roles. RBX holds kData and every memory operand is [rbx+disp8].
// RAX is written only by LAHF and RBP only by POP after PUSHF, so the AF bit
// they hold can be masked when it is undefined. RSP stays balanced.
constexpr u8 kRax = 0;
constexpr u8 kRcx = 1;
constexpr u8 kRbx = 3;
constexpr u8 kRsp = 4;
constexpr u8 kRbp = 5;

const char* const kCcNames[16] = {"o", "no", "b", "ae", "e", "ne", "be", "a",
                                  "s", "ns", "p", "np", "l", "ge", "le", "g"};

std::string hex(u64 v) {
    std::ostringstream out;
    out << "0x" << std::hex << v;
    return out.str();
}

std::string reg_name(u8 reg, u8 width) {
    static const char* const bytes[8] = {"al", "cl", "dl", "bl",
                                         "ah", "ch", "dh", "bh"};
    static const char* const quads[16] = {
        "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
    if (width == 1) return bytes[reg & 7];
    std::string name = quads[reg & 15];
    if (width == 8) return name;
    if (reg >= 8) return name + (width == 4 ? "d" : "w");
    name = name.substr(1);
    return width == 4 ? "e" + name : name;
}

u64 env_u64(const char* name, u64 fallback) {
    const char* v = std::getenv(name);
    if (v == nullptr || *v == '\0') return fallback;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(v, &end, 0);
    return (end != v && *end == '\0') ? parsed : fallback;
}

class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : m_name(name) {
        if (const char* prev = std::getenv(name)) m_prev = prev;
        setenv(name, value, 1);
    }
    ~ScopedEnv() {
        if (m_prev) setenv(m_name, m_prev->c_str(), 1);
        else unsetenv(m_name);
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    const char* m_name;
    std::optional<std::string> m_prev;
};

class NativeMemoryRotates {
public:
    NativeMemoryRotates() { set_native_memory_rotate_imm_for_test(true); }
    ~NativeMemoryRotates() { set_native_memory_rotate_imm_for_test(false); }
    NativeMemoryRotates(const NativeMemoryRotates&) = delete;
    NativeMemoryRotates& operator=(const NativeMemoryRotates&) = delete;
};

// 0 or 1 compiles a block through Tier 1 (the IR) on its first compile when
// the IR gate admits it; a huge threshold keeps every compile on the stencils.
class IrTierThreshold {
public:
    explicit IrTierThreshold(int threshold) {
        JitCompiler::set_ir_tier_threshold_for_test(threshold);
    }
    ~IrTierThreshold() { JitCompiler::set_ir_tier_threshold_for_test(-1); }
    IrTierThreshold(const IrTierThreshold&) = delete;
    IrTierThreshold& operator=(const IrTierThreshold&) = delete;
};

constexpr int kStencilsOnly = 1 << 30;
constexpr int kIrFirst = 0;

struct Segment {
    GuestAddr start;
    GuestAddr end;
};

struct Program {
    std::vector<u8> code;
    std::vector<std::string> listing;
    // The blocks the dispatcher would see; both engines stop at `end`.
    std::vector<Segment> segments;
    GuestAddr end{0};
    // Bits not compared because the instruction that produced them leaves
    // them undefined.
    u64 rax_ignored{0};
    u64 rbp_ignored{0};
    u8 stack_slot_ignored{0};
    u64 flags_compared{kComparedFlags};
};

struct Rm {
    bool mem;
    u8 reg;
    u8 disp;
};

class ProgramBuilder {
public:
    ProgramBuilder(u64 seed, bool x64) : m_rng(seed), m_x64(x64) {}

    void seed_state(CpuState& cpu);
    std::vector<u8> data_image();
    Program build();

private:
    u32 below(u32 n) { return static_cast<u32>(m_rng() % n); }
    bool chance(u32 percent) { return below(100) < percent; }
    u64 value();
    u8 width() { return static_cast<u8>(1u << below(m_x64 ? 4 : 3)); }
    u8 wide_width() { return static_cast<u8>(2u << below(m_x64 ? 3 : 2)); }
    u8 byte_reg() {
        static const u8 regs[] = {1, 2, 5, 6};  // CL DL CH DH, never with REX
        return regs[below(4)];
    }
    u8 wide_reg() {
        static const u8 regs[] = {1, 2, 6, 7, 8, 9, 10, 11};
        return regs[below(m_x64 ? 8 : 4)];
    }
    u8 reg_for(u8 w) { return w == 1 ? byte_reg() : wide_reg(); }
    Rm reg_operand(u8 w) { return {false, reg_for(w), 0}; }
    Rm mem_operand(u8 w) {
        return {true, 0, static_cast<u8>(below(0x78u - w))};
    }
    u8 cc() { return static_cast<u8>(chance(50) ? below(4) : below(16)); }
    u8 rotate_count(u8 bits);

    std::string rm_name(const Rm& rm, u8 w) const;
    void emit(u8 b) { m_program.code.push_back(b); }
    void emit_rm(std::initializer_list<u8> opcode, u8 w, u8 reg_field,
                 const Rm& rm);
    void note(std::string text) { m_program.listing.push_back(std::move(text)); }

    void producer();
    void neutral();
    void rotate();
    void consumer();
    void diamond();

    std::mt19937_64 m_rng;
    bool m_x64;
    Program m_program;
    bool m_af_defined{true};
};

u64 ProgramBuilder::value() {
    switch (below(6)) {
    case 0: return 0;
    case 1: return ~u64{0};
    case 2: return u64{1} << below(64);
    case 3: return ~(u64{1} << below(64));
    case 4: return below(256);
    default: return m_rng();
    }
}

void ProgramBuilder::seed_state(CpuState& cpu) {
    if (m_x64) cpu.init_long_mode();
    else cpu.init_protected_mode();
    for (u8 r = 0; r < (m_x64 ? 16 : 8); ++r) {
        const u64 v = (r == kRcx && chance(50)) ? below(80) : value();
        if (m_x64) cpu.gpr.set64(r, v);
        else cpu.gpr.set32(r, static_cast<u32>(v));
    }
    if (m_x64) {
        cpu.gpr.set64(kRsp, kStackTop);
        cpu.gpr.set64(kRbx, kData);
    } else {
        cpu.gpr.set32(kRsp, static_cast<u32>(kStackTop));
        cpu.gpr.set32(kRbx, static_cast<u32>(kData));
    }
    cpu.flags.rflags = (cpu.flags.rflags & ~kSeededFlags) |
                       (m_rng() & kSeededFlags);
    cpu.rip = kCode;
}

std::vector<u8> ProgramBuilder::data_image() {
    std::vector<u8> data(kDataSize);
    for (usize i = 0; i < kDataSize; i += 8) {
        const u64 v = value();
        for (usize b = 0; b < 8; ++b) data[i + b] = static_cast<u8>(v >> (8 * b));
    }
    return data;
}

// Counts from every class the masking and the OF rule distinguish: zero, one,
// 2..width-1, width..31, 32..63, past 63, and whole turns of the operand.
u8 ProgramBuilder::rotate_count(u8 bits) {
    switch (below(8)) {
    case 0: return 0;
    case 1: return 1;
    case 2:
    case 3: return static_cast<u8>(2 + below(bits - 2u));
    case 4:
        return static_cast<u8>(bits < 32 ? bits + below(32u - bits)
                                         : 2 + below(30));
    case 5: return static_cast<u8>(32 + below(32));
    case 6: return static_cast<u8>(64 + below(192));
    default: {
        const u32 turns = bits >= 32 ? 1 : 32u / bits - 1;
        return static_cast<u8>(bits * (1 + below(turns)));
    }
    }
}

std::string ProgramBuilder::rm_name(const Rm& rm, u8 w) const {
    if (!rm.mem) return reg_name(rm.reg, w);
    static const char* const sizes[9] = {"", "byte", "word", "", "dword",
                                         "", "",     "",     "qword"};
    return std::string(sizes[w]) + (m_x64 ? " [rbx+" : " [ebx+") +
           hex(rm.disp) + "]";
}

void ProgramBuilder::emit_rm(std::initializer_list<u8> opcode, u8 w,
                             u8 reg_field, const Rm& rm) {
    if (w == 2) emit(0x66);
    u8 rex = 0x40;
    if (w == 8) rex |= 0x08;
    if (reg_field >= 8) rex |= 0x04;
    if (!rm.mem && rm.reg >= 8) rex |= 0x01;
    if (rex != 0x40) emit(rex);
    for (const u8 b : opcode) emit(b);
    if (rm.mem) {
        emit(static_cast<u8>(0x40 | ((reg_field & 7) << 3) | kRbx));
        emit(rm.disp);
    } else {
        emit(static_cast<u8>(0xC0 | ((reg_field & 7) << 3) | (rm.reg & 7)));
    }
}

void ProgramBuilder::producer() {
    static const char* const alu_names[6] = {"add", "or",  "and",
                                             "sub", "xor", "cmp"};
    static const u8 alu_digits[6] = {0, 1, 4, 5, 6, 7};
    const u8 w = width();
    const Rm dst = chance(25) ? mem_operand(w) : reg_operand(w);
    const u32 alu = below(6);
    switch (below(5)) {
    case 0: {
        const u8 src = reg_for(w);
        emit_rm({static_cast<u8>(alu_digits[alu] * 8 + (w == 1 ? 0 : 1))}, w,
                src, dst);
        note(std::string(alu_names[alu]) + " " + rm_name(dst, w) + ", " +
             reg_name(src, w));
        m_af_defined = alu_digits[alu] != 1 && alu_digits[alu] != 4 &&
                       alu_digits[alu] != 6;
        break;
    }
    case 1: {
        const u8 imm = static_cast<u8>(below(256));
        emit_rm({static_cast<u8>(w == 1 ? 0x80 : 0x83)}, w, alu_digits[alu],
                dst);
        emit(imm);
        note(std::string(alu_names[alu]) + " " + rm_name(dst, w) + ", " +
             hex(imm));
        m_af_defined = alu_digits[alu] != 1 && alu_digits[alu] != 4 &&
                       alu_digits[alu] != 6;
        break;
    }
    case 2: {
        const bool dec = chance(50);
        emit_rm({static_cast<u8>(w == 1 ? 0xFE : 0xFF)}, w, dec ? 1 : 0, dst);
        note(std::string(dec ? "dec " : "inc ") + rm_name(dst, w));
        m_af_defined = true;
        break;
    }
    case 3: {
        const Rm reg = reg_operand(w);
        const u8 count = static_cast<u8>(chance(80) ? below(w == 8 ? 64 : 32)
                                                    : below(256));
        emit_rm({static_cast<u8>(w == 1 ? 0xC0 : 0xC1)}, w, 4, reg);
        emit(count);
        note("shl " + rm_name(reg, w) + ", " + std::to_string(count));
        m_af_defined = false;
        break;
    }
    default: {
        const Rm reg = reg_operand(w);
        emit_rm({static_cast<u8>(w == 1 ? 0xD0 : 0xD1)}, w, 4, reg);
        note("shl " + rm_name(reg, w) + ", 1");
        m_af_defined = false;
        break;
    }
    }
}

void ProgramBuilder::neutral() {
    if (chance(50)) {
        const u8 w = width();
        const Rm dst = reg_operand(w);
        const u8 src = reg_for(w);
        emit_rm({static_cast<u8>(w == 1 ? 0x88 : 0x89)}, w, src, dst);
        note("mov " + rm_name(dst, w) + ", " + reg_name(src, w));
        return;
    }
    const u8 w = (m_x64 && chance(50)) ? 8 : 4;
    const u8 dst = wide_reg();
    const Rm src = mem_operand(1);
    emit_rm({0x8D}, w, dst, src);
    note("lea " + reg_name(dst, w) + ", [" + (m_x64 ? "rbx+" : "ebx+") +
         hex(src.disp) + "]");
}

void ProgramBuilder::rotate() {
    const u8 w = width();
    const u8 bits = static_cast<u8>(w * 8);
    const bool rol = chance(50);
    const Rm dst = chance(75) ? mem_operand(w) : reg_operand(w);
    const std::string name =
        std::string(rol ? "rol " : "ror ") + rm_name(dst, w) + ", ";
    const u32 form = below(100);
    if (form < 75) {
        const u8 count = rotate_count(bits);
        emit_rm({static_cast<u8>(w == 1 ? 0xC0 : 0xC1)}, w, rol ? 0 : 1, dst);
        emit(count);
        note(name + std::to_string(count));
    } else if (form < 90) {
        emit_rm({static_cast<u8>(w == 1 ? 0xD2 : 0xD3)}, w, rol ? 0 : 1, dst);
        note(name + "cl");
    } else {
        emit_rm({static_cast<u8>(w == 1 ? 0xD0 : 0xD1)}, w, rol ? 0 : 1, dst);
        note(name + "1 (D0/D1 form)");
    }
}

void ProgramBuilder::consumer() {
    switch (below(6)) {
    case 0:
        emit(0x9C);
        emit(static_cast<u8>(0x58 + kRbp));
        note(m_x64 ? "pushfq; pop rbp" : "pushfd; pop ebp");
        m_program.rbp_ignored = m_af_defined ? 0 : kFlagAf;
        m_program.stack_slot_ignored = m_af_defined ? 0 : kFlagAf;
        break;
    case 1:
        emit(0x9F);
        note("lahf");
        m_program.rax_ignored = m_af_defined ? 0 : kFlagAf << 8;
        break;
    case 2: {
        const bool adc = chance(50);
        const u8 w = (m_x64 && chance(50)) ? 8 : 4;
        const Rm dst = reg_operand(w);
        const u8 imm = static_cast<u8>(below(256));
        emit_rm({0x83}, w, adc ? 2 : 3, dst);
        emit(imm);
        note(std::string(adc ? "adc " : "sbb ") + rm_name(dst, w) + ", " +
             hex(imm));
        m_af_defined = true;
        break;
    }
    case 3: {
        const u8 w = wide_width();
        const u8 c = cc();
        const u8 dst = wide_reg();
        const Rm src = reg_operand(w);
        emit_rm({0x0F, static_cast<u8>(0x40 + c)}, w, dst, src);
        note(std::string("cmov") + kCcNames[c] + " " + reg_name(dst, w) +
             ", " + rm_name(src, w));
        break;
    }
    default: {
        static const u8 of_cf_zf[3] = {0, 2, 4};
        const u8 c = chance(50) ? of_cf_zf[below(3)] : cc();
        const Rm dst = reg_operand(1);
        emit_rm({0x0F, static_cast<u8>(0x90 + c)}, 1, 0, dst);
        note(std::string("set") + kCcNames[c] + " " + rm_name(dst, 1));
        break;
    }
    }
}

// jcc T; mov byte [rbx+7f], 0x11; jmp E; T: mov byte [rbx+7f], 0x22; E:
void ProgramBuilder::diamond() {
    const u8 c = cc();
    emit(static_cast<u8>(0x70 + c));
    emit(0x06);
    static const u8 fallthrough_arm[] = {0xC6, 0x43, kMarkerDisp, 0x11,
                                         0xEB, 0x04};
    static const u8 taken_arm[] = {0xC6, 0x43, kMarkerDisp, 0x22};
    const GuestAddr fallthrough = kCode + m_program.code.size();
    for (const u8 b : fallthrough_arm) emit(b);
    const GuestAddr taken = kCode + m_program.code.size();
    for (const u8 b : taken_arm) emit(b);
    const GuestAddr end = kCode + m_program.code.size();
    note(std::string("j") + kCcNames[c] + " T; mov byte [bx+0x7f], 0x11; "
         "jmp E; T: mov byte [bx+0x7f], 0x22; E:");
    m_program.segments.push_back({kCode, fallthrough});
    m_program.segments.push_back({fallthrough, taken});
    m_program.segments.push_back({taken, end});
}

Program ProgramBuilder::build() {
    const u32 rotates = 1 + below(3);
    for (u32 i = 0; i < rotates; ++i) {
        for (u32 j = below(3); j > 0; --j) {
            if (chance(20)) neutral();
            else producer();
        }
        rotate();
        if (i + 1 < rotates && chance(40)) consumer();
    }
    if (chance(15)) neutral();
    for (u32 j = 1 + below(2); j > 0; --j) consumer();
    if (chance(50)) diamond();
    else m_program.segments.push_back({kCode, kCode + m_program.code.size()});
    m_program.end = kCode + m_program.code.size();
    if (m_af_defined) m_program.flags_compared |= kFlagAf;
    emit(0xF4);  // HLT: neither engine may run past the end
    return std::move(m_program);
}

BasicBlock decode_block(GuestMemory& memory, GuestAddr start, GuestAddr end,
                        bool x64) {
    BasicBlock block;
    block.start_addr = start;
    block.is_64bit = x64;
    std::vector<u8> bytes(end - start);
    if (!memory.read_bytes(start, bytes.data(), bytes.size())) return block;
    MemoryByteReader reader(bytes.data(), bytes.size());
    while (reader.remaining() > 0) {
        DecodedInstruction inst;
        if (decode_instruction(reader,
                               x64 ? DecodeMode::Mode64 : DecodeMode::Mode32,
                               inst) != DecodeError::Success) {
            break;
        }
        block.instructions.push_back(inst);
    }
    block.byte_length = static_cast<u32>(reader.position());
    block.instruction_count = static_cast<u32>(block.instructions.size());
    return block;
}

std::string run_interpreter(GuestMemory& memory, const Program& program,
                            CpuState& cpu) {
    Interpreter interp(cpu, memory);
    for (int steps = 0; cpu.rip != program.end; ++steps) {
        if (steps == 64) return "interpreter did not reach the end";
        const ExecResult r = interp.step();
        if (r != ExecResult::Continue && r != ExecResult::Branch) {
            return "interpreter stopped (ExecResult " +
                   std::to_string(static_cast<int>(r)) + ") at " +
                   hex(cpu.rip);
        }
    }
    return {};
}

std::string run_jit(GuestMemory& memory, const Program& program, bool x64,
                    CpuState& cpu, usize& tier1_blocks) {
    std::vector<std::unique_ptr<BasicBlock>> blocks;
    JitCompiler jit(memory);
    for (int hops = 0; cpu.rip != program.end; ++hops) {
        if (hops == 16) return "JIT did not reach the end";
        const Segment* segment = nullptr;
        for (const Segment& s : program.segments) {
            if (cpu.rip >= s.start && cpu.rip < s.end) segment = &s;
        }
        if (segment == nullptr) return "JIT left the program at " + hex(cpu.rip);
        blocks.push_back(std::make_unique<BasicBlock>(
            decode_block(memory, cpu.rip, segment->end, x64)));
        if (blocks.back()->instruction_count == 0) {
            return "no instruction decoded at " + hex(cpu.rip);
        }
        CompiledBlock* compiled = jit.compile(*blocks.back());
        if (compiled == nullptr) return "JIT declined the block at " + hex(cpu.rip);
        if (jit.ir_emit_active()) ++tier1_blocks;
        const JitExecResult r = test::execute_like_dispatcher(jit, *compiled, cpu);
        if (r != JitExecResult::Continue) {
            return "JIT stopped (JitExecResult " +
                   std::to_string(static_cast<int>(r)) + ") at " + hex(cpu.rip);
        }
        if (cpu.pending_raise.active) return "JIT raised at " + hex(cpu.rip);
    }
    return {};
}

std::vector<std::string> compare(const Program& program, bool x64,
                                 const CpuState& interp, const CpuState& jit,
                                 const std::vector<u8>& interp_mem,
                                 const std::vector<u8>& jit_mem) {
    std::vector<std::string> diffs;
    for (u8 r = 0; r < (x64 ? 16 : 8); ++r) {
        u64 ignored = 0;
        if (r == kRax) ignored = program.rax_ignored;
        if (r == kRbp) ignored = program.rbp_ignored;
        const u64 a = (x64 ? interp.gpr.get64(r) : interp.gpr.get32(r)) & ~ignored;
        const u64 b = (x64 ? jit.gpr.get64(r) : jit.gpr.get32(r)) & ~ignored;
        if (a != b) {
            diffs.push_back(reg_name(r, x64 ? 8 : 4) + ": interp=" + hex(a) +
                            " jit=" + hex(b));
        }
    }
    if (interp.rip != jit.rip) {
        diffs.push_back("rip: interp=" + hex(interp.rip) + " jit=" + hex(jit.rip));
    }
    static const struct { u64 bit; const char* name; } flags[] = {
        {0x1, "CF"}, {0x4, "PF"}, {0x10, "AF"}, {0x40, "ZF"}, {0x80, "SF"},
        {0x800, "OF"}};
    for (const auto& f : flags) {
        if ((program.flags_compared & f.bit) == 0) continue;
        const bool a = (interp.flags.rflags & f.bit) != 0;
        const bool b = (jit.flags.rflags & f.bit) != 0;
        if (a != b) {
            diffs.push_back(std::string(f.name) + ": interp=" +
                            std::to_string(a) + " jit=" + std::to_string(b));
        }
    }
    const GuestAddr pushed_flags = kStackTop - (x64 ? 8 : 4);
    usize memory_diffs = 0;
    for (usize i = 0; i < interp_mem.size(); ++i) {
        const GuestAddr addr = kRegion + i;
        const u8 ignored = addr == pushed_flags ? program.stack_slot_ignored : 0;
        const u8 a = interp_mem[i] & static_cast<u8>(~ignored);
        const u8 b = jit_mem[i] & static_cast<u8>(~ignored);
        if (a == b) continue;
        if (++memory_diffs <= 8) {
            diffs.push_back("mem[" + hex(addr) + "]: interp=" + hex(a) +
                            " jit=" + hex(b));
        }
    }
    if (memory_diffs > 8) {
        diffs.push_back(std::to_string(memory_diffs - 8) + " more memory bytes");
    }
    return diffs;
}

std::string describe(u64 seed, bool x64, const char* tier,
                     const Program& program, const CpuState& initial,
                     const std::string& interp_error,
                     const std::string& jit_error,
                     const std::vector<std::string>& diffs) {
    std::ostringstream out;
    out << (x64 ? "x64" : "x86") << " " << tier << " case seed " << hex(seed)
        << "\n  bytes:";
    for (GuestAddr i = 0; kCode + i < program.end; ++i) {
        out << ' ' << std::hex << (program.code[i] < 0x10 ? "0" : "")
            << static_cast<unsigned>(program.code[i]) << std::dec;
    }
    out << "\n  program:";
    for (const std::string& line : program.listing) out << "\n    " << line;
    out << "\n  initial: rflags=" << hex(initial.flags.rflags);
    for (u8 r = 0; r < (x64 ? 16 : 8); ++r) {
        out << ' ' << reg_name(r, x64 ? 8 : 4) << '='
            << hex(x64 ? initial.gpr.get64(r) : initial.gpr.get32(r));
    }
    if (!interp_error.empty()) out << "\n  " << interp_error;
    if (!jit_error.empty()) out << "\n  " << jit_error;
    for (const std::string& d : diffs) out << "\n  " << d;
    out << "\n  rerun: VITREO_TEST_ROTATE_FUZZ_SEED=" << hex(seed)
        << " VITREO_TEST_ROTATE_FUZZ_ITERATIONS=1";
    return out.str();
}

class RotateFlagFuzz {
public:
    RotateFlagFuzz(bool x64, const char* tier) : m_x64(x64), m_tier(tier) {
        EXPECT_TRUE(m_memory.map_region(kRegion, kRegionSize,
                                        MemoryProtection::ReadWriteExecute));
    }

    /// Runs one case; the report when the engines disagree.
    std::optional<std::string> run_case(u64 seed) {
        ProgramBuilder builder(seed, m_x64);
        CpuState initial;
        builder.seed_state(initial);
        const std::vector<u8> data = builder.data_image();
        const Program program = builder.build();

        std::vector<u8> image(kRegionSize, 0);
        std::copy(program.code.begin(), program.code.end(),
                  image.begin() + (kCode - kRegion));
        std::copy(data.begin(), data.end(), image.begin() + (kData - kRegion));

        if (!m_memory.write_bytes(kRegion, image.data(), image.size())) {
            return std::string("cannot write the guest image");
        }
        CpuState icpu = initial;
        const std::string interp_error = run_interpreter(m_memory, program, icpu);
        icpu.materialize_lazy_flags();
        std::vector<u8> interp_mem(kRegionSize);
        if (!m_memory.read_bytes(kRegion, interp_mem.data(), interp_mem.size()) ||
            !m_memory.write_bytes(kRegion, image.data(), image.size())) {
            return std::string("cannot reset the guest image");
        }
        CpuState jcpu = initial;
        const std::string jit_error =
            run_jit(m_memory, program, m_x64, jcpu, m_tier1_blocks);
        jcpu.materialize_lazy_flags();
        std::vector<u8> jit_mem(kRegionSize);
        if (!m_memory.read_bytes(kRegion, jit_mem.data(), jit_mem.size())) {
            return std::string("cannot read the guest image");
        }

        std::vector<std::string> diffs;
        if (interp_error.empty() && jit_error.empty()) {
            diffs = compare(program, m_x64, icpu, jcpu, interp_mem, jit_mem);
            if (diffs.empty()) return std::nullopt;
        }
        return describe(seed, m_x64, m_tier, program, initial, interp_error,
                        jit_error, diffs);
    }

    /// Runs the configured number of cases and fails on any divergence.
    void run_all() {
        const u64 base = env_u64("VITREO_TEST_ROTATE_FUZZ_SEED", kDefaultSeed);
        const u64 count = env_u64("VITREO_TEST_ROTATE_FUZZ_ITERATIONS",
                                  kDefaultIterations);
        u64 failures = 0;
        for (u64 i = 0; i < count; ++i) {
            const std::optional<std::string> report = run_case(base + i);
            if (report && ++failures <= 5) ADD_FAILURE() << *report;
        }
        EXPECT_EQ(failures, 0u) << failures << " of " << count
                                << " cases diverged (first five reported)";
        std::printf("[rotate-fuzz] %s %s: %llu cases from seed %s, %zu Tier 1 "
                    "blocks\n", m_x64 ? "x64" : "x86", m_tier,
                    static_cast<unsigned long long>(count), hex(base).c_str(),
                    static_cast<usize>(m_tier1_blocks));
    }

    usize tier1_blocks() const { return m_tier1_blocks; }

private:
    bool m_x64;
    const char* m_tier;
    GuestMemory m_memory;
    usize m_tier1_blocks{0};
};

std::vector<u8> memory_rotate_imm(bool x64, u8 width, bool rol, u8 count) {
    std::vector<u8> code;
    if (width == 2) code.push_back(0x66);
    if (x64 && width == 8) code.push_back(0x48);
    code.push_back(static_cast<u8>(width == 1 ? 0xC0 : 0xC1));
    code.push_back(static_cast<u8>(0x40 | (rol ? 0 : 0x08) | kRbx));
    code.push_back(0x10);
    code.push_back(count);
    return code;
}

}  // namespace

// The production default delegates these forms; the override must make every
// width lower natively, or the fuzz below would only test the delegate.
TEST(JitRotateFlagFuzz, OverrideLowersMemoryRotateByImmediateNatively) {
    ScopedEnv no_delegate("VITREO_JIT_NO_DELEGATE", "1");
    IrTierThreshold stencils(kStencilsOnly);
    for (const bool x64 : {false, true}) {
        GuestMemory memory;
        ASSERT_TRUE(memory.map_region(kRegion, kRegionSize,
                                      MemoryProtection::ReadWriteExecute));
        static const u8 widths[] = {1, 2, 4, 8};
        for (const u8 width : widths) {
            if (width == 8 && !x64) continue;
            for (const bool rol : {true, false}) {
                SCOPED_TRACE(testing::Message()
                             << (x64 ? "x64 " : "x86 ") << (rol ? "rol" : "ror")
                             << " width=" << int(width) * 8);
                const std::vector<u8> code = memory_rotate_imm(x64, width, rol, 3);
                ASSERT_TRUE(memory.write_bytes(kCode, code.data(), code.size()));
                const BasicBlock block =
                    decode_block(memory, kCode, kCode + code.size(), x64);
                ASSERT_EQ(block.instruction_count, 1u);
                {
                    JitCompiler jit(memory);
                    const CompiledBlock* compiled = jit.compile(block);
                    EXPECT_TRUE(compiled == nullptr || compiled->native_insns == 0)
                        << "lowered natively without the override";
                }
                NativeMemoryRotates native;
                JitCompiler jit(memory);
                const CompiledBlock* compiled = jit.compile(block);
                ASSERT_NE(compiled, nullptr);
                EXPECT_EQ(compiled->native_insns, 1u);
                EXPECT_EQ(compiled->delegate_insns, nullptr);
            }
        }
    }
}

TEST(JitRotateFlagFuzz, X86StencilsMatchInterpreter) {
    NativeMemoryRotates native;
    IrTierThreshold stencils(kStencilsOnly);
    RotateFlagFuzz(false, "stencils").run_all();
}

TEST(JitRotateFlagFuzz, X64StencilsMatchInterpreter) {
    NativeMemoryRotates native;
    IrTierThreshold stencils(kStencilsOnly);
    RotateFlagFuzz(true, "stencils").run_all();
}

// Tier 1 declines a block it cannot lower and the stencils compile it
// instead, so some of these cases still run on the stencils.
TEST(JitRotateFlagFuzz, X64Tier1MatchesInterpreter) {
    NativeMemoryRotates native;
    IrTierThreshold tier1(kIrFirst);
    RotateFlagFuzz fuzz(true, "tier1");
    fuzz.run_all();
    EXPECT_GT(fuzz.tier1_blocks(), 0u)
        << "no block reached Tier 1: the IR gate is closed "
           "(VITREO_JIT_IR) or Tier 1 declined every generated block";
}
