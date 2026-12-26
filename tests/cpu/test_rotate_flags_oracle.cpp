// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// ROL/ROR/RCL/RCR against tests/oracle_data/rotate_flags_probe{32,64}.expected
// (tools/oracle_probe/rotate_flags_probe.c on Intel hardware under Windows):
// every raw count 0..255, 8/16/32-bit and on x64 64-bit operands, register
// and memory destinations, imm8 and CL counts, eight seeds per width and four
// incoming EFLAGS images. Intel SDM Vol. 2B leaves OF undefined for counts
// other than one, so the recording is the contract. The whole EFLAGS image and
// the destination after each case must match on the interpreter and on each
// JIT tier, both with the production routing and with the memory-by-immediate
// ROL/ROR forms lowered natively (rotate_lowering_override.hpp).

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <tuple>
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
constexpr usize kRegionSize = 0x3000;
constexpr GuestAddr kCode = 0x1000;
constexpr usize kCodeStride = 16;
constexpr GuestAddr kData = 0x3000;
constexpr u8 kRax = 0;
constexpr u8 kRcx = 1;
constexpr u8 kRbx = 3;
constexpr int kCounts = 256;
constexpr int kPatterns = 4;
constexpr usize kMaxReported = 8;

struct Form {
    int op;  // 0 ROL, 1 ROR, 2 RCL, 3 RCR: the ModRM reg field
    u8 bits;
    bool mem;
    bool cl;
    bool operator<(const Form& o) const {
        return std::tie(op, bits, mem, cl) < std::tie(o.op, o.bits, o.mem, o.cl);
    }
};

struct Case {
    int seed;
    std::array<u32, kPatterns> flags;
    std::array<u64, kPatterns> result;
};

struct Recording {
    std::array<u32, kPatterns> pattern{};
    std::map<std::pair<u8, int>, u64> seed;
    // Per form, per raw count, the cases in seed order.
    std::map<Form, std::array<std::vector<Case>, kCounts>> cases;
    usize rows{0};
};

const char* const kOpNames[4] = {"rol", "ror", "rcl", "rcr"};

std::string describe(const Form& f, int count) {
    std::ostringstream out;
    out << kOpNames[f.op] << ' ' << (f.mem ? 'm' : 'r') << int(f.bits) << ' '
        << (f.cl ? "cl" : "imm") << ' ' << count;
    return out.str();
}

bool parse_form(std::istringstream& in, Form& f) {
    std::string op, dst, src;
    if (!(in >> op >> dst >> src) || dst.size() < 2) return false;
    f.op = -1;
    for (int i = 0; i < 4; ++i) {
        if (op == kOpNames[i]) f.op = i;
    }
    f.mem = dst[0] == 'm';
    f.bits = static_cast<u8>(std::stoi(dst.substr(1)));
    f.cl = src == "cl";
    return f.op >= 0 && (dst[0] == 'm' || dst[0] == 'r') &&
           (src == "cl" || src == "imm");
}

template <std::size_t N, typename T>
bool parse_list(const std::string& token, const char* key,
                std::array<T, N>& out) {
    if (token.rfind(key, 0) != 0) return false;
    std::istringstream in(token.substr(std::char_traits<char>::length(key)));
    std::string item;
    usize n = 0;
    while (std::getline(in, item, ',')) {
        if (n == N) return false;
        out[n++] = static_cast<T>(std::stoull(item, nullptr, 16));
    }
    if (n == 1) out.fill(out[0]);
    return n == 1 || n == N;
}

