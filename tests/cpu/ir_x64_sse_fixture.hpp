// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_x64_sse_fixture.hpp
/// @brief A block of x64 SSE code on the IR backend against the interpreter.
///
/// Everything a guest can observe is compared: all sixteen XMMs and GPRs,
/// RFLAGS, RIP, MXCSR with its sticky exception bits, the data page, and
/// whether and where an instruction faulted. A block the IR declines, or one
/// that falls back to the stencil tier, fails the test.

#pragma once

#if defined(__aarch64__)
#include "ir_x64_memory_fixture.hpp"
#include "jit_dispatch_execute.hpp"
#include "core/math/host_fenv.hpp"

#include <cstring>
#include <functional>
#include <string>

namespace vitreo::cpu::jit::test::ir_x64_sse {

using namespace vitreo::cpu::jit::test::ir_x64_memory;

inline constexpr usize kDataWindow = 0x200;
/// The last bytes of the data page, compared as well: an access that crosses
/// into the next page may only touch them if it completes.
inline constexpr usize kPageTail = 16;
/// No access of these tests may reach it: a separate host page, never mapped.
inline constexpr GuestAddr kNoPage = kData + 0x100000;

/// Encodes the few instruction shapes the tests need. Registers are 0-15.
class Asm {
public:
    std::vector<u8> bytes;

    /// `pfx` 0, 0x66, 0xF2 or 0xF3; `op` the bytes after REX (0F ..).
    Asm& rr(int pfx, const std::vector<int>& op, int reg, int rm,
            int imm = -1, bool w = false) {
        head(pfx, op, reg, rm, w);
        bytes.push_back(static_cast<u8>(0xC0 | ((reg & 7) << 3) | (rm & 7)));
        return tail(imm);
    }
    /// `[base + disp32]`.
    Asm& mem(int pfx, const std::vector<int>& op, int reg, int base, i32 disp,
             int imm = -1, bool w = false) {
        head(pfx, op, reg, base, w);
        bytes.push_back(static_cast<u8>(0x80 | ((reg & 7) << 3) | (base & 7)));
        if ((base & 7) == 4) bytes.push_back(0x24);
        append_disp32(bytes, disp);
        return tail(imm);
    }
    Asm& raw(std::initializer_list<int> code) {
        for (int b : code) bytes.push_back(static_cast<u8>(b));
        return *this;
    }
    /// `jcc rel32` to a place given later: `land(skip(cc))`.
    [[nodiscard]] usize skip(int cc) {
        raw({0x0F, 0x80 | cc, 0, 0, 0, 0});
        return bytes.size();
    }
    /// The branch `at` came from goes to the next instruction added.
    Asm& land(usize at) { return land(at, bytes.size()); }
    Asm& land(usize at, usize target) {
        const u32 disp = static_cast<u32>(target - at);
        for (usize i = 0; i < 4; ++i)
            bytes[at - 4 + i] = static_cast<u8>(disp >> (8 * i));
        return *this;
    }

private:
    void head(int pfx, const std::vector<int>& op, int reg, int rm, bool w) {
        if (pfx != 0) bytes.push_back(static_cast<u8>(pfx));
        const int rex = (w ? 8 : 0) | (reg >= 8 ? 4 : 0) | (rm >= 8 ? 1 : 0);
        if (rex != 0) bytes.push_back(static_cast<u8>(0x40 | rex));
        for (int b : op) bytes.push_back(static_cast<u8>(b));
    }
    Asm& tail(int imm) {
        if (imm >= 0) bytes.push_back(static_cast<u8>(imm));
        return *this;
    }
};

/// Single-precision operands: ordinary, signed zeros, infinities, quiet and
/// signalling NaNs of both signs, denormals, the extremes, the edges of the
/// int32 and int64 ranges, halves (rounding ties) and an inexact integer.
inline constexpr u32 kSingles[] = {
    0x3F800000u, 0xC0490FDBu, 0x00000000u, 0x80000000u, 0x7F800000u,
    0xFF800000u, 0x7FC00001u, 0xFFC00002u, 0x7F800003u, 0xFFA00004u,
    0x00000001u, 0x807FFFFFu, 0x7F7FFFFFu, 0x00800000u, 0x4F000000u,
    0xCF000000u, 0x4EFFFFFFu, 0x3F000000u, 0xC0200000u, 0x4B7FFFFFu,
    0x5F000000u, 0xDF000000u, 0x3E99999Au,
};
inline constexpr u64 kDoubles[] = {
    0x3FF0000000000000ull, 0xC00921FB54442D18ull, 0x0000000000000000ull,
    0x8000000000000000ull, 0x7FF0000000000000ull, 0xFFF0000000000000ull,
    0x7FF8000000000001ull, 0xFFF8000000000002ull, 0x7FF0000000000003ull,
    0xFFF4000000000004ull, 0x0000000000000001ull, 0x800FFFFFFFFFFFFFull,
    0x7FEFFFFFFFFFFFFFull, 0x41E0000000000000ull, 0xC1E0000000000000ull,
    0xC1E0000000200000ull, 0x41DFFFFFFFC00000ull, 0x43E0000000000000ull,
    0xC3E0000000000000ull, 0x3FE0000000000000ull, 0x4004000000000000ull,
    0x36A0000000000000ull, 0x47EFFFFFF0000000ull, 0x3FD3333333333333ull,
};
inline constexpr u32 kInts[] = {
    0u, 1u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x80000000u, 0x80000001u, 0x01000001u,
    0xFEFFFFFFu, 0x00008000u, 0xFFFF7FFFu, 0x12345678u, 0x87654321u,
};
inline constexpr usize kSingleCount = std::size(kSingles);
inline constexpr usize kDoubleCount = std::size(kDoubles);
inline constexpr usize kIntCount = std::size(kInts);

struct Vec { u64 lo{0}, hi{0}; };
inline Vec singles(u32 a, u32 b, u32 c, u32 d) {
    return {a | (u64{b} << 32), c | (u64{d} << 32)};
}

class IrX64SseTest : public IrEmit64Memory {
protected:
    void SetUp() override {
        IrEmit64Memory::SetUp();
        if (IsSkipped() || HasFatalFailure()) return;
        if (!math::sse_alternate_nan_handling())
            GTEST_SKIP() << "the IR's FP forms need FPCR.AH (FEAT_AFP)";
        ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    }

