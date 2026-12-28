// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Seeded differential fuzz of the x86-64 integer flag machinery: the
// interpreter against JIT Tier 0 (stencils), Tier 1 (block IR) and a mixed
// arm that picks the tier per block, so lazy-flag records and NZCV kinds cross
// tier boundaries.
//
// Each case is a random straight-line program of 4 to 25 instructions:
// ADD/OR/ADC/SBB/AND/SUB/XOR/CMP (r/m,r; r,r/m; r/m,imm8/imm32; accumulator
// forms; same-register idioms such as SBB r,r and XOR r,r), TEST, INC/DEC,
// NEG/NOT, SHL/SHR/SAR/ROL/ROR by 1, imm and CL, IMUL (2- and 3-operand),
// CLC/STC/CMC/SAHF, MOV/MOVZX/LEA/MOV imm, and the consumers CMOVcc, SETcc,
// ADC/SBB, PUSHFQ+POP, LAHF and Jcc diamonds whose arms write different
// markers. Operands are registers (pinned RAX..RDI, RBP, R8-R11 and the
// CpuState-resident R12-R15), [rbx+disp8], [rip+disp32] and, read only,
// [rsi+disp8] on a read-only page. Programs are split into the blocks the
// dispatcher would see at every branch, plus up to three artificial splits
// (block-size cut-offs), so flags also flow across block exits.
//
// A share of the cases (VITREO_TEST_FLAG_FUZZ_FAULTS percent, default 15)
// carries one faulting instruction: a write to the read-only page or a read
// of an unmapped page (including CMOVcc from memory whose condition is
// false, which must still fault). Both engines must then stop at the same RIP
// with the same fault address, GPRs, flags and memory.
//
// The Trace tests generate what the block decoder's x64 trace formation
// produces instead: forward Jccs that skip one to five instructions of the
// same block (up to three open at once), forward JMPs over one to five, SSE
// code (moves, arithmetic, compares and conversions on every kind of number,
// under a random rounding mode), bit tests, BSF/BSR, MUL, BMI2 shifts and
// LOCK, XADD and CMPXCHG among the integer code, loops back to the start of
// the program, and blocks that run on to the next other unconditional branch.
// Tier 1 takes such a trace whole when it has a lowering for every
// instruction; the mixed-tier compiler (jit_mixed_tier.cpp) cuts any other at
// every branch target and at every instruction without one.
//
// Compared: all 16 GPRs, XMM0-15, MXCSR, RIP, CF/PF/AF/ZF/SF/OF and every
// mapped byte (code, data, read-only page, stack). A flag is compared only
// where the last writer before that point defines it (Intel SDM Vol. 2: logic
// ops leave AF undefined, shifts AF and OF past count 1, IMUL SF/ZF/AF/PF);
// consumers are only generated for conditions whose flags are all defined,
// so no undefined bit can leak into a register or memory.
//
// Knobs:
//   VITREO_TEST_FLAG_FUZZ_ITERATIONS=<n>  cases per test (default 400)
//   VITREO_TEST_FLAG_FUZZ_SEED=<s>        base seed; case i uses base + i
//                                         (each test adds its own offset;
//                                         the report prints the full seed)
//   VITREO_TEST_FLAG_FUZZ_FAULTS=<pct>    share of cases with a fault
//   VITREO_TEST_FLAG_FUZZ_COVERAGE=1      print generated-form counts
//   VITREO_TEST_FLAG_FUZZ_KNOWN_BUGS=1    also generate the shapes of the
//                                         known divergences listed below
//
// Known divergences excluded from the default run
// so it gates regressions; KNOWN_BUGS=1 puts them back:
//   B1 interpreter: CMOVcc r, m whose condition is false did not read the
//      memory operand, so an unmapped source did not fault. The JIT (and
//      hardware, Intel SDM Vol. 2 CMOVcc) does. Fixed by
//      VITREO_INTERP_CMOV_ALWAYS_READ (default on); generated again unless
//      that switch is 0.
//   B2 JIT tier 0 and tier 1: a fault in an instruction with a 16-bit memory
//      operand reports RIP = an earlier instruction (block start or the
//      previous one) although the earlier instructions' effects are kept.
//   B3 JIT tier 0 and tier 1: a read-modify-write ALU/INC/DEC/NEG/shift
//      whose memory store faults (read-only page) leaves its OWN flag result
//      visible at the fault instead of the flags before it (seeds
//      0x464c4148465a0091 tier 0, 0x464c4149465a0101 tier 1).
//   B4 tier 1 (rare, long runs only, not excluded): a fault after IMUL,
//      SHR r64 by CL or ROL r8 by 1 restores a wrong CF/OF (seeds
//      0x464c4149465a0c8b, 0x464c4149465a0f3f, 0x464c414b465a0e9b with
//      ITERATIONS=5000).
// A reported case reruns alone with SEED set to the printed seed,
// ITERATIONS=1 and VITREO_TEST_FLAG_FUZZ_RAW_SEED=1 (no per-test offset).
// Production switches (VITREO_JIT_*) apply as usual, so a lowering change is
// fuzzed by running this binary with its switch set.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/cpu/decode/decoder.hpp"
#include "core/cpu/interpreter/interpreter.hpp"
#include "core/cpu/jit/direct_access.hpp"
#include "core/cpu/jit/ir/ir_frontend_internal.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/math/host_fenv.hpp"
#include "core/memory/guest_memory.hpp"
#include "jit_dispatch_execute.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;