Recording load(const char* name) {
    Recording rec;
    const auto path = std::filesystem::path(__FILE__).parent_path().parent_path()
                          .parent_path() / "tests/oracle_data" / name;
    std::ifstream file(path);
    EXPECT_TRUE(file.good()) << path;
    std::map<Form, int> aliased;
    std::string line;
    while (std::getline(file, line)) {
        std::istringstream in(line);
        std::string kind;
        in >> kind;
        if (kind == "pattern") {
            int i = 0;
            std::string v;
            in >> i >> v;
            rec.pattern.at(i) = static_cast<u32>(std::stoul(v, nullptr, 16));
        } else if (kind == "seed") {
            std::string width, v;
            int i = 0;
            in >> width >> i >> v;
            rec.seed[{static_cast<u8>(std::stoi(width.substr(1))), i}] =
                std::stoull(v, nullptr, 16);
        } else if (kind == "row") {
            Form f{};
            int count = 0;
            Case c{};
            std::string flags, result;
            const bool ok = parse_form(in, f) && bool(in >> count >> c.seed >> flags >> result) &&
                            count >= 0 && count < kCounts &&
                            parse_list(flags, "f=", c.flags) &&
                            parse_list(result, "r=", c.result);
            EXPECT_TRUE(ok) << line;
            if (!ok) continue;
            rec.cases[f][count].push_back(c);
            ++rec.rows;
        } else if (kind == "alias") {
            Form f{};
            std::string counts, range;
            EXPECT_TRUE(parse_form(in, f) && bool(in >> counts >> range)) << line;
            aliased[f] = std::stoi(range);
        }
    }
    // A raw count above the mask that the recording does not list behaved
    // exactly like count & mask on the processor.
    for (auto& [form, by_count] : rec.cases) {
        const int mask = form.bits == 64 ? 63 : 31;
        const auto it = aliased.find(form);
        EXPECT_TRUE(it != aliased.end() && it->second == mask + 1)
            << describe(form, mask + 1) << ": no alias line";
        for (int count = mask + 1; count < kCounts; ++count) {
            if (by_count[count].empty()) by_count[count] = by_count[count & mask];
        }
    }
    return rec;
}

const Recording& recording(bool x64) {
    static const Recording r32 = load("rotate_flags_probe32.expected");
    static const Recording r64 = load("rotate_flags_probe64.expected");
    return x64 ? r64 : r32;
}

/// The probe's instruction with AL/AX/EAX/RAX or [rbx] as the destination.
std::vector<u8> encode(const Form& f, int count) {
    std::vector<u8> code;
    if (f.bits == 16) code.push_back(0x66);
    if (f.bits == 64) code.push_back(0x48);
    const bool byte = f.bits == 8;
    code.push_back(static_cast<u8>(f.cl ? (byte ? 0xD2 : 0xD3) : (byte ? 0xC0 : 0xC1)));
    if (f.mem) {
        code.push_back(static_cast<u8>(0x40 | (f.op << 3) | kRbx));
        code.push_back(0x00);
    } else {
        code.push_back(static_cast<u8>(0xC0 | (f.op << 3) | kRax));
    }
    if (!f.cl) code.push_back(static_cast<u8>(count));
    return code;
}

BasicBlock decode_block(GuestMemory& memory, GuestAddr start, usize length,
                        bool x64) {
    BasicBlock block;
    block.start_addr = start;
    block.is_64bit = x64;
    std::vector<u8> bytes(length);
    if (!memory.read_bytes(start, bytes.data(), bytes.size())) return block;
    MemoryByteReader reader(bytes.data(), bytes.size());
    DecodedInstruction inst;
    if (decode_instruction(reader, x64 ? DecodeMode::Mode64 : DecodeMode::Mode32,
                           inst) == DecodeError::Success) {
        block.instructions.push_back(inst);
    }
    block.byte_length = static_cast<u32>(reader.position());
    block.instruction_count = static_cast<u32>(block.instructions.size());
    return block;
}

class NativeMemoryRotates {
public:
    explicit NativeMemoryRotates(bool native) : m_native(native) {
        if (m_native) set_native_memory_rotate_imm_for_test(true);
    }
    ~NativeMemoryRotates() {
        if (m_native) set_native_memory_rotate_imm_for_test(false);
    }
    NativeMemoryRotates(const NativeMemoryRotates&) = delete;
    NativeMemoryRotates& operator=(const NativeMemoryRotates&) = delete;

private:
    bool m_native;
};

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

enum class Engine { Interpreter, Jit };