    /// Compile `code` as one block, on the IR or not at all.
    CompiledBlock* prepare(const std::vector<u8>& code) {
        jit = std::make_unique<JitCompiler>(memory);
        m_code_size = code.size();
        return compile(code);
    }

    /// Words the hot path of the last `prepare`d block takes.
    static usize hot_words(const CompiledBlock& block) {
        return block.code_size / sizeof(u32);
    }

    CpuState start_state(u32 mxcsr = 0x1F80) {
        CpuState s = seed();
        for (u8 r = 1; r < 16; ++r)
            if (r != 4) s.gpr.set64(r, 0x1020304050607080ull * r + 0x91);
        s.gpr.set64(0, kData);        // RAX: the data page
        s.gpr.set64(3, kNoPage);      // RBX: nothing there
        for (u8 x = 0; x < 16; ++x) {
            s.sse.xmm[x].u64_[0] = 0x3F80000040000000ull + (u64{x} << 40);
            s.sse.xmm[x].u64_[1] = 0xA5A5A5A500000000ull | x;
        }
        s.sse.mxcsr = mxcsr;
        return s;
    }
    static void set(CpuState& s, int x, Vec v) {
        s.sse.xmm[x].u64_[0] = v.lo;
        s.sse.xmm[x].u64_[1] = v.hi;
    }

    using Window = std::array<u8, kDataWindow + kPageTail>;
    Window m_data{};
    void put(usize offset, Vec v) {
        std::memcpy(m_data.data() + offset, &v, sizeof(v));
    }

    [[nodiscard]] bool in_block(u64 rip) const {
        return rip >= kCode && rip < kCode + m_code_size;
    }

