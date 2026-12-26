// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Accesses at the edge between two host pages of every kind, compared with the
// interpreter. Shared by test_jit_field_access.cpp and
// test_jit_vector_store_order.cpp.

#pragma once

#include "jit_tier_run_fixture.hpp"

#include "core/memory/guard_page_traps.hpp"

namespace vitreo::cpu::jit::test {

inline constexpr u8 kRax = 0, kRcx = 1, kRdx = 2, kRbx = 3, kRsi = 6, kRdi = 7;

/// @p op, then ModRM for [base + disp] with @p reg; no SIB base.
inline Bytes mem(std::initializer_list<u8> op, u8 reg, u8 base, i32 disp) {
    Bytes b(op);
    const bool small = disp >= -128 && disp <= 127;
    b.push_back(static_cast<u8>((small ? 0x40 : 0x80) | ((reg & 7) << 3) | (base & 7)));
    for (int i = 0; i < (small ? 1 : 4); ++i) b.push_back(static_cast<u8>(disp >> (8 * i)));
    return b;
}
inline Bytes load64(u8 reg, u8 base, i32 d) { return mem({0x48, 0x8B}, reg, base, d); }
inline Bytes store64(u8 base, i32 d, u8 reg) { return mem({0x48, 0x89}, reg, base, d); }
inline Bytes operator+(Bytes a, const Bytes& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

class JitFieldAccessTest : public JitTierRunTest {
protected:
    // Regions of two host pages; every edge of interest is at the middle.
    static constexpr GuestAddr kField = kData64 + 0x300000;
    static constexpr usize kFieldSize = 0x8000;
    static constexpr GuestAddr kStep = 0x10000;
    enum Layout : u32 {
        Plain, NextRead, NextNone, NextMixedLate, NextMixedAtOnce, FirstMixed, Watched, Code,
        kLayouts
    };
    static GuestAddr edge(u32 layout) { return kField + kStep * layout + 0x4000; }

    void SetUp() override {
        JitTierRunTest::SetUp();
        for (u32 n = 0; n < kLayouts; ++n) {
            ASSERT_TRUE(m_memory->map_region(kField + kStep * n, kFieldSize, MemoryProtection::ReadWrite));
        }
        const auto protect = [&](GuestAddr at, usize size, MemoryProtection p) {
            ASSERT_TRUE(m_memory->protect_region(at, size, p));
        };
        protect(edge(NextRead), 0x4000, MemoryProtection::Read);
        protect(edge(NextNone), 0x4000, MemoryProtection::None);
        protect(edge(NextMixedLate) + 0x1000, 0x1000, MemoryProtection::Read);
        protect(edge(NextMixedAtOnce), 0x1000, MemoryProtection::Read);
        protect(edge(NextMixedAtOnce) + 0x1000, 0x1000, MemoryProtection::None);
        protect(edge(FirstMixed) - 0x4000, 0x1000, MemoryProtection::None);
        m_memory->retain_jit_code_page(edge(Code));
    }
    void TearDown() override {
        m_memory->release_jit_code_page(edge(Code));
        watch(false);
        JitTierRunTest::TearDown();
    }
    /// A MEM_WRITE_WATCH allocation over the Watched region, or none. Code
    /// compiled while there is one takes another form.
    void watch(bool on) {
        if (on == m_watching) return;
        m_watching = on;
        const GuestAddr at = kField + kStep * Watched;
        if (on) {
            write_watch::register_region(at, kFieldSize, m_dirty.data(), m_armed.data(), false);
            m_memory->linear_watch_range_retain(at, kFieldSize);
        } else {
            m_memory->linear_watch_range_release(at, kFieldSize);
            write_watch::unregister_region(at);
        }
        ASSERT_EQ(m_memory->linear_watch_live(), on);
    }

    CpuState seeded_at(u64 base) {
        CpuState cpu = seeded();
        cpu.gpr.rbx = base;
        return cpu;
    }

    std::vector<int> peek(GuestAddr at, usize size) {
        std::vector<int> bytes(size, -1);
        for (usize i = 0; i < size; ++i) {
            u8 b = 0;
            if (m_memory->read_bytes(at + i, &b, 1)) bytes[i] = b;
        }
        return bytes;
    }
    void fill(GuestAddr at, usize size) {
        for (usize i = 0; i < size; ++i) {
            const u8 b = static_cast<u8>(0xA0 + 7 * i);
            (void)m_memory->write_bytes(at + i, &b, 1);
        }
    }

    /// The interpreter's outcome of @p code from @p cpu.
    struct Outcome {
        CpuState cpu;
        bool raised = false;
        u64 error = 0;
        u64 address = 0;
    };
    Outcome interpreted(const Bytes& code, const CpuState& from) {
        Outcome o;
        o.cpu = from;
        Interpreter interp(o.cpu, *m_memory);
        for (u32 steps = 0; o.cpu.rip != kCode64 + code.size(); ++steps) {
            if (steps == 20000) {
                ADD_FAILURE() << "never reached the end";
                break;
            }
            if (interp.step() == ExecResult::Exception) {
                o.raised = true;
                o.error = interp.context().exception_error;
                o.address = interp.context().exception_addr;
                break;
            }
        }
        o.cpu.materialize_lazy_flags();
        return o;
    }
    /// AF is undefined after a logic instruction, which a raise may follow.
    static constexpr u64 kFlags = 0x8C5;

    void expect_same(CpuState cpu, const Outcome& want) {
        cpu.materialize_lazy_flags();
        ASSERT_EQ(cpu.rip, want.cpu.rip);
        ASSERT_EQ(cpu.pending_raise.active, want.raised);
        if (want.raised) {
            ASSERT_EQ(cpu.pending_raise.args[0], want.error);
            ASSERT_EQ(cpu.pending_raise.args[1], want.address) << std::hex << want.address;
        }
        for (u8 r = 0; r < 16; ++r) {
            ASSERT_EQ(cpu.gpr.get64(r), want.cpu.gpr.get64(r)) << "gpr " << +r;
        }
        ASSERT_EQ(cpu.flags.rflags & kFlags, want.cpu.flags.rflags & kFlags);
        for (u8 x = 0; x < 16; ++x) {
            ASSERT_EQ(cpu.sse.xmm[x].u64_[0], want.cpu.sse.xmm[x].u64_[0]) << "xmm" << +x;
            ASSERT_EQ(cpu.sse.xmm[x].u64_[1], want.cpu.sse.xmm[x].u64_[1]) << "xmm" << +x;
        }
    }
    /// @p code from @p from in both, and the memory at @p at afterwards.
    void compare(const Bytes& code, const CpuState& from, GuestAddr at, usize size) {
        fill(at, size);
        const Outcome want = interpreted(code, from);
        const std::vector<int> expected = peek(at, size);
        for (int again = 0; again < 2; ++again) {
            fill(at, size);
            CpuState cpu = from;
            run(code, cpu);
            expect_same(cpu, want);
            ASSERT_EQ(peek(at, size), expected);
            if (HasFatalFailure()) return;
        }
    }

    static usize count(const std::vector<u32>& words, u32 word) {
        return static_cast<usize>(std::count(words.begin(), words.end(), word));
    }
    /// LSR X3, Xn, #14 | ADD X17, X14, Xm.
    static usize indexes(const std::vector<u32>& words) {
        return static_cast<usize>(std::count_if(words.begin(), words.end(), [](u32 w) {
            return (w & 0xFFFFFC1Fu) == arm64::lsr_x_imm(3, 0, kLinearHostPageShift);
        }));
    }
    static usize hosts(const std::vector<u32>& words) {
        return static_cast<usize>(std::count_if(words.begin(), words.end(), [](u32 w) {
            return (w & 0xFFE0FFFFu) == arm64::add_x(17, REG_LINEAR_BASE, 0);
        }));
    }

    std::array<u8, kFieldSize / 0x1000> m_dirty{}, m_armed{};
    bool m_watching = false;
};

}  // namespace vitreo::cpu::jit::test