namespace {

/// An address of the layout below, which a view run moves into the JIT view.
GuestAddr s_base = 0;
struct Place {
    GuestAddr offset;
    operator GuestAddr() const { return s_base + offset; }
};

constexpr Place kRegion{0x1000};
constexpr usize kRegionSize = 0xA000;   // 0x1000..0xB000 (code, data, ro page)
constexpr Place kCode{0x1000};
constexpr Place kData{0x9000};
constexpr usize kDataSize = 0x100;
constexpr Place kRo{0xA000};            // read-only page
constexpr usize kRoSize = 0x1000;
constexpr Place kStack{0xD000};         // 0xB000..0xD000 stays unmapped
constexpr usize kStackSize = 0x3000;
constexpr Place kStackTop{0x10000};
constexpr u32 kUnmappedDisp = 0x1000;   // [rsi + 0x1000 + d], d < 0x1000, is unmapped
constexpr u8 kMarkerDisp = 0x7F;
constexpr u8 kLoopDisp = 0x7E;
constexpr u32 kRipWindow = 0x80;        // RIP-relative operands use kData+0x80..

constexpr u64 kCF = 0x1, kPF = 0x4, kAF = 0x10, kZF = 0x40, kSF = 0x80,
              kOF = 0x800;
constexpr u64 kAllFlags = kCF | kPF | kAF | kZF | kSF | kOF;
constexpr u64 kLogicDefined = kCF | kPF | kZF | kSF | kOF;
constexpr u64 kLahfFlags = kSF | kZF | kAF | kPF | kCF;

constexpr u64 kDefaultSeed = 0x464C4147465A0000ull;  // "FLAGFZ"
constexpr u64 kDefaultIterations = 400;
constexpr u64 kDefaultFaultPercent = 15;
constexpr u32 kAccessViolation = 0xC0000005u;

constexpr u8 kRax = 0, kRcx = 1, kRbx = 3, kRsp = 4, kRsi = 6;

constexpr int kStencilsOnly = 1 << 30;
constexpr int kIrFirst = 0;

const char* const kCcNames[16] = {"o", "no", "b", "ae", "e", "ne", "be", "a",
                                  "s", "ns", "p", "np", "l", "ge", "le", "g"};
constexpr u64 kCcReads[16] = {kOF,       kOF,       kCF,       kCF,
                              kZF,       kZF,       kCF | kZF, kCF | kZF,
                              kSF,       kSF,       kPF,       kPF,
                              kSF | kOF, kSF | kOF, kZF | kSF | kOF,
                              kZF | kSF | kOF};

// ALU group 1 in opcode order: op * 8 is the r/m,r opcode, op is the /digit.
const char* const kAluNames[8] = {"add", "or",  "adc", "sbb",
                                  "and", "sub", "xor", "cmp"};
constexpr u8 kAdd = 0, kOr = 1, kAdc = 2, kSbb = 3, kAnd = 4, kSub = 5,
             kXor = 6, kCmp = 7;
bool alu_is_logic(u8 op) { return op == kOr || op == kAnd || op == kXor; }

std::string hex(u64 v) {
    std::ostringstream out;
    out << "0x" << std::hex << v;
    return out.str();
}

std::string flag_names(u64 mask) {
    static const struct { u64 bit; const char* name; } flags[] = {
        {kCF, "C"}, {kPF, "P"}, {kAF, "A"}, {kZF, "Z"}, {kSF, "S"}, {kOF, "O"}};
    std::string out;
    for (const auto& f : flags) out += (mask & f.bit) ? f.name : "-";
    return out;
}

std::string reg_name(u8 reg, u8 width, bool rex = true) {
    static const char* const legacy_bytes[8] = {"al", "cl", "dl", "bl",
                                                "ah", "ch", "dh", "bh"};
    static const char* const rex_bytes[8] = {"al", "cl", "dl", "bl",
                                             "spl", "bpl", "sil", "dil"};
    static const char* const quads[16] = {
        "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
    if (width == 1) {
        if (reg >= 8) return std::string(quads[reg]) + "b";
        return rex ? rex_bytes[reg] : legacy_bytes[reg];
    }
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

class IrTierThreshold {
public:
    explicit IrTierThreshold(int threshold) {
        JitCompiler::set_ir_tier_threshold_for_test(threshold);
    }
    ~IrTierThreshold() { JitCompiler::set_ir_tier_threshold_for_test(-1); }
    IrTierThreshold(const IrTierThreshold&) = delete;
    IrTierThreshold& operator=(const IrTierThreshold&) = delete;
};

enum class Mode : u8 { Reg, Data, Rip, Ro, Unmapped };

struct Rm {
    Mode mode{Mode::Reg};
    u8 reg{0};
    u32 disp{0};
    bool mem() const { return mode != Mode::Reg; }
};

/// Where the instruction being generated may point its memory operand.
enum class Target : u8 { Normal, WriteFault, ReadFault };

struct Insn {
    GuestAddr addr;
    u64 defined_before;
    std::string text;
};

/// The functions a trace with calls calls, behind the program. Nested last.
constexpr usize kCalleeCount = 11;
struct Callee {
    const char* name;
    std::initializer_list<u8> code;
    u64 defines;
    u64 undefines;
    /// Where the code a Jcc leaves for starts: a second way out, behind the
    /// first RET. 0: it has none.
    u8 far_exit{0};
};
const Callee kCallees[kCalleeCount] = {
    {"ret", {0xC3}, 0, 0},
    {"xor eax, eax", {0x31, 0xC0, 0xC3}, kLogicDefined, kAF},
    {"add rdx, rax", {0x48, 0x01, 0xC2, 0xC3}, kAllFlags, 0},
    {"movaps xmm3, xmm1", {0x0F, 0x28, 0xD9, 0xC3}, 0, 0},
    {"push rax ; pop rdx", {0x50, 0x5A, 0xC3}, 0, 0},
    // call "add rdx, rax" ; inc rax ; ret (the CALL is patched in build_trace)
    {"nested", {0xE8, 0, 0, 0, 0, 0x48, 0xFF, 0xC0, 0xC3}, kAllFlags, 0},
    // test rax, rax ; je far ; push rbx ; sub rsp, 32 ; inc rdx ; add rsp, 32 ;
    // pop rbx ; ret ; far: dec rdx ; ret
    {"early out", {0x48, 0x85, 0xC0, 0x74, 0x0E, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0xFF,
                   0xC2, 0x48, 0x83, 0xC4, 0x20, 0x5B, 0xC3,
                   0x48, 0xFF, 0xCA, 0xC3}, kAllFlags, 0, 19},
    // push rbx ; sub rsp, 32 ; mov [rsp+8], rdx ; test eax, eax ; js far ;
    // xor eax, eax ; add rsp, 32 ; pop rbx ; ret ;
    // far: mov rbx, [rsp+8] ; lea rax, [rbx+1] ; add rsp, 32 ; pop rbx ; ret
    {"framed", {0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0x54, 0x24, 0x08, 0x85, 0xC0,
                0x78, 0x08, 0x31, 0xC0, 0x48, 0x83, 0xC4, 0x20, 0x5B, 0xC3,
                0x48, 0x8B, 0x5C, 0x24, 0x08, 0x48, 0x8D, 0x43, 0x01, 0x48, 0x83, 0xC4,
                0x20, 0x5B, 0xC3}, kAllFlags, 0, 22},
    // push rbp ; mov rbp, rsp ; sub rsp, 48 ; cmp al, dl ; jb far ; leave ; ret ;
    // far: mov [rsp+16], rax ; mov rsp, rbp ; pop rbp ; ret
    {"frame pointer", {0x55, 0x48, 0x89, 0xE5, 0x48, 0x83, 0xEC, 0x30, 0x38, 0xD0,
                       0x72, 0x02, 0xC9, 0xC3,
                       0x48, 0x89, 0x44, 0x24, 0x10, 0x48, 0x89, 0xEC, 0x5D, 0xC3},
     kAllFlags, 0, 14},
    // push rbp ; mov rbp, rsp ; movzx eax, dl ; and eax, 0x30 ; sub rsp, rax ;
    // test al, 0x10 ; je far ; mov [rsp], rdx ; mov rsp, rbp ; pop rbp ; ret ;
    // far: push rdx ; pop rax ; leave ; ret
    {"moves rsp by a register", {0x55, 0x48, 0x89, 0xE5, 0x0F, 0xB6, 0xC2, 0x83, 0xE0, 0x30,
                                 0x48, 0x29, 0xC4, 0xA8, 0x10, 0x74, 0x09, 0x48, 0x89, 0x14,
                                 0x24, 0x48, 0x89, 0xEC, 0x5D, 0xC3,
                                 0x52, 0x58, 0xC9, 0xC3}, kLogicDefined, kAF, 26},
    // push rax ; test dl, 1 ; jne far ; call "add rdx, rax" ; pop rax ; ret ;
    // far: call "xor eax, eax" ; pop rax ; ret (both CALLs are patched)
    {"calls on both ways", {0x50, 0xF6, 0xC2, 0x01, 0x75, 0x07, 0xE8, 0, 0, 0, 0, 0x58, 0xC3,
                            0xE8, 0, 0, 0, 0, 0x58, 0xC3},
     kLogicDefined, kAF, 13},
};
/// Pointers to them, for CALL [mem]: past what the program reads or writes.
constexpr Place kCalleeTable{0x9400};

struct Program {
    std::vector<u8> code;
    std::vector<Insn> insns;
    std::vector<GuestAddr> block_ends;  // sorted, unique; includes `end`
    std::vector<std::string> forms;     // one coverage tag per instruction
    GuestAddr end{0};
    std::array<GuestAddr, kCalleeCount> callees{};  // build_trace(calls) only
    std::vector<GuestAddr> detours;  // likewise: out-of-line code, returns first
    u64 defined_at_end{kAllFlags};
    bool has_fault{false};
    u32 mxcsr_ignored{0};               // sticky bits the tiers may differ in

    u64 defined_before(GuestAddr addr) const {
        for (const Insn& i : insns) {
            if (i.addr == addr) return i.defined_before;
        }
        return 0;
    }
};

class ProgramBuilder {
public:
    ProgramBuilder(u64 seed, u32 fault_percent, bool known_bugs = false)
        : m_rng(seed), m_fault_percent(fault_percent), m_known_bugs(known_bugs) {}

    void seed_state(CpuState& cpu);
    static void seed_sse_state(CpuState& cpu, u64 seed);
    std::vector<u8> data_image();
    Program build();
    Program build_trace(bool calls = false);

private:
    u32 below(u32 n) { return n == 0 ? 0 : static_cast<u32>(m_rng() % n); }
    bool chance(u32 percent) { return below(100) < percent; }
    template <usize N>
    u8 pick(const u8 (&set)[N]) { return set[below(N)]; }
    u64 value();
    u64 imm_value();
    u8 width() {
        const u8 w = static_cast<u8>(1u << below(4));
        return (w == 2 && m_no_word) ? u8{4} : w;   // B2
    }
    u8 wide_width() {
        const u8 w = static_cast<u8>(2u << below(3));
        return (w == 2 && m_no_word) ? u8{4} : w;   // B2
    }
    u8 dst_reg(u8 w, bool rex);
    u8 src_reg(u8 w, bool rex);
    Rm data_rm(u8 w) { return {Mode::Data, 0, below(0x78u - w)}; }
    Rm rip_rm(u8 w) { return {Mode::Rip, 0, kRipWindow + below(0x78u - w)}; }
    Rm ro_rm(u8 w) { return {Mode::Ro, 0, below(0x78u - w)}; }
    Rm unmapped_rm() { return {Mode::Unmapped, 0, kUnmappedDisp + below(0x200) * 8}; }
    Rm dst_rm(u8 w, bool rex, Target t);
    Rm src_rm(u8 w, bool rex, Target t);
    u8 pick_cc();  // 16 when no condition has all its flags defined
    u8 shift_count(u8 bits);
    std::string rm_name(const Rm& rm, u8 w, bool rex) const;

    void note(std::string text, std::string form);
    void emit(u8 b) { m_p.code.push_back(b); }
    void emit_imm(u64 v, u8 size) {
        for (u8 i = 0; i < size; ++i) emit(static_cast<u8>(v >> (8 * i)));
    }
    void emit_insn(std::initializer_list<u8> opcode, u8 w, u8 reg_field,
                   const Rm& rm, u8 imm_size, u64 imm, bool force_rex,
                   bool rex_w);
    void set_flags(u64 def, u64 undef) { m_defined = (m_defined | def) & ~undef; }
    void split_block() { m_p.block_ends.push_back(kCode + m_p.code.size()); }

    void alu(Target t, int forced_op = -1);
    void arith_producer() { alu(Target::Normal, chance(50) ? kAdd : kSub); }
    void test(Target t);
    void incdec(Target t);
    void negnot(Target t);
    void shift(Target t);
    void imul(Target t);
    void flag_misc();
    void mov(Target t);
    void cmov(Target t);
    void setcc(Target t);
    void carry();
    void save_flags();
    void diamond();
    void consumer();
    void fault_insn();
    void any_insn();
    void sse(Target t);
    void sse_fp();
    void sse_misc();
    void bit_test();
    void integer_misc();
    void atomic();

    std::mt19937_64 m_rng;
    u32 m_fault_percent;
    bool m_known_bugs;
    bool m_no_word{false};      // B2: no 16-bit operand in the faulting insn
    Program m_p;
    u64 m_defined{kAllFlags};
    u8 m_cl{0};
};

u64 ProgramBuilder::value() {
    switch (below(8)) {
    case 0: return 0;
    case 1: return ~u64{0};
    case 2: return u64{1} << below(64);
    case 3: return ~(u64{1} << below(64));
    case 4: return below(256);
    case 5: return u64{0x7FFFFFFF} + below(3);  // around the int32 sign
    case 6: return (u64{0xFFFFFFFF} << 32) | m_rng();
    default: return m_rng();
    }
}

/// Immediates the isel cares about: imm12 and imm12<<12 ADD/SUB forms,
/// logical bitmask immediates, and values neither can encode.
u64 ProgramBuilder::imm_value() {
    static const u64 patterns[] = {
        0,          1,          2,          0x7F,       0x80,
        0xFF,       0xFFF,      0x1000,     0xFFF000,   0x3F,
        0xFF00,     0x7FFFFFFF, 0x80000000, 0xFFFF0000, 0x0F0F0F0F,
        0x55555555, 0xFFFFFFFF, 0xFFFFFFFE, 0x12345,    0x8000};
    if (chance(70)) return patterns[below(sizeof patterns / sizeof patterns[0])];
    return m_rng();
}

// Writable: RAX RDX RBP RDI R8-R15. Read only: RCX (holds the CL count),
// RBX (data base), RSI (read-only page base). RSP is never named.
u8 ProgramBuilder::dst_reg(u8 w, bool rex) {
    static const u8 wide[] = {0, 2, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    static const u8 legacy_byte[] = {0, 2, 4, 6};  // AL DL AH DH
    static const u8 rex_byte[] = {0, 2, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    if (w != 1) return pick(wide);
    return rex ? pick(rex_byte) : pick(legacy_byte);
}

u8 ProgramBuilder::src_reg(u8 w, bool rex) {
    static const u8 wide[] = {0, 1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    static const u8 legacy_byte[] = {0, 1, 2, 3, 4, 5, 6, 7};
    static const u8 rex_byte[] = {0, 1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    if (w != 1) return pick(wide);
    return rex ? pick(rex_byte) : pick(legacy_byte);
}

Rm ProgramBuilder::dst_rm(u8 w, bool rex, Target t) {
    if (t == Target::WriteFault) return ro_rm(w);
    if (t == Target::ReadFault) return unmapped_rm();
    const u32 k = below(100);
    if (k < 70) return {Mode::Reg, dst_reg(w, rex), 0};
    if (k < 88) return data_rm(w);
    return rip_rm(w);
}

Rm ProgramBuilder::src_rm(u8 w, bool rex, Target t) {
    if (t == Target::ReadFault) return unmapped_rm();
    const u32 k = below(100);
    if (k < 65) return {Mode::Reg, src_reg(w, rex), 0};
    if (k < 80) return data_rm(w);
    if (k < 90) return rip_rm(w);
    return ro_rm(w);
}

u8 ProgramBuilder::pick_cc() {
    u8 options[16];
    u8 n = 0;
    for (u8 c = 0; c < 16; ++c) {
        if ((kCcReads[c] & ~m_defined) == 0) options[n++] = c;
    }
    return n == 0 ? 16 : options[below(n)];
}

u8 ProgramBuilder::shift_count(u8 bits) {
    switch (below(9)) {
    case 0: return 0;
    case 1:
    case 2: return 1;
    case 3:
    case 4: return static_cast<u8>(2 + below(bits - 2u));
    case 5: return bits;
    case 6: return static_cast<u8>(31 + below(3));
    case 7: return static_cast<u8>(63 + below(3));
    default: return static_cast<u8>(below(256));
    }
}

void ProgramBuilder::seed_state(CpuState& cpu) {
    cpu.init_long_mode();
    for (u8 r = 0; r < 16; ++r) cpu.gpr.set64(r, value());
    static const u8 counts[] = {0, 1, 2, 7, 8, 15, 16, 31, 32, 33, 63, 64, 255};
    m_cl = chance(50) ? pick(counts) : static_cast<u8>(below(256));
    cpu.gpr.set64(kRcx, (cpu.gpr.get64(kRcx) & ~u64{0xFF}) | m_cl);
    cpu.gpr.set64(kRbx, kData);
    cpu.gpr.set64(kRsi, kRo);
    cpu.flags.rflags = (cpu.flags.rflags & ~kAllFlags) | (m_rng() & kAllFlags);
    // One in eight starts with nothing mapped above RSP: a block's stack test
    // fails there.
    cpu.gpr.set64(kRsp, kStackTop - ((cpu.flags.rflags & 0x51) != 0 ? 0x80 : 0));
    cpu.rip = kCode;
}

/// XMM0-3 and XMM8-9 of a trace: ordinary numbers, zeros, infinities, NaNs,
/// denormals and the edges of the integer conversions; and MXCSR, with every
/// exception masked, any rounding mode, and FTZ and DAZ now and then. Draws
/// from its own generator, so the programs do not depend on it.
void ProgramBuilder::seed_sse_state(CpuState& cpu, u64 seed) {
    static const u32 singles[] = {
        0x3F800000, 0xC0490FDB, 0x00000000, 0x80000000, 0x7F800000, 0xFF800000,
        0x7FC00001, 0xFFC00002, 0x7F800003, 0x00000001, 0x807FFFFF, 0x7F7FFFFF,
        0x4F000000, 0xCF000000, 0x3F000000, 0xC0200000, 0x5F000000, 0x3E99999A};
    std::mt19937_64 rng(seed ^ 0x5353455F5354ull);
    for (const u8 x : {0, 1, 2, 3, 8, 9}) {
        for (u64& half : cpu.sse.xmm[x].u64_) {
            const auto single = [&] {
                const u64 k = rng();
                if (k % 4 == 0) return singles[(k >> 8) % std::size(singles)];
                // A number of ordinary size: 2^-16 to 2^15.
                return static_cast<u32>((k >> 32 & 0x807FFFFF) | (111 + (k >> 8) % 32) << 23);
            };
            const u64 low = single();
            half = low | static_cast<u64>(single()) << 32;
        }
    }
    const u64 k = rng();
    cpu.sse.mxcsr = 0x1F80 | static_cast<u32>(k % 3 == 0 ? (k >> 8 & 3) << 13 : 0) |
                    (k >> 16 & 7 ? 0u : 0x8040u);
}

std::vector<u8> ProgramBuilder::data_image() {
    std::vector<u8> data(kDataSize);
    for (usize i = 0; i < kDataSize; i += 8) {
        const u64 v = value();
        for (usize b = 0; b < 8; ++b) data[i + b] = static_cast<u8>(v >> (8 * b));
    }
    return data;
}

std::string ProgramBuilder::rm_name(const Rm& rm, u8 w, bool rex) const {
    static const char* const sizes[9] = {"", "byte", "word", "", "dword",
                                         "", "",     "",     "qword"};
    switch (rm.mode) {
    case Mode::Reg: return reg_name(rm.reg, w, rex);
    case Mode::Data: return std::string(sizes[w]) + " [rbx+" + hex(rm.disp) + "]";
    case Mode::Rip: return std::string(sizes[w]) + " [rip->data+" + hex(rm.disp) + "]";
    case Mode::Ro: return std::string(sizes[w]) + " [rsi(ro)+" + hex(rm.disp) + "]";
    case Mode::Unmapped:
        return std::string(sizes[w]) + " [rsi(unmapped)+" + hex(rm.disp) + "]";
    }
    return "?";
}

void ProgramBuilder::note(std::string text, std::string form) {
    m_p.insns.push_back({kCode + m_p.code.size(), m_defined, std::move(text)});
    m_p.forms.push_back(std::move(form));
}

void ProgramBuilder::emit_insn(std::initializer_list<u8> opcode, u8 w,
                               u8 reg_field, const Rm& rm, u8 imm_size,
                               u64 imm, bool force_rex, bool rex_w) {
    if (w == 2) emit(0x66);
    u8 rex = 0x40;
    if (rex_w) rex |= 0x08;
    if (reg_field >= 8) rex |= 0x04;
    if (rm.mode == Mode::Reg && rm.reg >= 8) rex |= 0x01;
    if (rex != 0x40 || force_rex) emit(rex);
    for (const u8 b : opcode) emit(b);
    const u8 r = static_cast<u8>((reg_field & 7) << 3);
    usize disp32_at = 0;
    switch (rm.mode) {
    case Mode::Reg: emit(static_cast<u8>(0xC0 | r | (rm.reg & 7))); break;
    case Mode::Data:
        emit(static_cast<u8>(0x40 | r | kRbx));
        emit(static_cast<u8>(rm.disp));
        break;
    case Mode::Ro:
        emit(static_cast<u8>(0x40 | r | kRsi));
        emit(static_cast<u8>(rm.disp));
        break;
    case Mode::Unmapped:
        emit(static_cast<u8>(0x80 | r | kRsi));
        emit_imm(rm.disp, 4);
        break;
    case Mode::Rip:
        emit(static_cast<u8>(r | 5));
        disp32_at = m_p.code.size();
        emit_imm(0, 4);
        break;
    }
    emit_imm(imm, imm_size);
    if (rm.mode == Mode::Rip) {
        const u64 next = kCode + m_p.code.size();
        const u32 disp = static_cast<u32>(kData + rm.disp - next);
        for (int i = 0; i < 4; ++i) {
            m_p.code[disp32_at + i] = static_cast<u8>(disp >> (8 * i));
        }
    }
}

void ProgramBuilder::alu(Target t, int forced_op) {
    u8 op = forced_op >= 0 ? static_cast<u8>(forced_op) : static_cast<u8>(below(8));
    if ((op == kAdc || op == kSbb) && (m_defined & kCF) == 0) {
        op = op == kAdc ? kAdd : kSub;
    }
    if (t == Target::WriteFault && op == kCmp) op = kSub;
    const u8 w = width();
    const bool rex = chance(50);
    const std::string name = kAluNames[op];
    u32 form = below(100);
    if (t == Target::WriteFault) form = chance(50) ? 0 : 50;  // r/m,r or r/m,imm
    if (t == Target::ReadFault) form = chance(50) ? 30 : 50;  // r,r/m or r/m,imm
    if (form < 30) {  // r/m, r
        const Rm dst = dst_rm(w, rex, t);
        const u8 src = src_reg(w, rex);
        note(name + " " + rm_name(dst, w, rex) + ", " + reg_name(src, w, rex),
             name + (dst.mem() ? " m,r" : " r,r"));
        emit_insn({static_cast<u8>(op * 8 + (w == 1 ? 0 : 1))}, w, src, dst, 0,
                  0, rex && w == 1, w == 8);
    } else if (form < 50) {  // r, r/m
        const u8 dst = dst_reg(w, rex);
        const Rm src = src_rm(w, rex, t);
        note(name + " " + reg_name(dst, w, rex) + ", " + rm_name(src, w, rex),
             name + (src.mem() ? " r,m" : " r,r"));
        emit_insn({static_cast<u8>(op * 8 + (w == 1 ? 2 : 3))}, w, dst, src, 0,
                  0, rex && w == 1, w == 8);
    } else if (form < 80) {  // r/m, imm
        const Rm dst = dst_rm(w, rex, t);
        const u64 imm = imm_value();
        u8 opcode = 0x80, size = 1;
        if (w != 1) {
            if (chance(50)) opcode = 0x83;
            else { opcode = 0x81; size = w == 2 ? 2 : 4; }
        }
        note(name + " " + rm_name(dst, w, rex) + ", " + hex(imm & ((u64{1} << (8 * size)) - 1)),
             name + (dst.mem() ? " m," : " r,") + (size == 1 ? "imm8" : "imm32"));
        emit_insn({opcode}, w, op, dst, size, imm, rex && w == 1, w == 8);
    } else if (form < 88) {  // accumulator, imm
        const u64 imm = imm_value();
        const u8 size = w == 1 ? 1 : (w == 2 ? 2 : 4);
        note(name + " " + reg_name(kRax, w) + ", " + hex(imm & ((u64{1} << (8 * size)) - 1)),
             name + " acc,imm");
        if (w == 2) emit(0x66);
        if (w == 8) emit(0x48);
        emit(static_cast<u8>(op * 8 + (w == 1 ? 4 : 5)));
        emit_imm(imm, size);
    } else {  // same register on both sides: SBB r,r / XOR r,r / SUB r,r ...
        const u8 reg = dst_reg(w, rex);
        note(name + " " + reg_name(reg, w, rex) + ", " + reg_name(reg, w, rex),
             name + " same");
        emit_insn({static_cast<u8>(op * 8 + (w == 1 ? 0 : 1))}, w, reg,
                  {Mode::Reg, reg, 0}, 0, 0, rex && w == 1, w == 8);
    }
    if (op == kCmp || !alu_is_logic(op)) set_flags(kAllFlags, 0);
    else set_flags(kLogicDefined, kAF);
}

void ProgramBuilder::test(Target t) {
    const u8 w = width();
    const bool rex = chance(50);
    u32 form = below(100);
    if (t == Target::ReadFault) form = chance(50) ? 0 : 40;
    if (form < 40) {
        const Rm dst = t == Target::ReadFault ? unmapped_rm() : src_rm(w, rex, t);
        const u8 src = src_reg(w, rex);
        note("test " + rm_name(dst, w, rex) + ", " + reg_name(src, w, rex),
             dst.mem() ? "test m,r" : "test r,r");
        emit_insn({static_cast<u8>(w == 1 ? 0x84 : 0x85)}, w, src, dst, 0, 0,
                  rex && w == 1, w == 8);
    } else if (form < 65) {
        const Rm dst = t == Target::ReadFault ? unmapped_rm() : src_rm(w, rex, t);
        const u64 imm = imm_value();
        const u8 size = w == 1 ? 1 : (w == 2 ? 2 : 4);
        note("test " + rm_name(dst, w, rex) + ", " + hex(imm & ((u64{1} << (8 * size)) - 1)),
             dst.mem() ? "test m,imm" : "test r,imm");
        emit_insn({static_cast<u8>(w == 1 ? 0xF6 : 0xF7)}, w, 0, dst, size, imm,
                  rex && w == 1, w == 8);
    } else if (form < 75) {
        const u64 imm = imm_value();
        const u8 size = w == 1 ? 1 : (w == 2 ? 2 : 4);
        note("test " + reg_name(kRax, w) + ", " + hex(imm & ((u64{1} << (8 * size)) - 1)),
             "test acc,imm");
        if (w == 2) emit(0x66);
        if (w == 8) emit(0x48);
        emit(static_cast<u8>(w == 1 ? 0xA8 : 0xA9));
        emit_imm(imm, size);
    } else {
        const u8 reg = src_reg(w, rex);
        note("test " + reg_name(reg, w, rex) + ", " + reg_name(reg, w, rex),
             "test same");
        emit_insn({static_cast<u8>(w == 1 ? 0x84 : 0x85)}, w, reg,
                  {Mode::Reg, reg, 0}, 0, 0, rex && w == 1, w == 8);
    }
    set_flags(kLogicDefined, kAF);
}

void ProgramBuilder::incdec(Target t) {
    const u8 w = width();
    const bool rex = chance(50);
    const bool dec = chance(50);
    const Rm dst = dst_rm(w, rex, t);
    note(std::string(dec ? "dec " : "inc ") + rm_name(dst, w, rex),
         std::string(dec ? "dec" : "inc") + (dst.mem() ? " m" : " r"));
    emit_insn({static_cast<u8>(w == 1 ? 0xFE : 0xFF)}, w, dec ? 1 : 0, dst, 0,
              0, rex && w == 1, w == 8);
    set_flags(kOF | kSF | kZF | kAF | kPF, 0);
}

void ProgramBuilder::negnot(Target t) {
    const u8 w = width();
    const bool rex = chance(50);
    const bool neg = chance(65);
    const Rm dst = dst_rm(w, rex, t);
    note(std::string(neg ? "neg " : "not ") + rm_name(dst, w, rex),
         std::string(neg ? "neg" : "not") + (dst.mem() ? " m" : " r"));
    emit_insn({static_cast<u8>(w == 1 ? 0xF6 : 0xF7)}, w, neg ? 3 : 2, dst, 0,
              0, rex && w == 1, w == 8);
    if (neg) set_flags(kAllFlags, 0);
}

void ProgramBuilder::shift(Target t) {
    static const u8 digits[5] = {4, 5, 7, 0, 1};
    static const char* const names[5] = {"shl", "shr", "sar", "rol", "ror"};
    const u32 kind = below(5);
    const u8 w = width();
    const u8 bits = static_cast<u8>(w * 8);
    const bool rex = chance(50);
    const Rm dst = t == Target::WriteFault
                       ? ro_rm(w)
                       : (chance(75) ? Rm{Mode::Reg, dst_reg(w, rex), 0}
                                     : (chance(70) ? data_rm(w) : rip_rm(w)));
    const u8 mask = w == 8 ? 0x3F : 0x1F;
    u32 form = below(100);
    if (t == Target::WriteFault && (m_cl & mask) == 0 && form >= 50 && form < 75) {
        form = 0;  // a zero CL count writes nothing, so it cannot fault
    }
    u8 count = 1;
    std::string text = std::string(names[kind]) + " " + rm_name(dst, w, rex) + ", ";
    std::string tag = std::string(names[kind]) + (dst.mem() ? " m," : " r,");
    if (form < 50) {
        count = shift_count(bits);
        if (t == Target::WriteFault && (count & mask) == 0) count = 3;
        note(text + std::to_string(count), tag + "imm");
        emit_insn({static_cast<u8>(w == 1 ? 0xC0 : 0xC1)}, w, digits[kind], dst,
                  1, count, rex && w == 1, w == 8);
    } else if (form < 75) {
        count = m_cl;
        note(text + "cl (" + std::to_string(m_cl) + ")", tag + "cl");
        emit_insn({static_cast<u8>(w == 1 ? 0xD2 : 0xD3)}, w, digits[kind], dst,
                  0, 0, rex && w == 1, w == 8);
    } else {
        note(text + "1", tag + "1");
        emit_insn({static_cast<u8>(w == 1 ? 0xD0 : 0xD1)}, w, digits[kind], dst,
                  0, 0, rex && w == 1, w == 8);
    }
    const u8 masked = count & mask;
    if (masked == 0) return;
    if (kind >= 3) {  // rotates: CF, and OF only at a count of 1
        set_flags(kCF | (masked == 1 ? kOF : 0), masked == 1 ? 0 : kOF);
        return;
    }
    u64 def = kSF | kZF | kPF, undef = kAF;
    if (masked < bits || kind == 2) def |= kCF;
    else undef |= kCF;
    if (masked == 1) def |= kOF;
    else undef |= kOF;
    set_flags(def, undef);
}

void ProgramBuilder::imul(Target t) {
    const u8 w = wide_width();
    const u8 dst = dst_reg(w, true);
    const Rm src = src_rm(w, true, t);
    const u32 form = below(3);
    std::string text = "imul " + reg_name(dst, w) + ", " + rm_name(src, w, true);
    if (form == 0) {
        note(text, src.mem() ? "imul r,m" : "imul r,r");
        emit_insn({0x0F, 0xAF}, w, dst, src, 0, 0, false, w == 8);
    } else if (form == 1) {
        const u64 imm = imm_value() & 0xFF;
        note(text + ", " + hex(imm), "imul r,rm,imm8");
        emit_insn({0x6B}, w, dst, src, 1, imm, false, w == 8);
    } else {
        const u8 size = w == 2 ? 2 : 4;
        const u64 imm = imm_value();
        note(text + ", " + hex(imm & ((u64{1} << (8 * size)) - 1)), "imul r,rm,imm32");
        emit_insn({0x69}, w, dst, src, size, imm, false, w == 8);
    }
    set_flags(kCF | kOF, kSF | kZF | kAF | kPF);
}

void ProgramBuilder::flag_misc() {
    switch (below(4)) {
    case 0: note("clc", "clc"); emit(0xF8); set_flags(kCF, 0); break;
    case 1: note("stc", "stc"); emit(0xF9); set_flags(kCF, 0); break;
    case 2:
        if (m_defined & kCF) { note("cmc", "cmc"); emit(0xF5); }
        else { note("stc", "stc"); emit(0xF9); set_flags(kCF, 0); }
        break;
    default:
        note("sahf", "sahf");
        emit(0x9E);
        set_flags(kLahfFlags, 0);
        break;
    }
}

void ProgramBuilder::mov(Target t) {
    u32 form = below(100);
    if (t == Target::WriteFault) form = chance(50) ? 0 : 60;
    if (t == Target::ReadFault) form = chance(50) ? 20 : 85;
    const bool rex = chance(50);
    if (form < 20) {  // mov r/m, r
        const u8 w = width();
        const Rm dst = dst_rm(w, rex, t);
        const u8 src = src_reg(w, rex);
        note("mov " + rm_name(dst, w, rex) + ", " + reg_name(src, w, rex),
             dst.mem() ? "mov m,r" : "mov r,r");
        emit_insn({static_cast<u8>(w == 1 ? 0x88 : 0x89)}, w, src, dst, 0, 0,
                  rex && w == 1, w == 8);
    } else if (form < 40) {  // mov r, r/m
        const u8 w = width();
        const u8 dst = dst_reg(w, rex);
        const Rm src = src_rm(w, rex, t);
        note("mov " + reg_name(dst, w, rex) + ", " + rm_name(src, w, rex),
             src.mem() ? "mov r,m" : "mov r,r");
        emit_insn({static_cast<u8>(w == 1 ? 0x8A : 0x8B)}, w, dst, src, 0, 0,
                  rex && w == 1, w == 8);
    } else if (form < 55) {  // mov r, imm32 / imm64
        const bool wide = chance(50);
        const u8 dst = dst_reg(8, true);
        const u64 imm = wide ? value() : imm_value();
        note("mov " + reg_name(dst, wide ? 8 : 4) + ", " + hex(wide ? imm : imm & 0xFFFFFFFF),
             wide ? "mov r,imm64" : "mov r32,imm32");
        u8 prefix = wide ? 0x48 : 0x40;
        if (dst >= 8) prefix |= 0x01;
        if (prefix != 0x40) emit(prefix);
        emit(static_cast<u8>(0xB8 + (dst & 7)));
        emit_imm(imm, wide ? 8 : 4);
    } else if (form < 70) {  // mov r/m, imm
        const u8 w = width();
        const Rm dst = dst_rm(w, rex, t);
        const u8 size = w == 1 ? 1 : (w == 2 ? 2 : 4);
        const u64 imm = imm_value();
        note("mov " + rm_name(dst, w, rex) + ", " + hex(imm & ((u64{1} << (8 * size)) - 1)),
             dst.mem() ? "mov m,imm" : "mov r,imm(C7)");
        emit_insn({static_cast<u8>(w == 1 ? 0xC6 : 0xC7)}, w, 0, dst, size, imm,
                  rex && w == 1, w == 8);
    } else if (form < 85) {  // lea
        const u8 w = chance(50) ? 8 : 4;
        const u8 dst = dst_reg(w, true);
        const Rm src = chance(70) ? data_rm(1) : rip_rm(1);
        note("lea " + reg_name(dst, w) + ", " + rm_name(src, 8, true), "lea");
        emit_insn({0x8D}, w, dst, src, 0, 0, false, w == 8);
    } else {  // movzx r32/r64, r/m8
        const u8 w = chance(50) ? 8 : 4;
        const bool r = rex || w == 8;
        u8 dst = dst_reg(w, true);
        if (!r) {
            static const u8 low[] = {0, 2, 5, 7};
            dst = pick(low);
        }
        const Rm src = t == Target::ReadFault ? unmapped_rm()
                       : chance(60) ? Rm{Mode::Reg, src_reg(1, r), 0}
                                    : data_rm(1);
        note("movzx " + reg_name(dst, w) + ", " + rm_name(src, 1, r),
             src.mem() ? "movzx r,m8" : "movzx r,r8");
        emit_insn({0x0F, 0xB6}, w, dst, src, 0, 0, r, w == 8);
    }
}

void ProgramBuilder::cmov(Target t) {
    const u8 c = pick_cc();
    if (c == 16) {
        if (t != Target::Normal) { mov(t); return; }
        arith_producer();
        return;
    }
    const u8 w = wide_width();
    const u8 dst = dst_reg(w, true);
    const Rm src = src_rm(w, true, t);
    note(std::string("cmov") + kCcNames[c] + " " + reg_name(dst, w) + ", " +
             rm_name(src, w, true),
         std::string("cmov") + (src.mem() ? " r,m" : " r,r") + (w == 4 ? "32" : ""));
    emit_insn({0x0F, static_cast<u8>(0x40 + c)}, w, dst, src, 0, 0, false, w == 8);
}

void ProgramBuilder::setcc(Target t) {
    const u8 c = pick_cc();
    if (c == 16) {
        if (t != Target::Normal) { mov(t); return; }
        arith_producer();
        return;
    }
    const bool rex = chance(50);
    const Rm dst = t == Target::WriteFault
                       ? ro_rm(1)
                       : (chance(75) ? Rm{Mode::Reg, dst_reg(1, rex), 0} : data_rm(1));
    note(std::string("set") + kCcNames[c] + " " + rm_name(dst, 1, rex),
         dst.mem() ? "setcc m" : "setcc r");
    emit_insn({0x0F, static_cast<u8>(0x90 + c)}, 1, 0, dst, 0, 0, rex, false);
}

/// ADC/SBB consumers, weighted to the idioms compilers emit:
/// sbb r,r (0/-1 mask), adc r,0 / sbb r,0 (carry add), and adc chains.
void ProgramBuilder::carry() {
    if ((m_defined & kCF) == 0) { arith_producer(); return; }
    const bool adc = chance(50);
    const u8 op = adc ? kAdc : kSbb;
    const u32 k = below(100);
    if (k < 35) {
        const u8 w = wide_width();
        const u8 reg = dst_reg(w, true);
        note(std::string(kAluNames[op]) + " " + reg_name(reg, w) + ", " + reg_name(reg, w),
             std::string(kAluNames[op]) + " same");
        emit_insn({static_cast<u8>(op * 8 + 1)}, w, reg, {Mode::Reg, reg, 0}, 0,
                  0, false, w == 8);
        set_flags(kAllFlags, 0);
    } else if (k < 55) {
        const u8 w = wide_width();
        const u8 reg = dst_reg(w, true);
        const u8 imm = chance(70) ? 0 : 0xFF;
        note(std::string(kAluNames[op]) + " " + reg_name(reg, w) + ", " + hex(imm),
             std::string(kAluNames[op]) + " r,0/-1");
        emit_insn({0x83}, w, op, {Mode::Reg, reg, 0}, 1, imm, false, w == 8);
        set_flags(kAllFlags, 0);
    } else {
        alu(Target::Normal, op);
    }
}

void ProgramBuilder::save_flags() {
    if ((m_defined & kLahfFlags) != kLahfFlags) { arith_producer(); return; }
    if (m_defined == kAllFlags && chance(60)) {
        const u8 dst = dst_reg(8, true);
        note("pushfq", "pushfq;pop");
        emit(0x9C);
        note("pop " + reg_name(dst, 8), "pop");
        if (dst >= 8) emit(0x41);
        emit(static_cast<u8>(0x58 + (dst & 7)));
        return;
    }
    note("lahf", "lahf");
    emit(0x9F);
}

// jcc T; mov byte [rbx+7f], 0x11; jmp E; T: mov byte [rbx+7f], 0x22; E:
void ProgramBuilder::diamond() {
    const u8 c = pick_cc();
    if (c == 16) { arith_producer(); return; }
    note(std::string("j") + kCcNames[c] + " T", std::string("jcc ") + kCcNames[c]);
    emit(static_cast<u8>(0x70 + c));
    emit(0x06);
    split_block();
    note("mov byte [rbx+0x7f], 0x11; jmp E", "diamond arm");
    for (const u8 b : {0xC6, 0x43, static_cast<int>(kMarkerDisp), 0x11, 0xEB, 0x04}) {
        emit(static_cast<u8>(b));
    }
    split_block();
    note("T: mov byte [rbx+0x7f], 0x22; E:", "diamond arm");
    for (const u8 b : {0xC6, 0x43, static_cast<int>(kMarkerDisp), 0x22}) {
        emit(static_cast<u8>(b));
    }
}

void ProgramBuilder::consumer() {
    switch (below(5)) {
    case 0: cmov(Target::Normal); break;
    case 1: setcc(Target::Normal); break;
    case 2: carry(); break;
    case 3: save_flags(); break;
    default: diamond(); break;
    }
}

void ProgramBuilder::fault_insn() {
    m_p.has_fault = true;
    m_no_word = !m_known_bugs;   // B2
    const usize before = m_p.forms.size();
    u32 pick = below(9);
    static const bool cmov_reads =
        std::getenv("VITREO_INTERP_CMOV_ALWAYS_READ") == nullptr ||
        std::string(std::getenv("VITREO_INTERP_CMOV_ALWAYS_READ")) != "0";
    if (!m_known_bugs && !cmov_reads && pick == 8) pick = 7;   // B1
    // B3: of the write faults only the plain stores (MOV, SETcc).
    if (!m_known_bugs && (pick == 0 || pick == 1 || pick == 4)) pick = 2;
    switch (pick) {
    case 0: alu(Target::WriteFault); break;
    case 1: chance(50) ? incdec(Target::WriteFault) : negnot(Target::WriteFault); break;
    case 2: mov(Target::WriteFault); break;
    case 3: setcc(Target::WriteFault); break;
    case 4: shift(Target::WriteFault); break;
    case 5: alu(Target::ReadFault); break;
    case 6: chance(50) ? test(Target::ReadFault) : imul(Target::ReadFault); break;
    case 7: mov(Target::ReadFault); break;
    default: cmov(Target::ReadFault); break;
    }
    m_no_word = false;
    for (usize i = before; i < m_p.forms.size(); ++i) {
        m_p.forms[i] = "FAULT " + m_p.forms[i];
    }
}

Program ProgramBuilder::build() {
    const u32 n = 4 + below(20);
    const bool inject = chance(m_fault_percent);
    const u32 fault_at = inject ? below(n) : n + 1;
    u32 diamonds = 0, splits = 0;
    for (u32 i = 0; i < n; ++i) {
        if (i == fault_at) {
            fault_insn();
            continue;
        }
        const u32 k = below(100);
        if (k < 22) alu(Target::Normal);
        else if (k < 30) test(Target::Normal);
        else if (k < 35) incdec(Target::Normal);
        else if (k < 39) negnot(Target::Normal);
        else if (k < 49) shift(Target::Normal);
        else if (k < 54) imul(Target::Normal);
        else if (k < 57) flag_misc();
        else if (k < 67) mov(Target::Normal);
        else if (k < 76) cmov(Target::Normal);
        else if (k < 83) setcc(Target::Normal);
        else if (k < 90) carry();
        else if (k < 94) save_flags();
        else if (diamonds < 2) { diamond(); ++diamonds; }
        else alu(Target::Normal);
        if (splits < 3 && chance(6)) { split_block(); ++splits; }
    }
    for (u32 j = 1 + below(2); j > 0; --j) consumer();
    m_p.end = kCode + m_p.code.size();
    m_p.defined_at_end = m_defined;
    m_p.block_ends.push_back(m_p.end);
    std::sort(m_p.block_ends.begin(), m_p.block_ends.end());
    m_p.block_ends.erase(std::unique(m_p.block_ends.begin(), m_p.block_ends.end()),
                         m_p.block_ends.end());
    emit(0xF4);  // HLT: neither engine may run past the end
    return std::move(m_p);
}

// movups/movss/movaps loads and stores, scalar and packed arithmetic, logic
// and shuffles on XMM0-3 and XMM8-9; [rbx+disp8] operands stay in the data
// window.
void ProgramBuilder::sse(Target t) {
    static const u8 regs[] = {0, 1, 2, 3, 8, 9};
    const u8 x = pick(regs), y = pick(regs);
    const Rm xmm_y{Mode::Reg, y, 0};
    const auto op = [&](const char* name, std::initializer_list<u8> opcode, u8 prefix,
                        const Rm& rm, u8 imm_size = 0, u64 imm = 0) {
        note(std::string(name) + " xmm" + std::to_string(x) + ", " +
                 (rm.mem() ? "mem" : "xmm" + std::to_string(rm.reg)),
             name);
        if (prefix != 0) emit(prefix);
        emit_insn(opcode, 4, x, rm, imm_size, imm, false, false);
    };
    if (t == Target::ReadFault) return op("movups fault", {0x0F, 0x10}, 0, unmapped_rm());
    if (t == Target::WriteFault) return op("movups wfault", {0x0F, 0x11}, 0, ro_rm(16));
    switch (below(16)) {
    case 0: case 1: return op("movups load", {0x0F, 0x10}, 0, data_rm(16));
    case 2: case 3: return op("movups store", {0x0F, 0x11}, 0, data_rm(16));
    case 4: return op("movss load", {0x0F, 0x10}, 0xF3, data_rm(4));
    case 5: return op("movss store", {0x0F, 0x11}, 0xF3, data_rm(4));
    case 6: return op("movss rr", {0x0F, 0x10}, 0xF3, xmm_y);
    case 7: return op("movaps rr", {0x0F, 0x28}, 0, xmm_y);
    case 8: return op("pxor", {0x0F, 0xEF}, 0x66, xmm_y);
    case 9: return op("andps", {0x0F, 0x54}, 0, xmm_y);
    case 10: return op("shufps", {0x0F, 0xC6}, 0, xmm_y, 1, below(256));
    case 11: return op("unpcklps", {0x0F, 0x14}, 0, xmm_y);
    case 12: return op("pshufd", {0x0F, 0x70}, 0x66, xmm_y, 1, below(256));
    case 13: return op("paddd", {0x0F, 0xFE}, 0x66, xmm_y);
    case 14: return op("xorps", {0x0F, 0x57}, 0, xmm_y);
    default: return op("movlhps", {0x0F, 0x16}, 0, xmm_y);
    }
}

// Legacy single and double arithmetic, MIN/MAX, compares, conversions and
// COMISS/UCOMISS: register, [rbx+disp8] and [rip+disp32] sources. A packed
// memory operand is 16-byte aligned (Intel SDM Vol. 2: #GP otherwise).
void ProgramBuilder::sse_fp() {
    static const u8 regs[] = {0, 1, 2, 3, 8, 9};
    const u8 x = pick(regs), y = pick(regs);
    const auto source = [&](u8 size) -> Rm {
        if (chance(65)) return {Mode::Reg, y, 0};
        if (size == 16) return {Mode::Data, 0, below(7) * 16};
        return chance(70) ? data_rm(size) : rip_rm(size);
    };
    // Prefix 0 PS, 66 PD, F3 SS, F2 SD.
    static const u8 prefixes[] = {0, 0, 0xF3, 0xF3, 0xF3, 0x66, 0xF2};
    const u8 prefix = pick(prefixes);
    const u8 size = prefix == 0xF3 ? 4 : prefix == 0xF2 ? 8 : 16;
    const auto op = [&](const std::string& name, std::initializer_list<u8> opcode,
                        u8 pfx, u8 reg, const Rm& rm, u8 imm_size = 0, u64 imm = 0,
                        bool wide = false) {
        note(name + " " + std::to_string(reg) + ", " +
                 (rm.mem() ? "mem" : std::to_string(rm.reg)) +
                 (imm_size != 0 ? ", " + std::to_string(imm) : ""), name);
        if (pfx != 0) emit(pfx);
        emit_insn(opcode, 4, reg, rm, imm_size, imm, false, wide);
    };
    const std::string kind = prefix == 0 ? "ps" : prefix == 0x66 ? "pd"
                             : prefix == 0xF3 ? "ss" : "sd";
    switch (below(16)) {
    case 0: case 1: return op("add" + kind, {0x0F, 0x58}, prefix, x, source(size));
    case 2: case 3: return op("mul" + kind, {0x0F, 0x59}, prefix, x, source(size));
    case 4: return op("sub" + kind, {0x0F, 0x5C}, prefix, x, source(size));
    case 5: return op("div" + kind, {0x0F, 0x5E}, prefix, x, source(size));
    case 6: return op("min" + kind, {0x0F, 0x5D}, prefix, x, source(size));
    case 7: return op("max" + kind, {0x0F, 0x5F}, prefix, x, source(size));
    case 8: return op("sqrt" + kind, {0x0F, 0x51}, prefix, x, source(size));
    case 9: {
        // CMPxx ORD and UNORD compare each operand with itself in both tiers,
        // so a denormal opposite a NaN sets DE where silicon does not
        // (tools/oracle_probe/sse_compare_flags_probe.c).
        const u32 predicate = below(8);
        if ((predicate & 3) == 3) m_p.mxcsr_ignored |= 0x02;
        return op("cmp" + kind, {0x0F, 0xC2}, prefix, x, source(size), 1, predicate);
    }
    case 10: {
        const bool dbl = chance(30);
        op(chance(50) ? "comis" : "ucomis",
           {0x0F, static_cast<u8>(0x2E + below(2))}, dbl ? 0x66 : 0, x,
           source(dbl ? 8 : 4));
        return set_flags(kAllFlags, 0);
    }
    case 11: {
        const bool wide = chance(40), dbl = chance(30);
        return op(wide ? "cvt(t)s2si r64" : "cvt(t)s2si r32",
                  {0x0F, static_cast<u8>(0x2C + below(2))}, dbl ? 0xF2 : 0xF3,
                  dst_reg(8, true), source(dbl ? 8 : 4), 0, 0, wide);
    }
    case 12: {
        const bool wide = chance(40);
        return op(wide ? "cvtsi2s r64" : "cvtsi2s r32", {0x0F, 0x2A},
                  chance(30) ? 0xF2 : 0xF3, x, src_rm(wide ? 8 : 4, true, Target::Normal),
                  0, 0, wide);
    }
    case 13:
        switch (below(4)) {
        case 0: return op("cvtss2sd", {0x0F, 0x5A}, 0xF3, x, source(4));
        case 1: return op("cvtsd2ss", {0x0F, 0x5A}, 0xF2, x, source(8));
        case 2: return op("cvtps2pd", {0x0F, 0x5A}, 0, x, source(8));
        default: return op("cvtpd2ps", {0x0F, 0x5A}, 0x66, x, source(16));
        }
    case 14:
        switch (below(4)) {
        case 0: return op("cvtdq2ps", {0x0F, 0x5B}, 0, x, source(16));
        case 1: return op("cvttps2dq", {0x0F, 0x5B}, 0xF3, x, source(16));
        case 2: return op("cvtps2dq", {0x0F, 0x5B}, 0x66, x, source(16));
        default: return op("cvtdq2pd", {0x0F, 0xE6}, 0xF3, x, source(8));
        }
    default:
        switch (below(3)) {
        case 0: return op("rcpps", {0x0F, 0x53}, chance(50) ? 0 : 0xF3, x, {Mode::Reg, y, 0});
        case 1: return op("rsqrtps", {0x0F, 0x52}, chance(50) ? 0 : 0xF3, x, {Mode::Reg, y, 0});
        default: return op("haddps", {0x0F, 0x7C}, 0xF2, x, source(16));
        }
    }
}

// Moves between the register files, half moves, lane inserts and extracts,
// shifts, PSHUFB, PTEST and the remaining logic.
void ProgramBuilder::sse_misc() {
    static const u8 regs[] = {0, 1, 2, 3, 8, 9};
    const u8 x = pick(regs), y = pick(regs);
    const Rm xmm_y{Mode::Reg, y, 0};
    const Rm aligned{Mode::Data, 0, below(7) * 16};
    const Rm full = chance(65) ? xmm_y : aligned;
    const auto op = [&](const char* name, std::initializer_list<u8> opcode, u8 prefix,
                        u8 reg, const Rm& rm, u8 imm_size = 0, u64 imm = 0,
                        bool wide = false) {
        note(std::string(name) + " " + std::to_string(reg) + ", " +
                 (rm.mem() ? "mem" : std::to_string(rm.reg)), name);
        if (prefix != 0) emit(prefix);
        emit_insn(opcode, 4, reg, rm, imm_size, imm, false, wide);
    };
    const Rm gpr_out{Mode::Reg, dst_reg(8, true), 0};
    switch (below(22)) {
    case 0: return op("movd x,r32", {0x0F, 0x6E}, 0x66, x, src_rm(4, true, Target::Normal));
    case 1: return op("movq x,r64", {0x0F, 0x6E}, 0x66, x, src_rm(8, true, Target::Normal), 0, 0, true);
    case 2: return op("movd r32,x", {0x0F, 0x7E}, 0x66, x, chance(70) ? gpr_out : data_rm(4));
    case 3: return op("movq r64,x", {0x0F, 0x7E}, 0x66, x, chance(70) ? gpr_out : data_rm(8), 0, 0, true);
    case 4: return op("movq x,x/m64", {0x0F, 0x7E}, 0xF3, x, chance(50) ? xmm_y : data_rm(8));
    case 5: return op("movmskps", {0x0F, 0x50}, chance(70) ? 0 : 0x66, gpr_out.reg, xmm_y);
    case 6: return op("pmovmskb", {0x0F, 0xD7}, 0x66, gpr_out.reg, xmm_y);
    case 7: return op("movhlps", {0x0F, 0x12}, 0, x, xmm_y);
    case 8: return op("movlps load", {0x0F, 0x12}, 0, x, data_rm(8));
    case 9: return op("movhps load", {0x0F, 0x16}, 0, x, data_rm(8));
    case 10: return op("movlps store", {0x0F, 0x13}, 0, x, data_rm(8));
    case 11: return op("movhps store", {0x0F, 0x17}, 0, x, data_rm(8));
    case 12: return op("pinsrw", {0x0F, 0xC4}, 0x66, x, src_rm(2, true, Target::Normal), 1, below(16));
    case 13: return op("pextrw", {0x0F, 0xC5}, 0x66, gpr_out.reg, xmm_y, 1, below(16));
    case 14: return op("psrldq", {0x0F, 0x73}, 0x66, 3, xmm_y, 1, below(20));
    case 15: return op("pslldq", {0x0F, 0x73}, 0x66, 7, xmm_y, 1, below(20));
    case 16: return op("psrld x", {0x0F, 0xD2}, 0x66, x, full);
    case 17: return op("pslld x", {0x0F, 0xF2}, 0x66, x, full);
    case 18: return op("pshufb", {0x0F, 0x38, 0x00}, 0x66, x, full);
    case 19:
        op("ptest", {0x0F, 0x38, 0x17}, 0x66, x, full);
        return set_flags(kAllFlags, 0);
    case 20: return op("movaps", {0x0F, static_cast<u8>(0x28 + below(2))}, 0, x, aligned);
    default:
        static const u8 logic[] = {0x54, 0x55, 0x56, 0x57};
        return op("logic ps", {0x0F, pick(logic)}, chance(70) ? 0 : 0x66, x, full);
    }
}

// BT/BTS/BTR/BTC: CF, with OF, SF, AF and PF undefined and ZF unchanged
// (Intel SDM Vol. 2). A register bit offset addresses a bit string in memory,
// so the memory form is generated with an immediate below the operand size.
void ProgramBuilder::bit_test() {
    static const char* const names[4] = {"bt", "bts", "btr", "btc"};
    const u8 w = wide_width();
    const u8 kind = static_cast<u8>(chance(40) ? 0 : below(4));
    const std::string name = names[kind];
    if (chance(60)) {
        const Rm rm = chance(70) ? Rm{Mode::Reg, dst_reg(w, true), 0} : data_rm(w);
        const u8 bit = static_cast<u8>(below(rm.mem() ? w * 8u : 256u));
        note(name + " " + rm_name(rm, w, true) + ", " + std::to_string(bit),
             name + (rm.mem() ? " m,imm" : " r,imm"));
        emit_insn({0x0F, 0xBA}, w, static_cast<u8>(4 + kind), rm, 1, bit, false, w == 8);
    } else {
        const Rm rm{Mode::Reg, dst_reg(w, true), 0};
        const u8 bit = src_reg(w, true);
        note(name + " " + rm_name(rm, w, true) + ", " + reg_name(bit, w), name + " r,r");
        emit_insn({0x0F, static_cast<u8>(0xA3 + kind * 8)}, w, bit, rm, 0, 0, false, w == 8);
    }
    set_flags(kCF, kOF | kSF | kAF | kPF);
}

// BSF/BSR (a zero source leaves the destination, as processors do), MUL and
// the flagless BMI2 shifts.
void ProgramBuilder::integer_misc() {
    const u32 k = below(3);
    if (k == 0) {
        const u8 w = wide_width();
        const bool reverse = chance(50);
        const u8 dst = dst_reg(w, true);
        const Rm src = src_rm(w, true, Target::Normal);
        note(std::string(reverse ? "bsr " : "bsf ") + reg_name(dst, w) + ", " +
                 rm_name(src, w, true), reverse ? "bsr" : "bsf");
        emit_insn({0x0F, static_cast<u8>(reverse ? 0xBD : 0xBC)}, w, dst, src, 0, 0,
                  false, w == 8);
        set_flags(kZF, kCF | kOF | kSF | kAF | kPF);
    } else if (k == 1) {
        const u8 w = width();
        const Rm src = src_rm(w, true, Target::Normal);
        note("mul " + rm_name(src, w, true), src.mem() ? "mul m" : "mul r");
        emit_insn({static_cast<u8>(w == 1 ? 0xF6 : 0xF7)}, w, 4, src, 0, 0, w == 1, w == 8);
        set_flags(kCF | kOF, kSF | kZF | kAF | kPF);
    } else {
        static const char* const names[3] = {"shlx", "sarx", "shrx"};
        const u8 kind = static_cast<u8>(below(3));   // VEX.pp 66, F3, F2
        const bool wide = chance(50);
        const u8 dst = dst_reg(8, true), src = src_reg(8, true), count = src_reg(8, true);
        const bool mem = chance(25);
        const u8 disp = static_cast<u8>(below(0x70));
        note(std::string(names[kind]) + " " + reg_name(dst, wide ? 8 : 4) + ", " +
                 (mem ? "[rbx+" + hex(disp) + "]" : reg_name(src, wide ? 8 : 4)) + ", " +
                 reg_name(count, wide ? 8 : 4), names[kind]);
        emit(0xC4);
        emit(static_cast<u8>((dst >= 8 ? 0 : 0x80) | 0x40 |
                             (!mem && src >= 8 ? 0 : 0x20) | 0x02));
        emit(static_cast<u8>((wide ? 0x80 : 0) | ((~count & 15) << 3) | (kind + 1)));
        emit(0xF7);
        emit(static_cast<u8>((mem ? 0x40 : 0xC0) | ((dst & 7) << 3) |
                             (mem ? kRbx : (src & 7))));
        if (mem) emit(disp);
    }
}

// XADD, CMPXCHG and XCHG (registers and memory), and LOCK on a
// read-modify-write.
void ProgramBuilder::atomic() {
    const u8 w = width();
    const Rm rm = chance(40) ? Rm{Mode::Reg, dst_reg(w, true), 0} : data_rm(w);
    const bool lock = rm.mem() && chance(60);
    const u8 byte = w == 1 ? 0 : 1;
    const std::string prefix = lock ? "lock " : "";
    const u32 k = below(rm.mem() ? 5 : 3);
    if (k == 2) {
        const u8 reg = dst_reg(w, true);
        note("xchg " + rm_name(rm, w, true) + ", " + reg_name(reg, w),
             rm.mem() ? "xchg m,r" : "xchg r,r");
        emit_insn({static_cast<u8>(0x86 + byte)}, w, reg, rm, 0, 0, w == 1, w == 8);
        return;
    }
    if (k < 2) {
        const bool xadd = k == 0;
        const u8 reg = xadd ? dst_reg(w, true) : src_reg(w, true);
        const std::string name = prefix + (xadd ? "xadd" : "cmpxchg");
        note(name + " " + rm_name(rm, w, true) + ", " + reg_name(reg, w),
             name + (rm.mem() ? " m,r" : " r,r"));
        if (lock) emit(0xF0);
        emit_insn({0x0F, static_cast<u8>((xadd ? 0xC0 : 0xB0) + byte)}, w, reg, rm, 0, 0,
                  w == 1, w == 8);
        return set_flags(kAllFlags, 0);
    }
    if (k == 3) {
        static const u8 ops[] = {kAdd, kOr, kAnd, kSub, kXor};
        const u8 op = pick(ops);
        const u8 reg = src_reg(w, true);
        note("lock " + std::string(kAluNames[op]) + " " + rm_name(rm, w, true) + ", " +
                 reg_name(reg, w), "lock alu m,r");
        emit(0xF0);
        emit_insn({static_cast<u8>(op * 8 + byte)}, w, reg, rm, 0, 0, w == 1, w == 8);
        if (alu_is_logic(op)) return set_flags(kLogicDefined, kAF);
        return set_flags(kAllFlags, 0);
    }
    const u8 dec = static_cast<u8>(below(2));
    note(std::string(dec != 0 ? "lock dec " : "lock inc ") + rm_name(rm, w, true),
         "lock inc/dec m");
    emit(0xF0);
    emit_insn({static_cast<u8>(0xFE + byte)}, w, dec, rm, 0, 0, false, w == 8);
    set_flags(kOF | kSF | kZF | kAF | kPF, 0);
}

void ProgramBuilder::any_insn() {
    const u32 k = below(100);
    if (k < 13) alu(Target::Normal);
    else if (k < 18) test(Target::Normal);
    else if (k < 21) incdec(Target::Normal);
    else if (k < 23) negnot(Target::Normal);
    else if (k < 28) shift(Target::Normal);
    else if (k < 30) imul(Target::Normal);
    else if (k < 32) flag_misc();
    else if (k < 43) mov(Target::Normal);
    else if (k < 47) cmov(Target::Normal);
    else if (k < 50) setcc(Target::Normal);
    else if (k < 53) carry();
    else if (k < 55) save_flags();
    else if (k < 60) bit_test();
    else if (k < 64) integer_misc();
    else if (k < 68) atomic();
    else if (k < 78) sse(Target::Normal);
    else if (k < 91) sse_fp();
    else sse_misc();
}

Program ProgramBuilder::build_trace(bool calls) {
    struct CallSite { usize disp_at; usize callee; };
    std::vector<CallSite> call_sites;
    std::vector<CallSite> detours;
    struct Skip { usize disp_at; u32 left; u64 defined; };
    std::vector<Skip> open;
    const u32 n = 6 + below(28);
    const u32 fault_at = chance(m_fault_percent) ? below(n) : n + 1;
    const auto land = [&](bool all) {
        // A taken branch arrives with the flags it left with.
        std::erase_if(open, [&](Skip& s) {
            if (!all && s.left != 0) { --s.left; return false; }
            m_p.code[s.disp_at] = static_cast<u8>(m_p.code.size() - s.disp_at - 1);
            m_defined &= s.defined;
            return true;
        });
    };
    u32 diamonds = 0;
    for (u32 i = 0; i < n; ++i) {
        land(false);
        if (i == fault_at) {
            if (chance(25)) {
                m_p.has_fault = true;
                sse(chance(50) ? Target::ReadFault : Target::WriteFault);
            } else {
                fault_insn();
            }
            continue;
        }
        if (open.size() < 3 && chance(22)) {
            if (chance(60)) chance(50) ? alu(Target::Normal, kCmp) : test(Target::Normal);
            if (const u8 c = pick_cc(); c != 16) {
                note(std::string("j") + kCcNames[c] + " +", "skip");
                emit(static_cast<u8>(0x70 + c));
                emit(0);
                open.push_back({m_p.code.size() - 1, 1 + below(5), m_defined});
                continue;
            }
        }
        if (calls && chance(12)) {
            const usize callee = below(kCalleeCount);
            const Callee& f = kCallees[callee];
            const bool indirect = chance(30);
            note(std::string(indirect ? "call [mem] " : "call ") + f.name, "call");
            if (indirect) {
                emit(0xFF);
                emit(0x15);
                emit_imm(kCalleeTable + 8 * callee - (kCode + m_p.code.size() + 4), 4);
            } else {
                emit(0xE8);
                call_sites.push_back({m_p.code.size(), callee});
                emit_imm(0, 4);
            }
            set_flags(f.defines, f.undefines);
            continue;
        }
        if (calls && chance(8)) {
            // A callee's code without its RET, and a JMP back.
            const usize body = 1 + below(4);
            const u64 before = m_defined;
            const u8 cc = chance(60) ? pick_cc() : u8{16};
            note((cc != 16 ? std::string("j") + kCcNames[cc] : std::string("jmp")) +
                     " to " + kCallees[body].name, "detour");
            if (cc != 16) {
                emit(0x0F);
                emit(static_cast<u8>(0x80 + cc));
            } else {
                emit(0xE9);
            }
            detours.push_back({m_p.code.size(), body});
            emit_imm(0, 4);
            set_flags(kCallees[body].defines, kCallees[body].undefines);
            if (cc != 16) m_defined &= before;
            continue;
        }
        if (open.size() < 3 && chance(6)) {
            // What it skips runs only when an open Jcc lands there.
            note("jmp +", "jump");
            emit(0xEB);
            emit(0);
            open.push_back({m_p.code.size() - 1, 1 + below(5), m_defined});
            continue;
        }
        if (diamonds == 0 && open.empty() && chance(4)) { diamond(); ++diamonds; }
        else any_insn();
    }
    land(true);
    if (chance(35)) {
        // Up to four turns; the ADD defines every flag for the next one.
        note("add byte [rbx+0x7e], 0x40", "loop");
        for (const u8 b : {u8{0x80}, u8{0x43}, kLoopDisp, u8{0x40}}) emit(b);
        m_defined = kAllFlags;
        note("jnc start", "loop");
        emit(0x0F);
        emit(0x83);
        emit_imm(u64{0} - (m_p.code.size() + 4), 4);
    }
    m_p.end = kCode + m_p.code.size();
    m_p.defined_at_end = m_defined;
    m_p.block_ends = {m_p.end};
    emit(0xF4);  // HLT: neither engine may run past the end
    if (!calls) return std::move(m_p);
    const auto call_at = [&](usize disp_at, GuestAddr target) {
        const u64 disp = target - (kCode + disp_at + 4);
        for (usize b = 0; b < 4; ++b) m_p.code[disp_at + b] = static_cast<u8>(disp >> (8 * b));
    };
    for (usize k = 0; k < kCalleeCount; ++k) {
        while (m_p.code.size() % 16 != 0) emit(0xCC);
        m_p.callees[k] = kCode + m_p.code.size();
        for (const u8 b : kCallees[k].code) emit(b);
    }
    call_at(m_p.callees[5] - kCode + 1, m_p.callees[2]);
    call_at(m_p.callees[10] - kCode + 7, m_p.callees[2]);
    call_at(m_p.callees[10] - kCode + 14, m_p.callees[1]);
    for (const CallSite& site : call_sites) call_at(site.disp_at, m_p.callees[site.callee]);
    for (const CallSite& site : detours) {
        const GuestAddr back = kCode + site.disp_at + 4;
        if (back != m_p.end) m_p.detours.push_back(back);
    }
    std::reverse(m_p.detours.begin(), m_p.detours.end());
    for (const CallSite& site : detours) {
        m_p.detours.push_back(kCode + m_p.code.size());
        call_at(site.disp_at, m_p.detours.back());
        const std::initializer_list<u8>& body = kCallees[site.callee].code;
        for (usize k = 0; k + 1 < body.size(); ++k) emit(body.begin()[k]);
        emit(0xE9);
        emit_imm(0, 4);
        call_at(m_p.code.size() - 4, kCode + site.disp_at + 4);
    }
    return std::move(m_p);
}

/// No instruction the JIT emits is zero: such a word is a branch whose target
/// was never filled in. The word behind BLR X30 is data, and zero in a counter
/// site without a counter. So are the instruction records of the interpreter
/// delegates (ADR X2 loads their addresses), the last thing in the block.
bool has_empty_word(const CompiledBlock& block) {
    const u32* records = nullptr;
    const auto find_records = [&records](const void* code, usize bytes) {
        const auto* const words = static_cast<const u32*>(code);
        for (usize i = 0; code != nullptr && i < bytes / 4; ++i) {
            if (words + i == records) return;
            if ((words[i] & 0x9F00001Fu) != 0x10000002u) continue;
            const i64 high = static_cast<i32>(words[i] << 8) >> 13;
            const u32* const at = words + i + high;
            if (records == nullptr || at < records) records = at;
        }
    };
    if (block.has_delegate) {
        find_records(block.code, block.code_size);
        find_records(block.cold_code(), block.cold_size);
    }
    const auto empty_in = [&records](const void* code, usize bytes) {
        constexpr u32 kBlrX30 = 0xD63F03C0u;
        const auto* const words = static_cast<const u32*>(code);
        for (usize i = 0; code != nullptr && i < bytes / 4; ++i) {
            if (words + i == records) return false;
            if (words[i] == 0 && (i == 0 || words[i - 1] != kBlrX30)) return true;
        }
        return false;
    };
    return empty_in(block.code, block.code_size) || empty_in(block.cold_code(), block.cold_size);
}

/// @p through_jcc: run on past conditional branches and through forward JMPs,
/// as a trace does (block_decoder.cpp), up to and including the first other
/// unconditional one.
BasicBlock decode_block(GuestMemory& memory, GuestAddr start, GuestAddr end,
                        bool through_jcc = false) {
    BasicBlock block;
    block.start_addr = start;
    block.is_64bit = true;
    std::vector<u8> bytes(end - start);
    if (!memory.read_bytes(start, bytes.data(), bytes.size())) return block;
    MemoryByteReader reader(bytes.data(), bytes.size());
    while (reader.remaining() > 0) {
        DecodedInstruction inst;
        if (decode_instruction(reader, DecodeMode::Mode64, inst) !=
            DecodeError::Success) {
            break;
        }
        if (const i64 gap = static_cast<i64>(inst.operands[0].imm);
            through_jcc && inst.opcode == Opcode::JMP_REL8 && gap >= 0 &&
            reader.skip(static_cast<usize>(gap))) {
            DecodedInstruction kept;
            kept.opcode = Opcode::NOP;
            kept.length = static_cast<u8>(inst.length + gap);
            block.instructions.push_back(kept);
            continue;
        }
        block.instructions.push_back(inst);
        if (!through_jcc) continue;
        if (inst.opcode == Opcode::JMP_REL8 || inst.opcode == Opcode::JMP_REL32 ||
            inst.opcode == Opcode::CALL_REL32 || inst.opcode == Opcode::CALL_RM64 ||
            inst.opcode == Opcode::RET_NEAR) {
            break;
        }
    }
    block.byte_length = static_cast<u32>(reader.position());
    block.instruction_count = static_cast<u32>(block.instructions.size());
    return block;
}

struct Outcome {
    std::string error;
    bool faulted{false};
    u64 fault_addr{0};
};

enum class Tier { Stencils, Ir, Mixed };
/// Hardware64 is Linear64 as x64 guests run on it: the reservation enforces the
/// guest's protection, a refused access arrives as a signal, and tier 1 keeps
/// XMM registers in V registers across memory accesses. View64 is Hardware64
/// with the program in the JIT view: its accesses are made at the guest address
/// itself, as in the x64 programs that run there.
enum class MemKind { Region64, Linear64, Hardware64, View64 };

const char* mem_name(MemKind mem) {
    switch (mem) {
    case MemKind::Region64: return "region64";
    case MemKind::Linear64: return "linear64";
    case MemKind::Hardware64: return "hardware64";
    case MemKind::View64: return "view64";
    }
    return "?";
}

const char* tier_name(Tier t) {
    switch (t) {
    case Tier::Stencils: return "tier0";
    case Tier::Ir: return "tier1";
    case Tier::Mixed: return "mixed";
    }
    return "?";
}

/// A quarter of the cases cannot build a lazy slow path on its first take: the
/// block is left at that instruction, which the interpreter runs.
class LazyStubRefusal {
public:
    explicit LazyStubRefusal(u64 pick) {
        set_cold_lazy_force_side_exit_for_test(pick == 6);
        set_cold_lazy_force_island_full_for_test(pick == 7);
    }
    ~LazyStubRefusal() {
        set_cold_lazy_force_side_exit_for_test(false);
        set_cold_lazy_force_island_full_for_test(false);
        reset_cold_eager_for_test();
    }
    LazyStubRefusal(const LazyStubRefusal&) = delete;
    LazyStubRefusal& operator=(const LazyStubRefusal&) = delete;
};

struct Stats {
    u64 cases{0};
    u64 fault_cases{0};
    u64 faults_taken{0};
    u64 declined_blocks{0};
    u64 handed_back{0};  ///< blocks whose entry proof failed
    u64 tier0_blocks{0};
    u64 tier1_blocks{0};
    u64 segmented_blocks{0};
    u64 dispatches{0};
    u64 direct_accesses{0};  ///< words that reach memory at the guest address
    u64 delegate_blocks{0};
    u64 native_insns{0};
    u64 block_insns{0};
    std::string rejected;  ///< the first block whose IR the verifier refused
};

/// Native CALL and RET with the CALL's continuation compiled behind it, as one
/// more part of the caller's trace (VITREO_JIT_CALL_CONT_INLINE); with
/// @p callees, the called function too (VITREO_JIT_CALLEE_INLINE).
class InlineCalls {
public:
    explicit InlineCalls(bool callees) {
        for (const char* name : kNames) setenv(name, "1", 1);
        setenv(kCallees, callees ? "1" : "0", 1);
        JitCompiler::enable_jit_link();
        JitCompiler::set_inline_cont_in_cold_code_for_test(true);
    }
    ~InlineCalls() {
        JitCompiler::set_inline_cont_in_cold_code_for_test(false);
        JitCompiler::disable_jit_link();
        for (const char* name : kNames) unsetenv(name);
        unsetenv(kCallees);
    }
    InlineCalls(const InlineCalls&) = delete;
    InlineCalls& operator=(const InlineCalls&) = delete;

private:
    static constexpr const char* kCallees = "VITREO_JIT_CALLEE_INLINE";
    static constexpr const char* kNames[] = {
        "VITREO_JIT_NATIVE_CALLRET",      "VITREO_JIT_NATIVE_CALLRET_ARENA",
        "VITREO_JIT_SHADOW_RET",          "VITREO_JIT_SHADOW_RSPIDX",
        "VITREO_JIT_SHADOW_CALL_IND",     "VITREO_JIT_CALL_CONT_INLINE",
        "VITREO_JIT_CALL_CONT_INLINE_IND"};
};

/// The JIT view on, whatever the process was started with and whatever it was
/// refused before; the faults taken under it count against nobody after it.
class JitViewOn {
public:
    JitViewOn() {
        reset_direct_refusals_for_test();
        if (const char* v = std::getenv(kName)) m_before = v;
        setenv(kName, "1", 1);
    }
    ~JitViewOn() {
        reset_direct_refusals_for_test();
        if (m_before) setenv(kName, m_before->c_str(), 1);
        else unsetenv(kName);
    }
    JitViewOn(const JitViewOn&) = delete;
    JitViewOn& operator=(const JitViewOn&) = delete;

private:
    static constexpr const char* kName = "VITREO_JIT_VIEW";
    std::optional<std::string> m_before;
};

class FlagFuzz {
public:
    FlagFuzz(Tier tier, MemKind mem, u64 seed_offset, bool traces = false, bool calls = false)
        : m_tier(tier), m_mem(mem), m_seed_offset(seed_offset), m_traces(traces),
          m_calls(calls) {}
    ~FlagFuzz() {
        if (m_view) unregister_linear_jit_view();
        if (m_registered) unregister_linear_reservation(m_memory->linear_base());
        s_base = 0;
    }

    /// False when the configuration cannot be set up (no linear reservation).
    bool init() {
        m_memory = std::make_unique<GuestMemory>();
        const usize kReservation = usize{1} << (m_mem == MemKind::View64 ? 41 : 32);
        if (m_mem != MemKind::Region64 &&
            !m_memory->enable_linear_reservation(kReservation)) {
            return false;
        }
        if (hardware()) {
            if (!install_linear_fault_handler() ||
                !m_memory->enable_linear_hardware_protection() ||
                (m_mem == MemKind::View64 && !m_memory->enable_linear_jit_view())) {
                return false;
            }
            m_registered = register_linear_reservation(m_memory->linear_base(), kReservation);
            if (!m_registered) return false;
        }
        if (m_mem != MemKind::View64) return map_layout();
        m_view_on.emplace();
        m_view = register_linear_jit_view(m_memory->linear_jit_view_low(),
                                          m_memory->linear_size());
        for (const GuestAddr base : kViewBases) {
            s_base = base;
            // The stack's host page at the first base has one protection.
            if (!m_view || !map_layout() ||
                !m_memory->map_region(kStack - 0x1000, 0x1000, MemoryProtection::ReadWrite)) {
                return false;
            }
        }
        return true;
    }

    bool map_layout() {
        if (!m_memory->map_region(kRegion, kRegionSize, MemoryProtection::ReadWrite) ||
            !m_memory->map_region(kStack, kStackSize, MemoryProtection::ReadWrite)) {
            return false;
        }
        std::vector<u8> ro(kRoSize);
        for (usize i = 0; i < ro.size(); ++i) ro[i] = static_cast<u8>(0x5B + i * 13);
        if (!m_memory->write_bytes(kRo, ro.data(), ro.size())) return false;
        return static_cast<bool>(
            m_memory->protect_region(kRo, kRoSize, MemoryProtection::Read));
    }

    std::optional<std::string> run_case(u64 seed) {
        if (m_mem == MemKind::View64) s_base = kViewBases[seed & 1];
        ProgramBuilder builder(seed, m_fault_percent, m_known_bugs);
        CpuState initial;
        builder.seed_state(initial);
        if (m_traces) ProgramBuilder::seed_sse_state(initial, seed);
        const std::vector<u8> data = builder.data_image();
        const Program program = m_traces ? builder.build_trace(m_calls) : builder.build();
        for (const std::string& f : program.forms) ++m_forms[f];
        ++m_stats.cases;
        if (program.has_fault) ++m_stats.fault_cases;

        std::vector<u8> image(kRo - kRegion, 0);
        std::copy(program.code.begin(), program.code.end(),
                  image.begin() + (kCode - kRegion));
        std::copy(data.begin(), data.end(), image.begin() + (kData - kRegion));
        if (m_calls) {
            std::memcpy(image.data() + (kCalleeTable - kRegion), program.callees.data(),
                        sizeof program.callees);
        }

        if (!reset(image)) return std::string("cannot write the guest image");
        CpuState icpu = initial;
        const Outcome interp = run_interpreter(program, icpu);
        icpu.materialize_lazy_flags();
        const std::vector<u8> interp_mem = snapshot();

        if (!reset(image)) return std::string("cannot reset the guest image");
        CpuState jcpu = initial;
        const Outcome jit = run_jit(program, jcpu, seed);
        jcpu.materialize_lazy_flags();
        const std::vector<u8> jit_mem = snapshot();
        if (interp.faulted) ++m_stats.faults_taken;

        std::vector<std::string> diffs;
        if (interp.error.empty() && jit.error.empty()) {
            diffs = compare(program, interp, jit, icpu, jcpu, interp_mem, jit_mem);
            if (diffs.empty()) return std::nullopt;
        }
        return describe(seed, program, initial, interp, jit, diffs);
    }

    void run_all() {
        const bool raw = env_u64("VITREO_TEST_FLAG_FUZZ_RAW_SEED", 0) != 0;
        const u64 base = env_u64("VITREO_TEST_FLAG_FUZZ_SEED", kDefaultSeed) +
                         (raw ? 0 : m_seed_offset);
        const u64 count = env_u64("VITREO_TEST_FLAG_FUZZ_ITERATIONS", kDefaultIterations);
        m_fault_percent = static_cast<u32>(
            env_u64("VITREO_TEST_FLAG_FUZZ_FAULTS", kDefaultFaultPercent));
        m_known_bugs = env_u64("VITREO_TEST_FLAG_FUZZ_KNOWN_BUGS", 0) != 0;
        u64 failures = 0;
        for (u64 i = 0; i < count; ++i) {
            const std::optional<std::string> report = run_case(base + i);
            if (report && ++failures <= 5) ADD_FAILURE() << *report;
        }
        EXPECT_EQ(failures, 0u) << failures << " of " << count
                                << " cases diverged (first five reported)";
        std::printf(
            "[flag-fuzz] %s%s %s: %llu cases from seed %s (%llu with a fault, %llu "
            "faults taken); blocks declined=%llu handed back=%llu tier0=%llu tier1=%llu (segmented %llu) "
            "with-delegate=%llu; native insns %llu of %llu; %llu dispatches\n",
            tier_name(m_tier), m_traces ? " traces" : "", mem_name(m_mem),
            static_cast<unsigned long long>(count), hex(base).c_str(),
            static_cast<unsigned long long>(m_stats.fault_cases),
            static_cast<unsigned long long>(m_stats.faults_taken),
            static_cast<unsigned long long>(m_stats.declined_blocks),
            static_cast<unsigned long long>(m_stats.handed_back),
            static_cast<unsigned long long>(m_stats.tier0_blocks),
            static_cast<unsigned long long>(m_stats.tier1_blocks),
            static_cast<unsigned long long>(m_stats.segmented_blocks),
            static_cast<unsigned long long>(m_stats.delegate_blocks),
            static_cast<unsigned long long>(m_stats.native_insns),
            static_cast<unsigned long long>(m_stats.block_insns),
            static_cast<unsigned long long>(m_stats.dispatches));
        if (env_u64("VITREO_TEST_FLAG_FUZZ_COVERAGE", 0) != 0) {
            for (const auto& [form, n] : m_forms) {
                std::printf("[flag-fuzz]   %-24s %llu\n", form.c_str(),
                            static_cast<unsigned long long>(n));
            }
        }
    }

    const Stats& stats() const { return m_stats; }

private:
    /// The data is on a host page (16 KiB) of several protections at the first
    /// base and on a uniform one at the second; the stack the other way round.
    static constexpr GuestAddr kViewBases[] = {kLinearJitViewLow, kLinearJitViewLow + 0x102000};

    bool hardware() const {
        return m_mem == MemKind::Hardware64 || m_mem == MemKind::View64;
    }

    bool reset(const std::vector<u8>& image) {
        const std::vector<u8> stack(kStackSize, 0);
        return m_memory->write_bytes(kRegion, image.data(), image.size()) &&
               m_memory->write_bytes(kStack, stack.data(), stack.size());
    }

    std::vector<u8> snapshot() {
        std::vector<u8> out(kRegionSize + kStackSize, 0);
        if (!m_memory->read_bytes(kRegion, out.data(), kRegionSize) ||
            !m_memory->read_bytes(kStack, out.data() + kRegionSize, kStackSize)) {
            ADD_FAILURE() << "cannot read the guest image";
        }
        return out;
    }

    Outcome run_interpreter(const Program& program, CpuState& cpu) {
        Outcome out;
        math::apply_sse_rounding(cpu.sse.mxcsr);
        math::discard_sse_exceptions();
        Interpreter interp(cpu, *m_memory);
        for (int steps = 0; cpu.rip != program.end; ++steps) {
            if (steps == 1024) { out.error = "interpreter did not reach the end"; break; }
            const ExecResult r = interp.step();
            if (r == ExecResult::Exception) {
                out.faulted = true;
                out.fault_addr = interp.context().exception_addr;
                break;
            }
            if (r != ExecResult::Continue && r != ExecResult::Branch) {
                out.error = "interpreter stopped (ExecResult " +
                            std::to_string(static_cast<int>(r)) + ") at " + hex(cpu.rip);
                break;
            }
        }
        cpu.sse.mxcsr |= math::harvest_sse_exceptions();
        return out;
    }

    Outcome run_jit(const Program& program, CpuState& cpu, u64 seed) {
        Outcome out;
        std::vector<std::unique_ptr<BasicBlock>> blocks;
        std::mt19937_64 tier_rng(seed ^ 0x9E3779B97F4A7C15ull);
        const LazyStubRefusal refusal(hardware() ? tier_rng() & 7 : 0);
        // Linked, and with the callees in place, a program with calls is one
        // dispatch: the callees return into the caller's trace.
        const bool linked = m_calls && (tier_rng() & 7) != 0;
        BlockCache cache;
        JitCompiler jit(*m_memory);
        std::unordered_map<GuestAddr, CompiledBlock> unlinked;
        if (m_calls) {
            jit.set_block_cache(&cache);
            std::vector<GuestAddr> entries;
            for (usize k = 0; k < kCalleeCount; ++k) {
                if (kCallees[k].far_exit != 0)
                    entries.push_back(program.callees[k] + kCallees[k].far_exit);
            }
            entries.insert(entries.end(), program.callees.begin(), program.callees.end());
            entries.insert(entries.end(), program.detours.begin(), program.detours.end());
            for (const GuestAddr callee : entries) {
                if (!linked) break;
                BasicBlock* const block = cache.insert(decode_block(
                    *m_memory, callee, kCode + program.code.size(), true));
                IrTierThreshold tier(m_tier == Tier::Stencils ? kStencilsOnly : kIrFirst);
                CompiledBlock* const compiled = block ? jit.compile(*block) : nullptr;
                if (compiled == nullptr) {
                    out.error = "JIT declined a callee";
                    return out;
                }
                if (has_empty_word(*compiled)) {
                    out.error = "a word of a callee was never filled in";
                    return out;
                }
                jit.publish_compiled_block(*block, *compiled);
            }
        }
        math::discard_sse_exceptions();
        for (int hops = 0; cpu.rip != program.end; ++hops) {
            if (hops == 256) { out.error = "JIT did not reach the end"; break; }
            ++m_stats.dispatches;
            GuestAddr stop = 0;
            for (const GuestAddr e : program.block_ends) {
                if (e > cpu.rip) { stop = e; break; }
            }
            if (m_calls && stop == 0) stop = kCode + program.code.size();
            if (cpu.rip < kCode || stop == 0) {
                out.error = "JIT left the program at " + hex(cpu.rip);
                break;
            }
            BasicBlock* block = m_calls ? cache.lookup(cpu.rip) : nullptr;
            BasicBlock decoded;
            // A callee runs many times, and the JIT gives up on a block it is
            // asked for again and again.
            if (const auto it = unlinked.find(cpu.rip); it != unlinked.end()) {
                if (!run_block(jit, it->second, program, cpu, out)) break;
                continue;
            }
            if (block != nullptr && block->compiled_code != nullptr) {
                CompiledBlock compiled = compiled_from_cache(*block);
                if (!run_block(jit, compiled, program, cpu, out)) break;
                continue;
            }
            if (block == nullptr) decoded = decode_block(*m_memory, cpu.rip, stop, m_traces);
            if (block == nullptr && m_calls) {
                block = cache.insert(std::move(decoded));
            } else if (block == nullptr) {
                blocks.push_back(std::make_unique<BasicBlock>(std::move(decoded)));
                block = blocks.back().get();
            }
            if (block == nullptr || block->instruction_count == 0) {
                out.error = "no instruction decoded at " + hex(cpu.rip);
                break;
            }
            int threshold = kStencilsOnly;
            if (m_tier == Tier::Ir) threshold = kIrFirst;
            if (m_tier == Tier::Mixed) threshold = (tier_rng() & 1) ? kIrFirst : kStencilsOnly;
            CompiledBlock* compiled = nullptr;
            {
                IrTierThreshold tier(threshold);
                const u64 rejected = ir::verifier_rejections();
                compiled = jit.compile(*block);
                if (ir::verifier_rejections() != rejected && m_stats.rejected.empty()) {
                    std::vector<u8> bytes(block->byte_length);
                    (void)m_memory->read_bytes(block->start_addr, bytes.data(), bytes.size());
                    m_stats.rejected = hex(block->start_addr) + ":";
                    for (const u8 b : bytes) m_stats.rejected += " " + hex(b);
                }
                if (compiled != nullptr) {
                    if (jit.ir_emit_active()) ++m_stats.tier1_blocks;
                    else ++m_stats.tier0_blocks;
                    if (jit.mixed_segment_count() != 0) ++m_stats.segmented_blocks;
                }
            }
            if (compiled == nullptr) {
                // The run loop interprets a block the compiler refuses.
                ++m_stats.declined_blocks;
                if (!interpret_one(cpu, out)) break;
                continue;
            }
            if (has_empty_word(*compiled)) {
                out.error = "a word of the block at " + hex(cpu.rip) + " was never filled in";
                break;
            }
            // A signed image's build of the same block: its guards and arms
            // differ, and the emitter's own checks abort on a bad state.
            if (hardware() && (tier_rng() & 3) == 0) {
                IrTierThreshold tier(threshold);
                StoredEmission emission;
                (void)jit.compile_for_image(*block, emission);
            }
            if (compiled->has_delegate) ++m_stats.delegate_blocks;
            if (m_mem == MemKind::View64) m_stats.direct_accesses += direct_accesses(*compiled);
            m_stats.native_insns += compiled->native_insns;
            m_stats.block_insns += block->instruction_count;
            if (linked) jit.publish_compiled_block(*block, *compiled);
            else if (m_calls) unlinked.emplace(cpu.rip, *compiled);
            if (!run_block(jit, *compiled, program, cpu, out)) break;
        }
        cpu.sse.mxcsr |= math::harvest_sse_exceptions();
        return out;
    }

    static u64 direct_accesses(const CompiledBlock& block) {
        std::vector<u32> words(block.code_size / 4);
        std::memcpy(words.data(), block.code, words.size() * 4);
        return static_cast<u64>(std::count_if(words.begin(), words.end(), [](u32 w) {
            return static_cast<bool>(decode_direct_access(w));
        }));
    }

    /// Likewise; the run loop's step for what the JIT does not take.
    bool interpret_one(CpuState& cpu, Outcome& out) {
        math::apply_sse_rounding(cpu.sse.mxcsr);
        cpu.materialize_lazy_flags();
        Interpreter interp(cpu, *m_memory);
        const ExecResult r = interp.step();
        if (r == ExecResult::Continue || r == ExecResult::Branch) return true;
        out.faulted = r == ExecResult::Exception;
        out.fault_addr = interp.context().exception_addr;
        if (!out.faulted) out.error = "JIT declined the block at " + hex(cpu.rip);
        return false;
    }

    /// False when the program is over: a fault, or an error in @p out.
    bool run_block(JitCompiler& jit, CompiledBlock& compiled, const Program& program,
                          CpuState& cpu, Outcome& out) {
        const JitExecResult r = test::execute_like_dispatcher(jit, compiled, cpu);
        if (cpu.pending_raise.active) {
            out.faulted = true;
            if (cpu.pending_raise.code != kAccessViolation) {
                out.error = "JIT raised " + hex(cpu.pending_raise.code) + " at " +
                            hex(cpu.rip);
            } else if (cpu.pending_raise.num_args >= 2) {
                out.fault_addr = cpu.pending_raise.args[1];
            }
            return false;
        }
        if (r == JitExecResult::Unsupported && cpu.rip != program.end) {
            // The run loop interprets an instruction a block hands back.
            ++m_stats.handed_back;
            return interpret_one(cpu, out);
        }
        // A continuation is decoded by the JIT itself, the HLT included.
        if (r != JitExecResult::Continue && cpu.rip != program.end) {
            out.error = "JIT stopped (JitExecResult " +
                        std::to_string(static_cast<int>(r)) + ") at " + hex(cpu.rip);
            return false;
        }
        return true;
    }

    std::vector<std::string> compare(const Program& program, const Outcome& io,
                                     const Outcome& jo, const CpuState& interp,
                                     const CpuState& jit,
                                     const std::vector<u8>& interp_mem,
                                     const std::vector<u8>& jit_mem) {
        std::vector<std::string> diffs;
        if (io.faulted != jo.faulted) {
            diffs.push_back(std::string("fault: interp=") + (io.faulted ? "yes" : "no") +
                            " jit=" + (jo.faulted ? "yes" : "no"));
        } else if (io.faulted && io.fault_addr != jo.fault_addr) {
            diffs.push_back("fault address: interp=" + hex(io.fault_addr) +
                            " jit=" + hex(jo.fault_addr));
        }
        for (u8 r = 0; r < 16; ++r) {
            const u64 a = interp.gpr.get64(r);
            const u64 b = jit.gpr.get64(r);
            if (a != b) {
                diffs.push_back(reg_name(r, 8) + ": interp=" + hex(a) + " jit=" + hex(b));
            }
        }
        for (u8 r = 0; r < 16; ++r) {
            for (u8 half = 0; half < 2; ++half) {
                const u64 a = interp.sse.xmm[r].u64_[half];
                const u64 b = jit.sse.xmm[r].u64_[half];
                if (a != b) {
                    diffs.push_back("xmm" + std::to_string(r) + "[" + std::to_string(half) +
                                    "]: interp=" + hex(a) + " jit=" + hex(b));
                }
            }
        }
        if (const u32 a = interp.sse.mxcsr & ~program.mxcsr_ignored,
                      b = jit.sse.mxcsr & ~program.mxcsr_ignored;
            a != b) {
            diffs.push_back("mxcsr: interp=" + hex(a) + " jit=" + hex(b));
        }
        if (interp.rip != jit.rip) {
            diffs.push_back("rip: interp=" + hex(interp.rip) + " jit=" + hex(jit.rip));
        }
        const u64 compared = io.faulted ? program.defined_before(interp.rip)
                                        : program.defined_at_end;
        static const struct { u64 bit; const char* name; } flags[] = {
            {kCF, "CF"}, {kPF, "PF"}, {kAF, "AF"}, {kZF, "ZF"}, {kSF, "SF"}, {kOF, "OF"}};
        for (const auto& f : flags) {
            if ((compared & f.bit) == 0) continue;
            const bool a = (interp.flags.rflags & f.bit) != 0;
            const bool b = (jit.flags.rflags & f.bit) != 0;
            if (a != b) {
                diffs.push_back(std::string(f.name) + ": interp=" + std::to_string(a) +
                                " jit=" + std::to_string(b));
            }
        }
        usize memory_diffs = 0;
        for (usize i = 0; i < interp_mem.size(); ++i) {
            if (interp_mem[i] == jit_mem[i]) continue;
            const GuestAddr addr = i < kRegionSize ? kRegion + i : kStack + (i - kRegionSize);
            if (++memory_diffs <= 8) {
                diffs.push_back("mem[" + hex(addr) + "]: interp=" + hex(interp_mem[i]) +
                                " jit=" + hex(jit_mem[i]));
            }
        }
        if (memory_diffs > 8) {
            diffs.push_back(std::to_string(memory_diffs - 8) + " more memory bytes");
        }
        return diffs;
    }

    std::string describe(u64 seed, const Program& program, const CpuState& initial,
                         const Outcome& io, const Outcome& jo,
                         const std::vector<std::string>& diffs) const {
        std::ostringstream out;
        out << tier_name(m_tier) << ' '
            << mem_name(m_mem) << " case seed "
            << hex(seed) << "\n  bytes:";
        for (GuestAddr i = 0; kCode + i < program.end; ++i) {
            out << ' ' << std::hex << (program.code[i] < 0x10 ? "0" : "")
                << static_cast<unsigned>(program.code[i]) << std::dec;
        }
        out << "\n  program (address, flags defined before, block ends marked |):";
        for (const Insn& i : program.insns) {
            const bool starts_block =
                std::find(program.block_ends.begin(), program.block_ends.end(), i.addr) !=
                program.block_ends.end();
            out << "\n    " << (starts_block ? "| " : "  ") << hex(i.addr) << ' '
                << flag_names(i.defined_before) << "  " << i.text;
        }
        out << "\n  flags defined at end: " << flag_names(program.defined_at_end);
        out << "\n  initial: rflags=" << hex(initial.flags.rflags)
            << " mxcsr=" << hex(initial.sse.mxcsr);
        for (const u8 x : {0, 1, 2, 3, 8, 9}) {
            out << " xmm" << int{x} << '=' << hex(initial.sse.xmm[x].u64_[1]) << ':'
                << hex(initial.sse.xmm[x].u64_[0]);
        }
        for (u8 r = 0; r < 16; ++r) {
            out << ' ' << reg_name(r, 8) << '=' << hex(initial.gpr.get64(r));
        }
        if (!io.error.empty()) out << "\n  " << io.error;
        if (!jo.error.empty()) out << "\n  " << jo.error;
        if (io.faulted) out << "\n  interpreter faulted at " << hex(io.fault_addr);
        if (jo.faulted) out << "\n  jit faulted at " << hex(jo.fault_addr);
        for (const std::string& d : diffs) out << "\n  " << d;
        out << "\n  rerun: VITREO_TEST_FLAG_FUZZ_SEED=" << hex(seed)
            << " VITREO_TEST_FLAG_FUZZ_ITERATIONS=1 VITREO_TEST_FLAG_FUZZ_RAW_SEED=1"
            << " VITREO_TEST_FLAG_FUZZ_FAULTS=" << m_fault_percent
            << (m_known_bugs ? " VITREO_TEST_FLAG_FUZZ_KNOWN_BUGS=1" : "");
        return out.str();
    }

    Tier m_tier;
    MemKind m_mem;
    u64 m_seed_offset;
    bool m_traces;
    bool m_calls;
    u32 m_fault_percent{kDefaultFaultPercent};
    bool m_known_bugs{false};
    bool m_registered{false};
    bool m_view{false};
    std::optional<JitViewOn> m_view_on;
    std::unique_ptr<GuestMemory> m_memory;
    Stats m_stats;
    std::map<std::string, u64> m_forms;
};

void run_fuzz(Tier tier, MemKind mem, u64 seed_offset, bool traces = false,
              bool calls = false) {
    FlagFuzz fuzz(tier, mem, seed_offset, traces, calls);
    if (!fuzz.init()) {
        if (mem != MemKind::Region64) GTEST_SKIP() << "no linear reservation";
        FAIL() << "cannot map the fuzz region";
    }
    const u64 rejected = ir::verifier_rejections();
    fuzz.run_all();
    EXPECT_EQ(ir::verifier_rejections(), rejected)
        << "the frontend or a pass built IR that the verifier refuses, first for "
        << fuzz.stats().rejected;
    EXPECT_LE(fuzz.stats().declined_blocks * 100,
              fuzz.stats().tier0_blocks + fuzz.stats().tier1_blocks)
        << "the compiler refuses more than one block in a hundred";
    if (mem == MemKind::View64 && fuzz.stats().cases >= 100) {
        EXPECT_GT(fuzz.stats().direct_accesses, 100u) << "the blocks do not use the JIT view";
    }
    if (tier != Tier::Stencils) {
        EXPECT_GT(fuzz.stats().tier1_blocks, 0u)
            << "no block reached Tier 1: the IR gate is closed or Tier 1 "
               "declined every generated block";
    }
    if (tier != Tier::Stencils && traces) {
        EXPECT_GT(fuzz.stats().segmented_blocks, 0u)
            << "no trace was cut into tier-1 and tier-0 segments";
    }
}

}  // namespace

TEST(JitFlagFuzz, Tier0Region64MatchesInterpreter) {
    run_fuzz(Tier::Stencils, MemKind::Region64, 0);
}

TEST(JitFlagFuzz, Tier0Linear64MatchesInterpreter) {
    run_fuzz(Tier::Stencils, MemKind::Linear64, u64{1} << 32);
}

// Tier 1 declines a block it cannot lower and the stencils compile it
// instead, so some of these blocks still run on the stencils (the summary
// line counts both).
TEST(JitFlagFuzz, Tier1Region64MatchesInterpreter) {
    run_fuzz(Tier::Ir, MemKind::Region64, u64{2} << 32);
}

TEST(JitFlagFuzz, Tier1Linear64MatchesInterpreter) {
    run_fuzz(Tier::Ir, MemKind::Linear64, u64{3} << 32);
}

TEST(JitFlagFuzz, MixedTiersLinear64MatchInterpreter) {
    run_fuzz(Tier::Mixed, MemKind::Linear64, u64{4} << 32);
}

TEST(JitFlagFuzz, Tier0TracesLinear64MatchInterpreter) {
    run_fuzz(Tier::Stencils, MemKind::Linear64, u64{5} << 32, /*traces=*/true);
}

TEST(JitFlagFuzz, SegmentedTracesRegion64MatchInterpreter) {
    run_fuzz(Tier::Ir, MemKind::Region64, u64{6} << 32, /*traces=*/true);
}

TEST(JitFlagFuzz, SegmentedTracesLinear64MatchInterpreter) {
    run_fuzz(Tier::Ir, MemKind::Linear64, u64{7} << 32, /*traces=*/true);
}

TEST(JitFlagFuzz, Tier1Hardware64MatchesInterpreter) {
    run_fuzz(Tier::Ir, MemKind::Hardware64, u64{8} << 32);
}

TEST(JitFlagFuzz, SegmentedTracesHardware64MatchInterpreter) {
    run_fuzz(Tier::Ir, MemKind::Hardware64, u64{9} << 32, /*traces=*/true);
}

TEST(JitFlagFuzz, Tier0View64MatchesInterpreter) {
    run_fuzz(Tier::Stencils, MemKind::View64, u64{15} << 32);
}

TEST(JitFlagFuzz, Tier1View64MatchesInterpreter) {
    run_fuzz(Tier::Ir, MemKind::View64, u64{16} << 32);
}

TEST(JitFlagFuzz, MixedTierTracesView64MatchInterpreter) {
    run_fuzz(Tier::Mixed, MemKind::View64, u64{17} << 32, /*traces=*/true);
}

void run_call_fuzz(Tier tier, u64 seed_offset, bool callees,
                   MemKind mem = MemKind::Hardware64) {
    const InlineCalls inline_calls(callees);
    if (!JitCompiler::link_edge_enabled(JitCompiler::LinkEdge::CallRel)) {
        GTEST_SKIP() << "CALL rel direct links are disabled";
    }
    const u64 before = JitCompiler::inline_cont_registered_for_test();
    run_fuzz(tier, mem, seed_offset, /*traces=*/true, /*calls=*/true);
    const u64 inlined = JitCompiler::inline_cont_registered_for_test() - before;
    std::printf("[flag-fuzz] %llu continuations inlined\n",
                static_cast<unsigned long long>(inlined));
    EXPECT_GT(inlined, 0u);
}

TEST(JitFlagFuzz, NativeCallsTier0MatchInterpreter) {
    run_call_fuzz(Tier::Stencils, u64{10} << 32, /*callees=*/false);
}

TEST(JitFlagFuzz, NativeCallsTier1MatchInterpreter) {
    run_call_fuzz(Tier::Ir, u64{11} << 32, /*callees=*/false);
}

TEST(JitFlagFuzz, InlineCallsTier0MatchInterpreter) {
    run_call_fuzz(Tier::Stencils, u64{12} << 32, /*callees=*/true);
}

TEST(JitFlagFuzz, InlineCallsTier1MatchInterpreter) {
    run_call_fuzz(Tier::Ir, u64{13} << 32, /*callees=*/true);
}

TEST(JitFlagFuzz, InlineCallsMixedTiersMatchInterpreter) {
    run_call_fuzz(Tier::Mixed, u64{14} << 32, /*callees=*/true);
}

TEST(JitFlagFuzz, NativeCallsTier0View64MatchInterpreter) {
    run_call_fuzz(Tier::Stencils, u64{18} << 32, /*callees=*/false, MemKind::View64);
}

TEST(JitFlagFuzz, NativeCallsTier1View64MatchInterpreter) {
    run_call_fuzz(Tier::Ir, u64{19} << 32, /*callees=*/false, MemKind::View64);
}

TEST(JitFlagFuzz, InlineCallsMixedTiersView64MatchInterpreter) {
    run_call_fuzz(Tier::Mixed, u64{20} << 32, /*callees=*/true, MemKind::View64);
}