class Replay {
public:
    Replay(bool x64, Engine engine, const char* label)
        : m_x64(x64), m_engine(engine), m_label(label), m_rec(recording(x64)) {
        EXPECT_TRUE(m_memory.map_region(kRegion, kRegionSize,
                                        MemoryProtection::ReadWriteExecute));
    }

    /// Replays every recorded case of the forms @p select admits.
    template <typename Select>
    void run(Select select) {
        for (const auto& [form, by_count] : m_rec.cases) {
            if (select(form)) run_form(form, by_count);
        }
    }

    void finish() {
        EXPECT_GT(m_rec.rows, 0u);
        EXPECT_GT(m_checked, 0u);
        EXPECT_EQ(m_failures, 0u) << m_label << ": " << m_failures << " of "
                                  << m_checked << " cases differ from the "
                                  << "recording (first " << kMaxReported
                                  << " reported)";
        std::printf("[rotate-oracle] %s %s: %zu cases, %zu blocks compiled, "
                    "%zu declined, %zu Tier 1\n",
                    m_x64 ? "x64" : "x86", m_label, static_cast<usize>(m_checked),
                    static_cast<usize>(m_compiled), static_cast<usize>(m_declined),
                    static_cast<usize>(m_tier1));
    }

    usize compiled() const { return m_compiled; }
    usize tier1() const { return m_tier1; }

private:
    void run_form(const Form& form,
                  const std::array<std::vector<Case>, kCounts>& by_count) {
        std::vector<std::vector<u8>> code(kCounts);
        for (int count = 0; count < kCounts; ++count) {
            code[count] = encode(form, count);
            ASSERT_TRUE(m_memory.write_bytes(kCode + count * kCodeStride,
                                             code[count].data(), code[count].size()));
        }
        // One compiler per form, one address per count: recompiling a single
        // address over and over is self-modifying-code churn.
        std::unique_ptr<JitCompiler> jit;
        if (m_engine == Engine::Jit) jit = std::make_unique<JitCompiler>(m_memory);
        for (int count = 0; count < kCounts; ++count) {
            const GuestAddr start = kCode + count * kCodeStride;
            BasicBlock block;
            CompiledBlock* compiled = nullptr;
            if (jit) {
                block = decode_block(m_memory, start, code[count].size(), m_x64);
                ASSERT_EQ(block.instruction_count, 1u) << describe(form, count);
                compiled = jit->compile(block);
                if (compiled == nullptr) {
                    ++m_declined;
                    continue;
                }
                ++m_compiled;
                if (jit->ir_emit_active()) ++m_tier1;
            }
            const GuestAddr end = start + code[count].size();
            for (const Case& c : by_count[count]) {
                for (int p = 0; p < kPatterns; ++p) {
                    check(form, count, c, p, start, end, jit.get(), compiled);
                }
            }
        }
    }

