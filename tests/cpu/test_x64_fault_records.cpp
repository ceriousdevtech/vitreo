// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_x64_fault_records.cpp
/// @brief What a read-modify-write instruction and a divide report when they
///        cannot complete, in the interpreter and in each translated tier.
///
/// tests/oracle_data/rmw_divide_fault_probe.expected is the recording of an
/// Intel processor under Windows 11 (tools/oracle_probe/rmw_divide_fault_probe.c):
/// one line for each instruction and place. This file has the same machine code.
/// rmw_divide_fault_probe.x86.expected is the 32-bit build of the same program.

#include <gtest/gtest.h>

#include "jit_crypto_test_harness.hpp"
#include "x64_corpus_runner.hpp"

#include <fstream>
#include <map>
#include <string>

#if defined(__aarch64__)

namespace {

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::x64_corpus;

struct Form {
    const char* name;
    const char* before;       ///< loads the operands
    const char* instruction;
};

// Entered with RAX = the address and RCX = RDX = the count.
constexpr Form kForms[] = {
    {"add", "", "830001"},
    {"cmp", "", "833801"},
    {"test", "", "f70001000000"},
    {"neg", "", "f718"},
    {"notb", "", "f610"},
    {"xadd", "", "0fc110"},
    {"xchg", "", "8710"},
    {"cmpxchg", "", "0fb110"},
    {"cmpxchg8b", "", "0fc708"},
    {"shl1", "", "d120"},
    {"shlcl", "", "d320"},
    {"sarcl", "", "d238"},
    {"rolcl", "", "66d300"},
    {"rclcl", "", "d310"},
    {"rcrcl", "", "d218"},
    {"shlimm0", "", "c12000"},
    {"shldcl", "", "0fa510"},
    {"shrdimm0", "", "0fac1000"},
    {"bt", "", "0fba2003"},
    {"bts", "", "0fba2803"},
    {"btcr", "", "0fbb08"},
    {"movload", "", "8b10"},
    {"movstore", "", "8910"},
    {"setcc", "", "0f9400"},
    {"div8zero", "b83412000031c9", "f6f1"},
    {"div8over", "b834120000b901000000", "f6f1"},
    {"div16over", "ba01000000b901000000", "66f7f1"},
    {"div32zero", "31c9", "f7f1"},
    {"div32over", "ba01000000b901000000", "f7f1"},
    {"idiv8over", "b800400000b901000000", "f6f9"},
    {"idiv32min", "b80000008099b9ffffffff", "f7f9"},
    {"idiv32zero", "31c9", "f7f9"},
    {"divmover", "ba05000000", "f730"},
    {"idivmzero", "", "f77804"},
    {"divmfault", "", "f7b000000100"},
    {"div64over", "ba01000000b901000000", "48f7f1"},
    {"idiv64min", "48b80000000000000080489948c7c1ffffffff", "48f7f9"},
    {"div64zero", "31c9", "48f7f1"},
    {"cmpxchg16b", "", "480fc708"},
    {"aam0", "", "d400"},   // 32-bit only
};

constexpr GuestAddr kReadOnly = 0x10000200000ull;
constexpr u64 kFlags = 0x8D7;   // CF PF AF ZF SF OF

/// The registers `before` leaves, by the interpreter: moves of constants.
void run_before(GuestMemory& memory, State& state, const std::vector<u8>& code) {
    if (code.empty()) return;
    constexpr GuestAddr kScratch = Machine::kCode + Machine::kCodeBytes - 2 * Machine::kProgramBytes;
    ASSERT_TRUE(memory.write_bytes(kScratch, code.data(), code.size()));
    CpuState cpu;
    cpu.init_long_mode();
    cpu.rip = kScratch;
    cpu.flags.rflags = state.rflags;
    for (u8 g = 0; g < 16; ++g) cpu.gpr.set64(g, state.gpr[g]);
    Interpreter interpreter(cpu, memory);
    while (cpu.rip < kScratch + code.size())
        ASSERT_EQ(interpreter.step(), ExecResult::Continue);
    for (u8 g = 0; g < 16; ++g) state.gpr[g] = cpu.gpr.get64(g);
    state.rflags = cpu.flags.rflags;
}

TEST(X64FaultRecords, RewritesAndDividesReportWhatWindowsDoes) {
    std::map<std::string, const Form*> forms;
    for (const Form& form : kForms) forms[form.name] = &form;
    Machine machine;
    ASSERT_TRUE(machine.prepare());
    GuestMemory& memory = machine.memory();
    ASSERT_TRUE(memory.map_region(kReadOnly, 0x1000, MemoryProtection::Read));

    std::ifstream recording(std::string(VITREO_TEST_SOURCE_DIR) +
                            "/../oracle_data/rmw_divide_fault_probe.expected");
    ASSERT_TRUE(recording.is_open());
    u32 lines = 0;
    for (std::string line; std::getline(recording, line);) {
        SCOPED_TRACE(line);
        ++lines;
        const std::string name = line.substr(0, line.find(' '));
        ASSERT_TRUE(forms.contains(name));
        const std::vector<u8> before = bytes_of(forms[name]->before);
        Program program;
        program.id = name;
        program.code = before;
        const std::vector<u8> instruction = bytes_of(forms[name]->instruction);
        program.code.insert(program.code.end(), instruction.begin(), instruction.end());
        program.code.push_back(0xC3);

        const bool none = line.find("noaccess") != std::string::npos;
        const bool read_only = line.find("readonly") != std::string::npos;
        const GuestAddr at = none ? Machine::kBuffer - 0x1000 : read_only ? kReadOnly : Machine::kBuffer;
        Start start;
        start.gpr[0] = at;
        start.gpr[1] = start.gpr[2] = line.find("count 0") == std::string::npos ? 1 : 0;
        start.gpr[4] = Machine::kStack + 0x10000;
        start.rflags = 0x2 | kFlags;
        start.mxcsr = 0x1F80;
        start.patches = {{0, bytes_of("0100000000000000")}};

        Expected end;
        static_cast<State&>(end) = start;
        end.rflags_mask = kFlags;
        run_before(memory, end, before);
        const usize found = line.find("c00000");
        if (found == std::string::npos) {
            ASSERT_NE(line.find("no exception"), std::string::npos);
            end.gpr[4] += 8;
            end.rflags_mask = 0;   // CMP, TEST and BT write them
            if (name == "movload") end.gpr[2] = 0;
        } else {
            end.faults = true;
            end.fault_offset = static_cast<u32>(before.size());
            end.fault_code = static_cast<u32>(std::strtoul(line.c_str() + found, nullptr, 16));
            const usize access = line.find("access", found);
            if (end.fault_code == STATUS_ACCESS_VIOLATION) {
                int kind = -1, offset = -1;
                ASSERT_EQ(std::sscanf(line.c_str() + access, "access%d at%d", &kind, &offset), 2);
                end.fault_access = static_cast<u32>(kind);
                end.fault_addr = at + static_cast<u64>(offset);
            }
        }
        program.starts.push_back(start);
        program.results.push_back(end);
        for (const Tier tier : {Tier::Interpreter, Tier::Stencils, Tier::Optimized})
            for (const std::string& wrong : machine.run(program, tier)) ADD_FAILURE() << wrong;
        EXPECT_TRUE(machine.take_refused().empty());
    }
    EXPECT_EQ(lines, 114u);
}

namespace w = ws3test;

/// How a 32-bit program ends: past its code, or in an exception at @p rip.
struct End32 {
    u32 status;   ///< 0: no exception
    u64 rip;
    u32 access;
    u64 address;
};

/// Runs @p code from @p start by the interpreter and by the 32-bit JIT, with
/// @p prepare before each run and @p check after it.
template <typename Prepare, typename Check>
void run32(w::CryptoRig& rig, const std::vector<u8>& code, const CpuState& start, const End32& end,
           Prepare&& prepare, Check&& check) {
    struct Threshold {
        explicit Threshold(int entries) { JitCompiler::set_ir_tier_threshold_for_test(entries); }
        ~Threshold() { JitCompiler::set_ir_tier_threshold_for_test(-1); }
    };
    const bool faults = end.status != 0;
    prepare();
    ASSERT_TRUE(rig.mem().write_bytes(w::kCode, code.data(), code.size()));
    CpuState interpreted = start;
    Interpreter interpreter(interpreted, rig.mem());
    ExecResult result = ExecResult::Continue;
    while (result == ExecResult::Continue && interpreted.rip < w::kCode + code.size())
        result = interpreter.step();
    EXPECT_EQ(result == ExecResult::Exception, faults);
    EXPECT_EQ(interpreted.rip, end.rip);
    if (faults) {
        const ExecContext& context = interpreter.context();
        EXPECT_EQ(cpu_exception_to_status(context.exception), end.status);
        if (end.status == STATUS_ACCESS_VIOLATION) {
            EXPECT_EQ(context.exception_error, end.access);
            EXPECT_EQ(context.exception_addr, end.address);
        }
    }
    check();
    for (const int entries : {1 << 30, 0}) {
        SCOPED_TRACE(entries == 0 ? "tier 1 first" : "tier 0");
        const Threshold threshold(entries);
        prepare();
        const w::JitRun run = rig.jit(code, start, /*allow_delegate=*/true);
        EXPECT_TRUE(run.compiled);
        if (!run.compiled) continue;
        EXPECT_EQ(run.cpu.pending_raise.active, faults);
        EXPECT_EQ(run.cpu.rip, end.rip);
        for (u8 g = 0; g < 8; ++g)
            EXPECT_EQ(run.cpu.gpr.get32(g), interpreted.gpr.get32(g)) << int{g};
        if (faults && run.cpu.pending_raise.active) {
            EXPECT_EQ(run.cpu.pending_raise.code, end.status);
            if (end.status == STATUS_ACCESS_VIOLATION) {
                EXPECT_EQ(run.cpu.pending_raise.args[0], end.access);
                EXPECT_EQ(run.cpu.pending_raise.args[1], end.address);
            }
        }
        check();
    }
}

/// The 32-bit recording, by the interpreter and by the 32-bit JIT. Its rf
/// column belongs to the dispatcher, and INTO is an interrupt the run loop
/// turns into an exception: neither is compared here.
TEST(X64FaultRecords, RewritesAndDividesReportWhatWindowsDoesIn32Bits) {
    constexpr GuestAddr kReadOnly32 = 0x8000;
    std::map<std::string, const Form*> forms;
    for (const Form& form : kForms) forms[form.name] = &form;
    for (const w::MemCfg config : {w::MemCfg::NonLinear32, w::MemCfg::Linear32}) {
        SCOPED_TRACE(w::cfg_name(config));
        w::CryptoRig rig;
        if (!rig.init(config)) continue;
        GuestMemory& memory = rig.mem();
        const u64 data[2] = {1, 0};
        ASSERT_TRUE(memory.write_bytes(w::kData, reinterpret_cast<const u8*>(data), sizeof data));
        ASSERT_TRUE(memory.protect_region(kReadOnly32, 0x1000, MemoryProtection::Read));

        std::ifstream recording(std::string(VITREO_TEST_SOURCE_DIR) +
                                "/../oracle_data/rmw_divide_fault_probe.x86.expected");
        ASSERT_TRUE(recording.is_open());
        u32 lines = 0;
        for (std::string line; std::getline(recording, line);) {
            SCOPED_TRACE(line);
            ++lines;
            const std::string name = line.substr(0, line.find(' '));
            if (name == "into") continue;
            ASSERT_TRUE(forms.contains(name));
            std::vector<u8> code = bytes_of(forms[name]->before);
            const GuestAddr instruction = w::kCode + code.size();
            const std::vector<u8> tail = bytes_of(forms[name]->instruction);
            code.insert(code.end(), tail.begin(), tail.end());

            const GuestAddr at = line.find("noaccess") != std::string::npos ? w::kUnmapped
                               : line.find("readonly") != std::string::npos ? kReadOnly32
                                                                            : w::kData;
            const u32 count = line.find("count 0") == std::string::npos ? 1 : 0;
            CpuState start = rig.base();
            start.gpr.set32(0, static_cast<u32>(at));
            start.gpr.set32(1, count);
            start.gpr.set32(2, count);

            const usize found = line.find("c00000");
            const bool faults = found != std::string::npos;
            ASSERT_TRUE(faults || line.find("no exception") != std::string::npos);
            const u32 status = faults
                ? static_cast<u32>(std::strtoul(line.c_str() + found, nullptr, 16)) : 0;
            int access = 0, offset = 0;
            if (status == STATUS_ACCESS_VIOLATION) {
                ASSERT_EQ(std::sscanf(line.c_str() + line.find("access", found),
                                      "access%d at%d", &access, &offset), 2);
            }
            const End32 end{status, faults ? instruction : w::kCode + code.size(),
                            static_cast<u32>(access), at + static_cast<u64>(offset)};
            run32(rig, code, start, end, [] {}, [] {});
        }
        EXPECT_EQ(lines, 109u);
    }
}

// The operand runs from a page that can only be read into one that cannot be
// used: the processor asks for write access at the first byte it touches.
TEST(X64FaultRecords, ARewriteAcrossTwoPagesFaultsInTheFirstItCannotWrite) {
    Machine machine;
    ASSERT_TRUE(machine.prepare());
    ASSERT_TRUE(machine.memory().map_region(kReadOnly, 0x1000, MemoryProtection::Read));
    for (const auto& [at, first] : {std::pair{kReadOnly + 0xFFE, kReadOnly + 0xFFE},
                                    std::pair{Machine::kBuffer + Machine::kBufferBytes - 2,
                                              Machine::kBuffer + Machine::kBufferBytes}}) {
        SCOPED_TRACE(at);
        Program program;
        program.id = "add across";
        program.code = bytes_of("830001c3");
        Start start;
        start.gpr[0] = at;
        start.gpr[4] = Machine::kStack + 0x10000;
        start.rflags = 0x2 | kFlags;
        start.mxcsr = 0x1F80;
        Expected end;
        static_cast<State&>(end) = start;
        end.rflags_mask = kFlags;
        end.faults = true;
        end.fault_code = STATUS_ACCESS_VIOLATION;
        end.fault_access = 1;
        end.fault_addr = first;
        program.starts.push_back(start);
        program.results.push_back(end);
        for (const Tier tier : {Tier::Interpreter, Tier::Stencils, Tier::Optimized})
            for (const std::string& wrong : machine.run(program, tier)) ADD_FAILURE() << wrong;
    }
}

// ---- One faulting instruction ------------------------------------------------

constexpr GuestAddr kNone = Machine::kBuffer - 0x1000;
constexpr GuestAddr kEnd = Machine::kBuffer + Machine::kBufferBytes;   // the page behind
constexpr GuestAddr kNonCanonical = 0x0000800000000000ull;

/// `[F0] [66 | REX.W] opcode` for an operand of @p size bytes.
std::vector<u8> encode(bool lock, u32 size, std::initializer_list<u8> opcode) {
    std::vector<u8> code;
    if (lock) code.push_back(0xF0);
    if (size == 2) code.push_back(0x66);
    if (size == 8) code.push_back(0x48);
    code.insert(code.end(), opcode);
    return code;
}

/// @p instruction, entered with @p rax and @p rcx, raises an access violation
/// with this record in every tier and changes neither registers, flags nor
/// the buffer. Once with CF set and once with it clear.
void expect_fault(Machine& machine, const std::string& name, const std::vector<u8>& instruction,
                  u64 rax, u64 rcx, u32 access, u64 address) {
    SCOPED_TRACE(name);
    Program program;
    program.id = name;
    program.code = instruction;
    program.code.push_back(0xC3);
    for (const u64 carry : {u64{1}, u64{0}}) {
        Start start;
        start.gpr[0] = rax;
        start.gpr[1] = rcx;
        start.gpr[4] = Machine::kStack + 0x10000;
        start.rflags = 0x2 | (kFlags & ~u64{1}) | carry;
        start.mxcsr = 0x1F80;
        Expected end;
        static_cast<State&>(end) = start;
        end.rflags_mask = kFlags;
        end.faults = true;
        end.fault_code = STATUS_ACCESS_VIOLATION;
        end.fault_access = access;
        end.fault_addr = address;
        program.starts.push_back(start);
        program.results.push_back(end);
    }
    for (const Tier tier : {Tier::Interpreter, Tier::Stencils, Tier::Optimized})
        for (const std::string& wrong : machine.run(program, tier)) ADD_FAILURE() << wrong;
    EXPECT_TRUE(machine.take_refused().empty());
    EXPECT_EQ(machine.take_counts().interpreted, 0u);
}

struct BitForm {
    const char* name;
    u8 by_register;   ///< 0F xx /r
    u8 digit;         ///< 0F BA /digit ib
    bool rewrites;
};
constexpr BitForm kBitForms[] = {
    {"bt", 0xA3, 4, false}, {"bts", 0xAB, 5, true}, {"btr", 0xB3, 6, true}, {"btc", 0xBB, 7, true}};

std::vector<u8> bit_by_immediate(const BitForm& form, bool lock, u32 size, u8 bit) {
    return encode(lock, size, {0x0F, 0xBA, static_cast<u8>(form.digit << 3), bit});   // [rax], ib
}
std::vector<u8> bit_by_register(const BitForm& form, bool lock, u32 size) {
    return encode(lock, size, {0x0F, form.by_register, 0x08});                         // [rax], rcx
}

/// Calls @p each(form, lock, size, name) for BT, BTS, BTR and BTC of 2, 4 and 8
/// bytes, and for those that take it with LOCK.
template <typename Each>
void each_bit_form(Each&& each) {
    for (const BitForm& form : kBitForms)
        for (const bool lock : {false, true})
            for (const u32 size : {2u, 4u, 8u})
                if (!lock || form.rewrites)
                    each(form, lock, size, std::string(lock ? "lock " : "") + form.name + " m" +
                                               std::to_string(size * 8));
}

// Intel SDM Vol. 2 BT: the processor accesses the word, dword or qword that
// holds the bit, so the fault is at its start and not at the bit's byte.
TEST(X64FaultRecords, ABitInAnInaccessiblePageFaultsAtTheStartOfItsOperand) {
    Machine machine;
    ASSERT_TRUE(machine.prepare());
    ASSERT_TRUE(machine.memory().map_region(kReadOnly, 0x1000, MemoryProtection::Read));
    each_bit_form([&](const BitForm& form, bool lock, u32 size, const std::string& name) {
        const u32 bits = size * 8;
        for (const GuestAddr at : {kNone, kReadOnly}) {
            if (at == kReadOnly && !form.rewrites) continue;
            const std::string where = name + (at == kNone ? " unmapped" : " read-only");
            const u32 access = form.rewrites ? 1 : 0;
            expect_fault(machine, where + ", last bit",
                         bit_by_immediate(form, lock, size, static_cast<u8>(bits - 1)), at, 0,
                         access, at);
            const std::vector<u8> code = bit_by_register(form, lock, size);
            expect_fault(machine, where + ", last bit in rcx", code, at, bits - 1, access, at);
            // The offset is signed and selects a unit behind or before the base.
            expect_fault(machine, where + ", next unit", code, at - size, bits + 9, access, at);
            expect_fault(machine, where + ", unit before", code, at + size, ~u64{0}, access, at);
        }
    });
}

// The bit is in the accessible half of the operand.
TEST(X64FaultRecords, ABitOperandAcrossTwoPagesFaultsInTheSecond) {
    for (const bool read_only : {false, true}) {
        SCOPED_TRACE(read_only ? "read-only" : "unmapped");
        Machine machine;
        ASSERT_TRUE(machine.prepare());
        if (read_only) {
            ASSERT_TRUE(machine.memory().map_region(kEnd, 0x1000, MemoryProtection::Read));
        }
        each_bit_form([&](const BitForm& form, bool lock, u32 size, const std::string& name) {
            if (read_only && !form.rewrites) return;
            const u32 access = form.rewrites ? 1 : 0;
            const GuestAddr at = kEnd - size / 2;
            expect_fault(machine, name + ", 3", bit_by_immediate(form, lock, size, 3), at, 0,
                         access, kEnd);
            expect_fault(machine, name + ", rcx", bit_by_register(form, lock, size), at, 3,
                         access, kEnd);
        });
    }
}

// The mapping ends at 0x11000. A bit string wraps at 4 GB.
TEST(X64FaultRecords, ABitOperandIn32BitsFaultsAsAWholeAndWraps) {
    constexpr GuestAddr kEnd32 = 0x11000;
    for (const w::MemCfg config : {w::MemCfg::NonLinear32, w::MemCfg::Linear32}) {
        SCOPED_TRACE(w::cfg_name(config));
        w::CryptoRig rig;
        if (!rig.init(config)) continue;
        for (const BitForm& form : kBitForms) {
            for (const bool lock : {false, true}) {
                if (lock && !form.rewrites) continue;
                SCOPED_TRACE(std::string(lock ? "lock " : "") + form.name);
                const u32 access = form.rewrites ? 1 : 0;
                CpuState start = rig.base();
                start.gpr.set32(0, static_cast<u32>(kEnd32 - 2));
                start.gpr.set32(1, 3);
                const End32 across{STATUS_ACCESS_VIOLATION, w::kCode, access, kEnd32};
                const auto clear = [&] { ASSERT_TRUE(rig.mem().write_u16(kEnd32 - 2, 0xA5A5)); };
                const auto same = [&] {
                    EXPECT_EQ(rig.mem().read_u16(kEnd32 - 2).value_or(0), 0xA5A5u);
                };
                run32(rig, bit_by_immediate(form, lock, 4, 3), start, across, clear, same);
                run32(rig, bit_by_register(form, lock, 4), start, across, clear, same);

                // 0xFFFFFFFC + 4 * (0x18020 / 32) is kData.
                static_assert(w::kData == 0x3000);
                start.gpr.set32(0, 0xFFFFFFFCu);
                start.gpr.set32(1, 0x18020);
                const std::vector<u8> code = bit_by_register(form, lock, 4);
                const End32 done{0, w::kCode + code.size(), 0, 0};
                const u32 now = form.digit == 5 || form.digit == 7 ? 0xA5A5A5A5u : 0xA5A5A5A4u;
                run32(rig, code, start, done,
                      [&] { ASSERT_TRUE(rig.mem().write_u32(w::kData, 0xA5A5A5A4u)); },
                      [&] { EXPECT_EQ(rig.mem().read_u32(w::kData).value_or(0), now); });
            }
        }
    }
}

// Intel SDM Vol. 2 BT: an immediate bit number counts modulo the operand's
// width, so nothing behind the operand changes.
TEST(X64FaultRecords, AnImmediateBitNumberPastTheOperandStaysInsideWithLock) {
    constexpr u32 kAt = 0x100;
    struct Number { u32 size; u8 bit; };
    Machine machine;
    ASSERT_TRUE(machine.prepare());
    for (const BitForm& form : kBitForms) {
        if (!form.rewrites) continue;
        for (const bool lock : {false, true}) {
            for (const Number& number : {Number{2, 35}, Number{2, 27}, Number{4, 39},
                                         Number{4, 61}, Number{8, 70}, Number{8, 127}}) {
                Program program;
                program.id = std::string(lock ? "lock " : "") + form.name + " m" +
                             std::to_string(number.size * 8) + ", " + std::to_string(number.bit);
                SCOPED_TRACE(program.id);
                program.code = bit_by_immediate(form, lock, number.size, number.bit);
                program.code.push_back(0xC3);
                const u32 bit = number.bit % (number.size * 8);
                for (const u8 fill : {u8{0x00}, u8{0xFF}}) {
                    const u64 old = fill & 1;
                    // Eight bytes before the operand, the operand, and what is behind it.
                    std::vector<u8> bytes(40, fill);
                    Start start;
                    start.gpr[0] = Machine::kBuffer + kAt;
                    start.gpr[4] = Machine::kStack + 0x10000;
                    start.rflags = 0x2 | (kFlags & ~u64{1}) | (old ^ 1);
                    start.mxcsr = 0x1F80;
                    start.patches = {{kAt - 8, bytes}};
                    const u64 now = form.digit == 5 ? 1 : form.digit == 6 ? 0 : old ^ 1;
                    const u8 mask = static_cast<u8>(1u << (bit % 8));
                    u8& changed = bytes[8 + bit / 8];
                    changed = static_cast<u8>(now != 0 ? changed | mask : changed & ~mask);
                    Expected end;
                    static_cast<State&>(end) = start;
                    end.gpr[4] += 8;
                    end.rflags = (start.rflags & ~u64{1}) | old;
                    end.rflags_mask = 0x41;   // CF; ZF is unchanged, the others undefined
                    end.mem = {{kAt - 8, bytes}};
                    program.starts.push_back(start);
                    program.results.push_back(end);
                }
                for (const Tier tier : {Tier::Interpreter, Tier::Stencils, Tier::Optimized})
                    for (const std::string& wrong : machine.run(program, tier))
                        ADD_FAILURE() << wrong;
                EXPECT_TRUE(machine.take_refused().empty());
                EXPECT_EQ(machine.take_counts().interpreted, 0u);
            }
        }
    }
}

/// XCHG, LOCK ADD and LOCK XADD on [rax]; the register is RCX.
template <typename Each>
void each_locked_form(Each&& each) {
    for (const u32 size : {2u, 4u, 8u}) {
        const std::string width = " m" + std::to_string(size * 8);
        each("xchg" + width, encode(false, size, {0x87, 0x08}), size);
        each("lock add" + width, encode(true, size, {0x83, 0x00, 0x01}), size);
        each("lock xadd" + width, encode(true, size, {0x0F, 0xC1, 0x08}), size);
    }
}

TEST(X64FaultRecords, ALockedRewriteAcrossTwoPagesFaultsInTheSecond) {
    for (const bool read_only : {false, true}) {
        SCOPED_TRACE(read_only ? "read-only" : "unmapped");
        Machine machine;
        ASSERT_TRUE(machine.prepare());
        if (read_only) {
            ASSERT_TRUE(machine.memory().map_region(kEnd, 0x1000, MemoryProtection::Read));
        }
        each_locked_form([&](const std::string& name, const std::vector<u8>& code, u32 size) {
            expect_fault(machine, name, code, kEnd - size / 2, 5, 1, kEnd);
        });
    }
}

// #GP has no fault address: Windows reports a read of ~0 whatever the access
// was (tools/oracle_probe/high_address_fault_probe.expected).
TEST(X64FaultRecords, ALockedRewriteAtANonCanonicalAddressReportsNoAddress) {
    Machine machine;
    ASSERT_TRUE(machine.prepare());
    each_locked_form([&](const std::string& name, const std::vector<u8>& code, u32) {
        expect_fault(machine, name, code, kNonCanonical, 5, 0, ~u64{0});
    });
    each_bit_form([&](const BitForm& form, bool lock, u32 size, const std::string& name) {
        expect_fault(machine, name, bit_by_immediate(form, lock, size, 9), kNonCanonical, 0, 0,
                     ~u64{0});
    });
}

}  // namespace
#endif