    /// Run `block` from `start` on both engines. False at the first
    /// difference, reported with `what()`.
    bool matches(CompiledBlock& block, const CpuState& start,
                 const std::function<std::string()>& what,
                 JitExecResult* first_result = nullptr) {
        CpuState want = start, got = start;
        Window want_data, got_data;
        load(m_data);
        bool want_fault = false;
        math::apply_sse_rounding(want.sse.mxcsr);
        math::discard_sse_exceptions();
        {
            Interpreter interpreter(want, memory);
            interpret(interpreter, want, want_fault);
        }
        want.sse.mxcsr |= math::harvest_sse_exceptions();
        want.materialize_lazy_flags();
        save(want_data);

        load(m_data);
        math::discard_sse_exceptions();
        bool first = true;
        for (int turn = 0; turn < 64; ++turn) {
            const JitExecResult r = execute_like_dispatcher(*jit, block, got);
            if (first && first_result != nullptr) *first_result = r;
            first = false;
            const bool leaves = got.pending_raise.active || !in_block(got.rip);
            if (r != JitExecResult::Unsupported && leaves) break;
            if (r == JitExecResult::Unsupported || got.rip != kCode) {
                // As the run loop does: the interpreter takes over there. A
                // branch back into the middle enters another block, which these
                // tests do not have.
                math::apply_sse_rounding(got.sse.mxcsr);
                Interpreter interpreter(got, memory);
                bool faulted = false;
                interpret(interpreter, got, faulted);
                got.pending_raise.active = got.pending_raise.active || faulted;
                break;
            }
        }
        got.sse.mxcsr |= math::harvest_sse_exceptions();
        got.materialize_lazy_flags();
        save(got_data);

        std::string diff;
        const auto check = [&](const std::string& name, u64 g, u64 w) {
            if (g == w) return;
            char line[128];
            std::snprintf(line, sizeof line, "  %s: IR %016llx, interpreter %016llx\n",
                          name.c_str(), static_cast<unsigned long long>(g),
                          static_cast<unsigned long long>(w));
            diff += line;
        };
        check("faulted", got.pending_raise.active, want_fault);
        check("rip", got.rip, want.rip);
        for (int x = 0; x < 16; ++x) {
            check("xmm" + std::to_string(x) + ".lo", got.sse.xmm[x].u64_[0],
                  want.sse.xmm[x].u64_[0]);
            check("xmm" + std::to_string(x) + ".hi", got.sse.xmm[x].u64_[1],
                  want.sse.xmm[x].u64_[1]);
        }
        for (u8 r = 0; r < 16; ++r)
            check("gpr" + std::to_string(r), got.gpr.get64(r), want.gpr.get64(r));
        check("rflags", got.flags.rflags & ~m_ignore_flags,
              want.flags.rflags & ~m_ignore_flags);
        check("mxcsr", got.sse.mxcsr & ~m_ignore_mxcsr,
              want.sse.mxcsr & ~m_ignore_mxcsr);
        for (usize i = 0; i < want_data.size(); i += 8) {
            u64 g = 0, w = 0;
            std::memcpy(&g, got_data.data() + i, 8);
            std::memcpy(&w, want_data.data() + i, 8);
            check("data+" + std::to_string(i), g, w);
        }
        if (diff.empty()) return true;
        ADD_FAILURE() << what() << "\n" << diff << "  from mxcsr=" << std::hex
                      << start.sse.mxcsr;
        return false;
    }

    u64 m_ignore_flags{0};
    /// `kSelfCompareDenormal` for CMPxx ORD and UNORD, else 0. Both tiers
    /// compare each operand with itself, so a denormal opposite a NaN sets DE
    /// where silicon does not (tools/oracle_probe/sse_compare_flags_probe.c).
    static constexpr u32 kSelfCompareDenormal = 0x02;
    u32 m_ignore_mxcsr{0};
    usize m_code_size{0};

private:
    void interpret(Interpreter& interpreter, CpuState& cpu, bool& faulted) {
        for (int step = 0; step < 4096 && in_block(cpu.rip); ++step) {
            const ExecResult r = interpreter.step();
            if (r == ExecResult::Continue || r == ExecResult::Branch) continue;
            faulted = true;
            return;
        }
    }
    void load(const Window& w) {
        EXPECT_TRUE(memory.write_bytes(kData, w.data(), kDataWindow));
        EXPECT_TRUE(memory.write_bytes(kData + 0x1000 - kPageTail,
                                       w.data() + kDataWindow, kPageTail));
    }
    void save(Window& w) {
        EXPECT_TRUE(memory.read_bytes(kData, w.data(), kDataWindow));
        EXPECT_TRUE(memory.read_bytes(kData + 0x1000 - kPageTail,
                                      w.data() + kDataWindow, kPageTail));
    }
};

}  // namespace vitreo::cpu::jit::test::ir_x64_sse
#endif
