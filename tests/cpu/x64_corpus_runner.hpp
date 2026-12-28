// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file x64_corpus_runner.hpp
/// @brief Runs x86-64 programs whose exact results were recorded on an Intel
///        processor, and names every difference.
///
/// The file has one JSON object per line: a program of a few blocks (loops,
/// joins, calls of leaf functions, faults in the middle of them), its starting
/// states and, for each, the state it ends in. A program is entered with a
/// CALL and ends with a RET or with a fault. Only RSI, RDI and RSP hold
/// addresses. The buffer lies between two inaccessible areas; the stack is
/// elsewhere and is not compared.

#pragma once

#if defined(__aarch64__)
#include "core/cpu/interpreter/interpreter.hpp"
#include "core/cpu/jit/block_cache.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/linear_fault.hpp"
#include "core/cpu/seh/seh32.hpp"
#include "core/math/host_fenv.hpp"
#include "core/memory/guest_memory.hpp"
#include "runtime/execution/block_decoder.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vitreo::cpu::jit::test::x64_corpus {

// ---- The file ---------------------------------------------------------------

/// A JSON value; numbers and literals keep their text.
struct Json {
    enum class Kind : u8 { Text, Word, List, Object } kind{Kind::Word};
    std::string text;
    std::vector<Json> list;
    std::vector<std::pair<std::string, Json>> members;

    [[nodiscard]] const Json* find(std::string_view name) const {
        for (const auto& [key, value] : members)
            if (key == name) return &value;
        return nullptr;
    }
    [[nodiscard]] const Json& at(std::string_view name) const {
        static const Json nothing;
        const Json* const value = find(name);
        return value != nullptr ? *value : nothing;
    }
    [[nodiscard]] u64 hex() const { return std::strtoull(text.c_str(), nullptr, 16); }
    [[nodiscard]] u64 decimal() const { return std::strtoull(text.c_str(), nullptr, 10); }
    [[nodiscard]] bool is(std::string_view word) const { return text == word; }
};

/// The subset the file uses: no escapes but \" \\ \/, no nesting limit needed.
class JsonReader {
public:
    static bool parse(std::string_view text, Json& out) {
        JsonReader reader{text};
        return reader.value(out) && (reader.space(), reader.m_at == text.size());
    }

private:
    explicit JsonReader(std::string_view text) : m_text(text) {}
    void space() {
        while (m_at < m_text.size() && std::strchr(" \t\r\n", m_text[m_at]) != nullptr) ++m_at;
    }
    bool take(char c) {
        space();
        if (m_at >= m_text.size() || m_text[m_at] != c) return false;
        ++m_at;
        return true;
    }
    bool string(std::string& out) {
        if (!take('"')) return false;
        while (m_at < m_text.size() && m_text[m_at] != '"') {
            if (m_text[m_at] == '\\' && ++m_at >= m_text.size()) return false;
            out.push_back(m_text[m_at++]);
        }
        return m_at++ < m_text.size();
    }
    bool value(Json& out) {
        space();
        if (m_at >= m_text.size()) return false;
        if (m_text[m_at] == '"') {
            out.kind = Json::Kind::Text;
            return string(out.text);
        }
        if (take('[')) {
            out.kind = Json::Kind::List;
            if (take(']')) return true;
            do {
                if (!value(out.list.emplace_back())) return false;
            } while (take(','));
            return take(']');
        }
        if (take('{')) {
            out.kind = Json::Kind::Object;
            if (take('}')) return true;
            do {
                auto& [key, member] = out.members.emplace_back();
                if (!string(key) || !take(':') || !value(member)) return false;
            } while (take(','));
            return take('}');
        }
        while (m_at < m_text.size() && std::strchr(",]} \t\r\n", m_text[m_at]) == nullptr)
            out.text.push_back(m_text[m_at++]);
        return !out.text.empty();
    }
    std::string_view m_text;
    usize m_at{0};
};