    void check(const Form& form, int count, const Case& c, int p, GuestAddr start,
               GuestAddr end, JitCompiler* jit, CompiledBlock* compiled) {
        const u64 seed = m_rec.seed.at({form.bits, c.seed});
        ASSERT_TRUE(m_memory.write_bytes(kData, reinterpret_cast<const u8*>(&seed), 8));
        CpuState cpu;
        if (m_x64) {
            cpu.init_long_mode();
            cpu.gpr.set64(kRax, seed);
            cpu.gpr.set64(kRcx, static_cast<u64>(count));
            cpu.gpr.set64(kRbx, kData);
        } else {
            cpu.init_protected_mode();
            cpu.gpr.set32(kRax, static_cast<u32>(seed));
            cpu.gpr.set32(kRcx, static_cast<u32>(count));
            cpu.gpr.set32(kRbx, static_cast<u32>(kData));
        }
        cpu.flags.rflags = m_rec.pattern[p];
        cpu.rip = start;

        std::string error;
        if (jit == nullptr) {
            Interpreter interp(cpu, m_memory);
            const ExecResult r = interp.step();
            if (r != ExecResult::Continue) {
                error = "interpreter ExecResult " + std::to_string(static_cast<int>(r));
            }
        } else {
            const JitExecResult r = test::execute_like_dispatcher(*jit, *compiled, cpu);
            if (r != JitExecResult::Continue || cpu.pending_raise.active) {
                error = "JitExecResult " + std::to_string(static_cast<int>(r));
            }
        }
        cpu.materialize_lazy_flags();
        u64 result = 0;
        if (form.mem) {
            if (!m_memory.read_bytes(kData, reinterpret_cast<u8*>(&result), 8)) {
                error = "cannot read the operand";
            }
        } else {
            result = m_x64 ? cpu.gpr.get64(kRax) : cpu.gpr.get32(kRax);
        }
        ++m_checked;
        if (error.empty() && cpu.rip != end) error = "RIP did not reach the end";
        if (error.empty() && cpu.flags.eflags() == c.flags[p] && result == c.result[p]) {
            return;
        }
        if (++m_failures > kMaxReported) return;
        ADD_FAILURE() << (m_x64 ? "x64 " : "x86 ") << m_label << ' '
                      << describe(form, count) << " seed " << c.seed << " (0x"
                      << std::hex << seed << ") eflags in 0x" << m_rec.pattern[p]
                      << ": eflags 0x" << cpu.flags.eflags() << " want 0x"
                      << c.flags[p] << ", result 0x" << result << " want 0x"
                      << c.result[p] << std::dec
                      << (error.empty() ? "" : " (" + error + ")");
    }

    bool m_x64;
    Engine m_engine;
    const char* m_label;
    const Recording& m_rec;
    GuestMemory m_memory;
    usize m_checked{0};
    usize m_failures{0};
    usize m_compiled{0};
    usize m_declined{0};
    usize m_tier1{0};
};

bool any_form(const Form&) { return true; }

bool memory_rotate_by_immediate(const Form& f) {
    return f.mem && !f.cl && f.op <= 1;
}

void replay_jit(bool x64, int ir_threshold, const char* production,
                const char* native) {
    IrTierThreshold tier(ir_threshold);
    {
        Replay replay(x64, Engine::Jit, production);
        replay.run(any_form);
        replay.finish();
        EXPECT_GT(replay.compiled(), 0u);
        if (ir_threshold == kIrFirst) {
            EXPECT_GT(replay.tier1(), 0u)
                << "no block reached Tier 1: the IR gate is closed "
                   "(VITREO_JIT_IR) or Tier 1 declined every form";
        }
    }
    NativeMemoryRotates forced(true);
    Replay replay(x64, Engine::Jit, native);
    replay.run(memory_rotate_by_immediate);
    replay.finish();
    EXPECT_GT(replay.compiled(), 0u);
}

}  // namespace

TEST(RotateFlagsOracle, RecordingsCoverEveryForm) {
    for (const bool x64 : {false, true}) {
        const Recording& rec = recording(x64);
        EXPECT_EQ(rec.cases.size(), x64 ? 64u : 48u);
        for (const auto& [form, by_count] : rec.cases) {
            for (int count = 0; count < kCounts; ++count) {
                EXPECT_EQ(by_count[count].size(), 8u) << describe(form, count);
            }
        }
    }
}

TEST(RotateFlagsOracle, X86InterpreterMatchesHardware) {
    Replay replay(false, Engine::Interpreter, "interpreter");
    replay.run(any_form);
    replay.finish();
}

TEST(RotateFlagsOracle, X64InterpreterMatchesHardware) {
    Replay replay(true, Engine::Interpreter, "interpreter");
    replay.run(any_form);
    replay.finish();
}

TEST(RotateFlagsOracle, X86StencilsMatchHardware) {
    replay_jit(false, kStencilsOnly, "stencils", "stencils, native m/imm");
}

TEST(RotateFlagsOracle, X64StencilsMatchHardware) {
    replay_jit(true, kStencilsOnly, "stencils", "stencils, native m/imm");
}

// Tier 1 declines what it cannot lower and the stencils compile it instead.
TEST(RotateFlagsOracle, X64Tier1MatchesHardware) {
    replay_jit(true, kIrFirst, "tier1", "tier1, native m/imm");
}