inline std::vector<u8> bytes_of(std::string_view hex) {
    const auto digit = [](char c) -> u8 {
        return static_cast<u8>(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
    };
    std::vector<u8> out(hex.size() / 2);
    for (usize i = 0; i < out.size(); ++i)
        out[i] = static_cast<u8>(digit(hex[2 * i]) << 4 | digit(hex[2 * i + 1]));
    return out;
}

using Patch = std::pair<u32, std::vector<u8>>;

struct State {
    u64 gpr[16]{};
    u64 rflags{0};
    u32 mxcsr{0};
    u8 xmm[16][16]{};
    u8 ymmh[16][16]{};
};

struct Start : State {
    u64 buf_seed{0};
    std::vector<Patch> patches;
};

struct Expected : State {
    u64 rflags_mask{0};
    std::vector<Patch> mem;
    bool faults{false};
    u32 fault_offset{0};
    u32 fault_code{0};
    u32 fault_access{0};
    u64 fault_addr{0};
};

struct Program {
    std::string id;
    std::vector<u8> code;
    u32 entry{0};
    std::vector<std::pair<u32, std::string>> text;   ///< instruction offsets
    std::vector<Start> starts;
    std::vector<Expected> results;
};

inline void read_state(const Json& json, State& out) {
    for (usize i = 0; i < 16 && i < json.at("gpr").list.size(); ++i)
        out.gpr[i] = json.at("gpr").list[i].hex();
    out.rflags = json.at("rflags").hex();
    out.mxcsr = static_cast<u32>(json.at("mxcsr").hex());
    const auto vectors = [](const Json& list, u8 (&to)[16][16]) {
        for (usize i = 0; i < 16 && i < list.list.size(); ++i) {
            const std::vector<u8> bytes = bytes_of(list.list[i].text);
            if (bytes.size() == 16) std::memcpy(to[i], bytes.data(), 16);
        }
    };
    vectors(json.at("xmm"), out.xmm);
    vectors(json.at("ymmh"), out.ymmh);
}

inline std::vector<Patch> read_patches(const Json& json) {
    std::vector<Patch> out;
    for (const Json& p : json.list)
        if (p.list.size() == 2)
            out.emplace_back(static_cast<u32>(p.list[0].decimal()), bytes_of(p.list[1].text));
    return out;
}

inline bool read_program(std::string_view line, Program& out) {
    Json json;
    if (!JsonReader::parse(line, json)) return false;
    out.id = json.at("id").text;
    out.code = bytes_of(json.at("code").text);
    out.entry = static_cast<u32>(json.at("entry").decimal());
    for (const Json& line_of_text : json.at("asm").list)
        if (line_of_text.list.size() == 2)
            out.text.emplace_back(static_cast<u32>(line_of_text.list[0].decimal()),
                                  line_of_text.list[1].text);
    for (const Json& s : json.at("starts").list) {
        Start& start = out.starts.emplace_back();
        read_state(s, start);
        start.buf_seed = s.at("buf_seed").hex();
        start.patches = read_patches(s.at("buf_patches"));
    }
    for (const Json& r : json.at("results").list) {
        Expected& result = out.results.emplace_back();
        read_state(r, result);
        result.rflags_mask = r.at("rflags_mask").hex();
        result.mem = read_patches(r.at("mem"));
        const Json& fault = r.at("fault");
        result.faults = fault.kind == Json::Kind::Object;
        result.fault_offset = static_cast<u32>(fault.at("offset").decimal());
        result.fault_code = static_cast<u32>(fault.at("code").hex());
        result.fault_access = static_cast<u32>(fault.at("access").decimal());
        result.fault_addr = fault.at("addr").hex();
    }
    return !out.code.empty() && !out.starts.empty() && out.starts.size() == out.results.size();
}

/// Calls @p each with every program of the file; false when a line is not one.
template <typename Each>
bool for_each_program(const char* path, Each&& each) {
    std::FILE* const file = std::fopen(path, "rb");
    if (file == nullptr) return false;
    std::string line;
    std::vector<char> part(1u << 16);
    bool good = true;
    const auto take = [&] {
        Program program;
        if (line.empty()) return;
        if (read_program(line, program)) each(program);
        else good = false;
        line.clear();
    };
    while (good) {
        const usize n = std::fread(part.data(), 1, part.size(), file);
        if (n == 0) break;
        for (const char* at = part.data(), *const end = at + n; at < end && good;) {
            const void* const stop = std::memchr(at, '\n', static_cast<usize>(end - at));
            const char* const to = stop != nullptr ? static_cast<const char*>(stop) : end;
            line.append(at, to);
            at = to + 1;
            if (stop != nullptr) take();
        }
    }
    if (good) take();
    std::fclose(file);
    return good;
}

// ---- The machine ------------------------------------------------------------

enum class Tier : u8 {
    Interpreter,
    Stencils,    ///< tier 0
    Optimized,   ///< the IR tier from the first compile on
    Promoted,    ///< tier 0, and the IR tier after a few entries
};

inline const char* tier_name(Tier tier) {
    switch (tier) {
        case Tier::Interpreter: return "interpreter";
        case Tier::Stencils: return "tier 0";
        case Tier::Optimized: return "tier 1";
        case Tier::Promoted: return "tier 0 to 1";
    }
    return "?";
}

/// One address space for all programs; each one has its own code pages.
class Machine {
public:
    static constexpr GuestAddr kBuffer = 0x10000000000ull;
    static constexpr usize kBufferBytes = 0x10000;
    static constexpr GuestAddr kStack = 0x100002D0000ull;   // the recorded RSP is inside
    static constexpr usize kStackBytes = 0x20000;
    static constexpr GuestAddr kCode = 0x10000400000ull;
    static constexpr usize kCodeBytes = 0x1000000;
    static constexpr usize kProgramBytes = 0x1000;
    static constexpr GuestAddr kReturn = kCode + kCodeBytes - kProgramBytes;
    static constexpr usize kReservation = usize{1} << 41;
    /// No recorded run has more than 10,000 instructions.
    static constexpr u32 kMaxSteps = 100000;

    Machine() = default;
    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;
    ~Machine() {
        m_jit.reset();
        JitCompiler::set_ir_tier_threshold_for_test(-1);
        if (m_memory.is_linear()) unregister_linear_reservation(m_memory.linear_base());
    }

    bool prepare() {
        return install_linear_fault_handler() && m_memory.enable_linear_reservation(kReservation) &&
               m_memory.enable_linear_hardware_protection() &&
               register_linear_reservation(m_memory.linear_base(), kReservation) &&
               m_memory.map_region(kCode, kCodeBytes, MemoryProtection::ReadWriteExecute) &&
               m_memory.map_region(kStack, kStackBytes, MemoryProtection::ReadWrite) &&
               m_memory.map_region(kBuffer, kBufferBytes, MemoryProtection::ReadWrite);
    }

    GuestMemory& memory() { return m_memory; }

    /// What the translated tiers did: a run that fell back to the interpreter
    /// proves nothing about them.
    struct Counts {
        u64 compiled{0};      ///< blocks translated
        u64 optimized{0};     ///< of these by the IR tier
        u64 entered{0};       ///< entries into native code
        u64 interpreted{0};   ///< single instructions left to the interpreter
    };
    Counts take_counts() { return std::exchange(m_counts, {}); }

    /// Blocks that got no native code since the last call, one line each.
    std::vector<std::string> take_refused() { return std::exchange(m_refused, {}); }

    /// Every difference of @p program in @p tier, one line each.
    std::vector<std::string> run(const Program& program, Tier tier) {
        std::vector<std::string> wrong;
        m_program = &program;
        m_tier = tier;
        m_code = kCode + (m_next++ % (kCodeBytes / kProgramBytes - 1)) * kProgramBytes;
        std::vector<u8> page(kProgramBytes, 0xCC);
        if (program.code.size() > page.size()) return {program.id + ": the program is too large"};
        std::memcpy(page.data(), program.code.data(), program.code.size());
        if (!m_memory.write_bytes(m_code, page.data(), page.size()))
            return {program.id + ": the code cannot be written"};
        if (tier != Tier::Interpreter) {
            JitCompiler::set_ir_tier_threshold_for_test(
                tier == Tier::Stencils ? 1 << 23 : tier == Tier::Optimized ? 0 : 3);
            m_cache = std::make_unique<BlockCache>();
            m_jit = std::make_unique<JitCompiler>(m_memory);
            m_jit->set_block_cache(m_cache.get());
        }
        for (usize i = 0; i < program.starts.size(); ++i) {
            const std::string difference = run_start(program.starts[i], program.results[i]);
            if (!difference.empty())
                wrong.push_back(program.id + "/" + std::to_string(i) + " " + tier_name(tier) + ":" +
                                difference);
        }
        m_jit.reset();
        m_cache.reset();
        return wrong;
    }

private:
    struct Fault {
        bool raised{false};
        u32 code{0};
        u64 access{0};
        u64 addr{0};
    };

    std::string run_start(const Start& start, const Expected& expected) {
        std::vector<u8> buffer(kBufferBytes);
        u64 s = start.buf_seed;
        for (usize i = 0; i < kBufferBytes; i += 8) {
            u64 z = s += 0x9E3779B97F4A7C15ull;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            z ^= z >> 31;
            std::memcpy(&buffer[i], &z, 8);
        }
        patch(buffer, start.patches);
        const u64 to = kReturn;
        if (!m_memory.write_bytes(kBuffer, buffer.data(), buffer.size()) ||
            !m_memory.write_bytes(start.gpr[4], reinterpret_cast<const u8*>(&to), 8))
            return " the start cannot be written";
        CpuState cpu;
        cpu.init_long_mode();
        cpu.rip = m_code + m_program->entry;
        cpu.flags.rflags = start.rflags;
        for (u8 g = 0; g < 16; ++g) cpu.gpr.set64(g, start.gpr[g]);
        cpu.sse.mxcsr = start.mxcsr;
        std::memcpy(cpu.sse.xmm, start.xmm, sizeof start.xmm);
        std::memcpy(cpu.avx.ymm_high, start.ymmh, sizeof start.ymmh);

        // The host collects the exception bits of MXCSR until something reads
        // them: none may be left from before, and the end is such a read.
        math::discard_sse_exceptions();
        Fault fault;
        const bool ends = m_tier == Tier::Interpreter ? interpret(cpu, fault) : translate(cpu, fault);
        cpu.sse.mxcsr |= math::harvest_sse_exceptions();
        cpu.materialize_lazy_flags();
        patch(buffer, expected.mem);
        return ends ? compare(cpu, fault, expected, buffer) : " does not end, at " + place(cpu.rip);
    }

    static void patch(std::vector<u8>& buffer, const std::vector<Patch>& patches) {
        for (const auto& [offset, bytes] : patches)
            if (offset + bytes.size() <= buffer.size())
                std::memcpy(&buffer[offset], bytes.data(), bytes.size());
    }

    /// One instruction; false when it raised, which @p fault then describes.
    static bool step(Interpreter& interpreter, Fault& fault) {
        const ExecResult r = interpreter.step();
        if (r == ExecResult::Continue || r == ExecResult::Branch) return true;
        const ExecContext& context = interpreter.context();
        fault = {true, cpu_exception_to_status(context.exception), context.exception_error,
                 context.exception_addr};
        return false;
    }

    bool interpret(CpuState& cpu, Fault& fault) {
        Interpreter interpreter(cpu, m_memory);
        for (u32 i = 0; i < kMaxSteps; ++i) {
            if (cpu.rip == kReturn) return true;
            if (!step(interpreter, fault)) return true;
        }
        return false;
    }

    /// The part of the guest run loop that matters here.
    bool translate(CpuState& cpu, Fault& fault) {
        for (u32 i = 0; i < kMaxSteps; ++i) {
            if (cpu.rip == kReturn) return true;
            (void)m_jit->synchronize_arena_generation();
            (void)m_jit->synchronize_executable_writes();
            m_jit->service_cold_residency();
            BasicBlock* block = m_cache->lookup_fast(cpu.rip);
            if (block == nullptr || block->compiled_code == nullptr) {
                if (block == nullptr)
                    block = m_cache->insert(cli::decode_basic_block(m_memory, cpu.rip, true));
                if (block->instructions.empty()) {
                    block->instructions =
                        cli::decode_basic_block(m_memory, cpu.rip, true).instructions;
                    block->instructions_released = false;
                }
                CompiledBlock* const made = m_jit->compile(*block);
                if (made == nullptr) {
                    note_refused(cpu.rip);
                    if (!interpret_one(cpu, fault)) return true;
                    continue;
                }
                ++m_counts.compiled;
                if (m_jit->ir_emit_active()) ++m_counts.optimized;
                m_jit->publish_compiled_block(*block, *made);
            }
            CompiledBlock compiled = compiled_from_cache(*block);
            const JitExecResult result = m_jit->execute(compiled, cpu);
            ++m_counts.entered;
            if (cpu.pending_raise.active) {
                fault = {true, cpu.pending_raise.code, cpu.pending_raise.args[0],
                         cpu.pending_raise.args[1]};
                return true;
            }
            if (result == JitExecResult::Unsupported && !interpret_one(cpu, fault)) return true;
        }
        return false;
    }

    void note_refused(u64 rip) {
        std::string line = m_program->id + " " + tier_name(m_tier) + " " + place(rip);
        for (const std::string& known : m_refused)
            if (known == line) return;
        m_refused.push_back(std::move(line));
    }

    bool interpret_one(CpuState& cpu, Fault& fault) {
        ++m_counts.interpreted;
        cpu.materialize_lazy_flags();
        Interpreter interpreter(cpu, m_memory);
        return step(interpreter, fault);
    }

    [[nodiscard]] std::string place(u64 rip) const {
        char text[64];
        if (rip == kReturn) return "the end";
        std::snprintf(text, sizeof text, "+%llu", static_cast<unsigned long long>(rip - m_code));
        for (const auto& [offset, instruction] : m_program->text)
            if (m_code + offset == rip) return std::string(text) + " " + instruction;
        return text;
    }

    std::string compare(const CpuState& cpu, const Fault& fault, const Expected& expected,
                        const std::vector<u8>& buffer) {
        std::string out;
        const auto differ = [&out](const char* what, u64 is, u64 should) {
            char text[128];
            std::snprintf(text, sizeof text, " %s %llx not %llx;", what,
                          static_cast<unsigned long long>(is), static_cast<unsigned long long>(should));
            out += text;
        };
        static constexpr const char* kNames[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp",
                                                   "rsi", "rdi", "r8",  "r9",  "r10", "r11",
                                                   "r12", "r13", "r14", "r15"};
        const u64 rip = expected.faults ? m_code + expected.fault_offset : kReturn;
        if (cpu.rip != rip) out += " ends at " + place(cpu.rip) + " not " + place(rip) + ";";
        if (fault.raised != expected.faults) {
            differ(fault.raised ? "raises" : "does not raise", fault.code, expected.fault_code);
        } else if (fault.raised) {
            if (fault.code != expected.fault_code) differ("code", fault.code, expected.fault_code);
            if (expected.fault_code == STATUS_ACCESS_VIOLATION) {
                if (fault.access != expected.fault_access)
                    differ("access", fault.access, expected.fault_access);
                if (fault.addr != expected.fault_addr) differ("address", fault.addr, expected.fault_addr);
            }
        }
        for (u8 g = 0; g < 16; ++g)
            if (cpu.gpr.get64(g) != expected.gpr[g])
                differ(kNames[g], cpu.gpr.get64(g), expected.gpr[g]);
        const u64 flags = cpu.flags.rflags & expected.rflags_mask;
        if (flags != (expected.rflags & expected.rflags_mask))
            differ("flags", flags, expected.rflags & expected.rflags_mask);
        if (cpu.sse.mxcsr != expected.mxcsr) differ("mxcsr", cpu.sse.mxcsr, expected.mxcsr);
        const auto vectors = [&](const char* what, const XmmReg* is, const u8 (&should)[16][16]) {
            for (u32 x = 0; x < 16; ++x) {
                u64 a[2], b[2];
                std::memcpy(a, &is[x], 16);
                std::memcpy(b, should[x], 16);
                for (u32 h = 0; h < 2; ++h) {
                    if (a[h] == b[h]) continue;
                    const std::string name = what + std::to_string(x) + (h != 0 ? ".high" : ".low");
                    differ(name.c_str(), a[h], b[h]);
                }
            }
        };
        vectors("xmm", cpu.sse.xmm, expected.xmm);
        vectors("ymmh", cpu.avx.ymm_high, expected.ymmh);
        std::vector<u8> now(kBufferBytes);
        if (!m_memory.read_bytes(kBuffer, now.data(), now.size())) return out + " no buffer";
        for (usize i = 0; i < now.size(); ++i) {
            if (now[i] == buffer[i]) continue;
            char text[32];
            std::snprintf(text, sizeof text, "byte %zx", i);
            differ(text, now[i], buffer[i]);
            break;
        }
        return out;
    }

    GuestMemory m_memory;
    std::unique_ptr<BlockCache> m_cache;
    std::unique_ptr<JitCompiler> m_jit;
    const Program* m_program{nullptr};
    std::vector<std::string> m_refused;
    Counts m_counts;
    Tier m_tier{Tier::Interpreter};
    GuestAddr m_code{0};
    u32 m_next{0};
};

}  // namespace vitreo::cpu::jit::test::x64_corpus
#endif
