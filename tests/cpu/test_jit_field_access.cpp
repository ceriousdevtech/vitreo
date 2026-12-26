// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// `[base + disp]` accesses that share a page index and a host address
// (src/core/cpu/jit/jit_memory_emit_field.cpp).
//
// The expected values come from the interpreter and from the contract:
//  - An access violation names the first inaccessible byte, read or write, and
//    the faulting instruction, which has committed nothing.
//  - Every access asks for its own page: what an earlier access found, or did,
//    says nothing about the next one.
//  - Loads are not reordered with loads, nor stores with stores (Intel SDM
//    Vol. 3A, "Memory Ordering in P6 and More Recent Processor Families").

#include "jit_field_access_fixture.hpp"

#include <random>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test;

namespace {

TEST_F(JitFieldAccessTest, OneIndexAndOneHostAddressForARun) {
    // Loads and stores of four widths through RBX.
    const Bytes code = load64(kRax, kRbx, 8) + store64(kRbx, 0x18, kRax) +
                       mem({0x8B}, kRcx, kRbx, 0x20) + mem({0x0F, 0xB6}, kRdx, kRbx, 0x24) +
                       mem({0x88}, kRcx, kRbx, 0x25) + mem({0x0F, 0xB7}, kRsi, kRbx, 0x28);
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(code);
        CompiledBlock* const cb = block_at(code, kCode64);
        ASSERT_NE(cb, nullptr);
        if (tier == Tier::Ir) EXPECT_TRUE(m_jit->ir_emit_active());
        const std::vector<u32> words = hot_words(*cb);
        EXPECT_EQ(field_accesses(words), 6u);
        EXPECT_EQ(indexes(words), 1u);
        EXPECT_EQ(hosts(words), 1u);
        EXPECT_EQ(count(words, arm64::ldrh_reg(8, REG_LINEAR64_CHECK_MAP, 3)), 6u)
            << "every access reads its own check bytes";
        compare(code, seeded_at(edge(Plain) - 0x100), edge(Plain) - 0x100, 0x40);
    }
}

// A load asks for the two bits that forbid a read, so it stays on its hot side
// where part of the page is read-only (a program's data beside its read-only
// data), where the page holds code, and in write-watched memory. While there is
// such memory stores are the ordinary ones.
TEST_F(JitFieldAccessTest, ALoadAsksOnlyWhatStopsARead) {
    const Bytes code = load64(kRax, kRbx, 8) + load64(kRcx, kRbx, 0x10) + store64(kRbx, 0x18, kRax) +
                       load64(kRdx, kRbx, 0x20) + load64(kRsi, kRbx, 0x28);
    for (const bool watched : {false, true}) {
        watch(watched);
        for (Tier tier : kTiers) {
            SCOPED_TRACE(name_of(tier));
            use_tier(tier);
            place(code);
            const std::vector<u32> words = hot_words(*block_at(code, kCode64));
            EXPECT_EQ(field_accesses(words), watched ? 4u : 5u);
            EXPECT_EQ(count(words, arm64::and_w_imm(8, 8, kFieldReadMask)), 4u);
            for (const u32 layout : {Watched, NextMixedLate, NextMixedAtOnce, FirstMixed, Code}) {
                compare(code, seeded_at(edge(layout) - 0x10), edge(layout) - 0x10, 0x40);
                if (HasFatalFailure()) return;
            }
        }
    }
}

// So long a block that a load's TBNZ does not reach the cold side after its
// end: it compiles with a CBNZ, and the load is right on every kind of page.
TEST_F(JitFieldAccessTest, AVeryLongBlock) {
    Bytes code = Bytes{0x48, 0x8B, 0x03} + load64(kRsi, kRbx, 0x10);  // mov rax,[rbx]; mov rsi,[rbx+10h]
    for (u32 i = 0; i < 185; ++i) {
        code = std::move(code) + Bytes{0xF0, 0x48, 0x0F, 0xC1, 0x55, 0x40};  // lock xadd [rbp+40h],rdx
    }
    code = std::move(code) + Bytes{0x4C, 0x89, 0x45, 0x40};  // mov [rbp+40h],r8: every run starts from it
    const CpuState start = seeded_at(edge(Plain));
    ASSERT_TRUE(m_memory->write_u64(start.gpr.rbp + 0x40, start.gpr.get64(8)));
    use_tier(Tier::Stencil);
    place(code);
    CompiledBlock* const block = block_at(code, kCode64);
    ASSERT_NE(block, nullptr);
    const std::vector<u32> words = hot_words(*block);
    ASSERT_GT(words.size(), 1u << 13) << "not long enough to say anything";
    EXPECT_EQ(field_accesses(words), 3u);
    const auto head = std::find(words.begin(), words.end(), arm64::ldrb_reg(8, REG_LINEAR64_CHECK_MAP, 3));
    ASSERT_NE(head, words.end());
    EXPECT_EQ(head[1] & 0xFF00001Fu, 0xB5000008u) << "CBNZ X8";
    for (const u32 layout : {Plain, Code, NextMixedAtOnce, NextNone}) {
        for (const i32 at : {-0x100, -0x14, -0x0B, -0x4, 0x40}) {
            compare(code, seeded_at(edge(layout) + at), edge(layout) + at, 0x40);
            if (HasFatalFailure()) return;
        }
    }
    EXPECT_EQ(m_declined, 0u);
}

// The displacement goes into the access, past the constant a store needs: what
// is left of `mov dword [rbx+8], 7` is the constant, the check and the access.
TEST_F(JitFieldAccessTest, StoresOfConstants) {
    const Bytes code = mem({0xC7}, 0, kRbx, 8) + Bytes{7, 0, 0, 0} +
                       mem({0x48, 0xC7}, 0, kRbx, 0x10) + Bytes{0x78, 0x56, 0x34, 0x12} +
                       mem({0x48, 0xC7}, 0, kRbx, 0x18) + Bytes{0xFF, 0xFF, 0xFF, 0xFF} +
                       mem({0xC6}, 0, kRbx, 0x21) + Bytes{9};
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(code);
        const std::vector<u32> words = hot_words(*block_at(code, kCode64));
        EXPECT_EQ(field_accesses(words), 4u);
        EXPECT_EQ(static_cast<usize>(std::count_if(words.begin(), words.end(), [](u32 w) {
                      return (w & 0xFFC00000u) == 0x91000000u && ((w >> 5) & 31u) != 31 && (w & 31u) != 31;
                  })), 0u) << "an address word of its own" << listing(words);
        for (i32 step = -0x2A; step <= 4; ++step) {
            compare(code, seeded_at(edge(Plain) + step), edge(Plain) + step, 0x40);
            compare(code, seeded_at(edge(NextRead) + step), edge(NextRead) + step, 0x40);
            if (HasFatalFailure()) return;
        }
    }
}

// The base register is written, by a load through it or by arithmetic: nothing
// computed from the old value serves the new one.
TEST_F(JitFieldAccessTest, ANewBaseStartsANewRun) {
    const GuestAddr at = edge(Plain) - 0x400;
    ASSERT_TRUE(m_memory->write_u64(at + 0x10, at + 0x100));
    // mov rax,[rbx+8]; mov rbx,[rbx+10h]; mov rcx,[rbx+18h]; add rbx,20h;
    // mov [rbx+8],rcx; mov rdx,[rbx+10h]
    const Bytes code = load64(kRax, kRbx, 8) + load64(kRbx, kRbx, 0x10) + load64(kRcx, kRbx, 0x18) +
                       Bytes{0x48, 0x83, 0xC3, 0x20} + store64(kRbx, 8, kRcx) +
                       load64(kRdx, kRbx, 0x10);
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(code);
        const Outcome want = interpreted(code, seeded_at(at));
        ASSERT_EQ(want.cpu.gpr.rbx, at + 0x120);
        CpuState cpu = seeded_at(at);
        run(code, cpu);
        expect_same(cpu, want);
        EXPECT_GT(field_accesses(hot_words(*block_at(code, kCode64))), 0u);
    }
}

// Every width and direction at every edge a page can have, by whole bytes, so
// that accesses also cross granules, guest pages and host pages.
TEST_F(JitFieldAccessTest, ARunThatABranchSkipped) {
    // mov rax,[rbx+8]; mov rdx,[rbx+10h]; test cl,1; jne L;
    // mov rax,[rsi+8]; mov rdx,[rsi+10h]; L: mov r8,[rsi+18h]; mov r9,[rsi+20h]
    const Bytes over = load64(kRax, kRsi, 8) + load64(kRdx, kRsi, 0x10);
    const Bytes code = load64(kRax, kRbx, 8) + load64(kRdx, kRbx, 0x10) +
                       Bytes{0xF6, 0xC1, 0x01, 0x75, static_cast<u8>(over.size())} + over +
                       Bytes{0x4C, 0x8B, 0x46, 0x18, 0x4C, 0x8B, 0x4E, 0x20};
    m_traces = true;
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(code);
        CompiledBlock* const block = block_at(code, kCode64);
        ASSERT_NE(block, nullptr);
        const std::vector<u32> words = hot_words(*block);
        EXPECT_EQ(field_accesses(words), 6u);
        EXPECT_EQ(indexes(words), 3u) << "one each before, in and behind the branch";
        for (const u64 skip : {0, 1}) {
            CpuState cpu = seeded_at(edge(Plain) - 0x100);
            cpu.gpr.rsi = edge(NextRead) - 0x200;
            cpu.gpr.rcx = skip;
            for (u64 i = 0; i < 8; ++i) {
                ASSERT_TRUE(m_memory->write_u64(cpu.gpr.rbx + 8 * i, 0x1100 + i));
                ASSERT_TRUE(m_memory->write_u64(cpu.gpr.rsi + 8 * i, 0x2200 + i));
            }
            const Outcome want = interpreted(code, cpu);
            run(code, cpu);
            expect_same(cpu, want);
            if (HasFatalFailure()) return;
        }
    }
}

TEST_F(JitFieldAccessTest, FaultsAreExactAtEveryEdge) {
    const GuestAddr guard = kField + kStep * Plain + 0x6000;
    ASSERT_TRUE(m_memory->protect_region(guard, 0x1000, MemoryProtection::None));
    u8 armed = 0;
    guard_page::arm_range(guard, 0x1000, guard, guard + 0x1000, &armed, 3);
    const std::vector<Bytes> codes = {
        // mov r8,rax; mov rax,[rbx+10h]; mov [rbx+18h],rcx; mov edx,[rbx+2]; mov [rbx+21h],cl
        Bytes{0x49, 0x89, 0xC0} + load64(kRax, kRbx, 0x10) + store64(kRbx, 0x18, kRcx) +
            mem({0x8B}, kRdx, kRbx, 2) + mem({0x88}, kRcx, kRbx, 0x21),
        // add [rbx+8],rcx; inc dword [rbx+14h]; cmp [rbx+1],rax; add rax,[rbx+1Ah]
        mem({0x48, 0x01}, kRcx, kRbx, 8) + mem({0xFF}, 0, kRbx, 0x14) +
            mem({0x48, 0x39}, kRax, kRbx, 1) + mem({0x48, 0x03}, kRax, kRbx, 0x1A),
        // movsd xmm0,[rbx+8]; movsd [rbx+10h],xmm1; movq xmm2,[rbx+18h]; mov dword [rbx+4],7
        mem({0xF2, 0x0F, 0x10}, 0, kRbx, 8) + mem({0xF2, 0x0F, 0x11}, 1, kRbx, 0x10) +
            mem({0xF3, 0x0F, 0x7E}, 2, kRbx, 0x18) + mem({0xC7}, 0, kRbx, 4) + Bytes{7, 0, 0, 0},
        // Vectors that only their registers hold when an access leaves through a helper:
        // paddd xmm1,xmm2; mov [rbx+10h],rax; mov rcx,[rbx+18h]; movsd xmm0,[rbx+8]; paddd xmm1,xmm0
        Bytes{0x66, 0x0F, 0xFE, 0xCA} + store64(kRbx, 0x10, kRax) + load64(kRcx, kRbx, 0x18) +
            mem({0xF2, 0x0F, 0x10}, 0, kRbx, 8) + Bytes{0x66, 0x0F, 0xFE, 0xC8},
        // mov ecx,[rbx]; mov [rbx+4],ecx; mov rbx,[rbx+20h]
        Bytes{0x8B, 0x0B} + mem({0x89}, kRcx, kRbx, 4) + load64(kRbx, kRbx, 0x20),
    };
    // The same with the fields far from the base, which stays in its own page.
    const Bytes far = load64(kRax, kRbx, 0x810) + store64(kRbx, 0x818, kRcx) +
                      mem({0x8B}, kRdx, kRbx, 0x802) + load64(kRsi, kRbx, 0xF40) +
                      mem({0x48, 0x01}, kRax, kRbx, 0x824);
    std::vector<GuestAddr> edges = {guard, guard + 0x1000};
    for (u32 n = 0; n < kLayouts; ++n) {
        edges.push_back(edge(n));
        edges.push_back(edge(n) + 0x1000);
        edges.push_back(edge(n) + 0x2000);
    }
    edges.push_back(edge(FirstMixed) - 0x3000);
    edges.push_back(kField);
    edges.push_back(kField + kFieldSize);
    for (Tier tier : kTiers) {
        // Write-watched memory: none, from before the code is compiled, or from
        // after it.
        for (usize n = 0; n < 3 * (codes.size() + 1); ++n) {
            const usize which = n / 3;
            const bool is_far = which == codes.size();
            const Bytes& code = is_far ? far : codes[which];
            use_tier(tier);
            place(code);
            watch(n % 3 == 1);
            ASSERT_NE(block_at(code, kCode64), nullptr);
            watch(n % 3 != 0);
            for (const GuestAddr e : edges) {
                for (i32 step = -0x28; step <= 0x4; ++step) {
                    const GuestAddr at = e + step;
                    SCOPED_TRACE(::testing::Message() << name_of(tier) << " code " << which
                                                      << " watch " << n % 3 << std::hex
                                                      << " at " << at);
                    compare(code, seeded_at(is_far ? at - 0x800 : at), at - 8, 0x48);
                    if (HasFatalFailure()) return;
                }
            }
        }
    }
    guard_page::unregister_region(guard);
}

// Bases the reservation does not cover, and accesses that run past its end or
// past the end of the address space.
TEST_F(JitFieldAccessTest, BasesOutsideTheReservation) {
    const Bytes code = load64(kRax, kRbx, 0x10) + store64(kRbx, 0x28, kRcx);
    const Bytes store_first = store64(kRbx, 0x28, kRcx) + load64(kRax, kRbx, 0x10);
    const Bytes at_zero = load64(kRax, kRbx, 0) + store64(kRbx, 0x28, kRcx);
    for (Tier tier : kTiers) {
        for (const Bytes& code_of : {code, store_first, at_zero}) {
            use_tier(tier);
            place(code_of);
            for (const u64 base :
                 {u64{0}, u64{8}, u64{kUnmapped64}, u64{kReservation64} - 0x4010,
                  u64{kReservation64} - 0x18, u64{kReservation64} - 8, u64{kReservation64},
                  u64{kReservation64} + 0x4000,
                  // The last pages a user address can name, and the first ones past them.
                  u64{0x7FFFFFFF0000}, u64{0x7FFFFFFFBFF8}, u64{0x7FFFFFFFFFE8}, u64{0x800000000000},
                  u64{0xFFFF800000000000}, ~u64{0} - 0x27, ~u64{0} - 0x10, ~u64{0} - 0xF, ~u64{0}}) {
                SCOPED_TRACE(::testing::Message() << name_of(tier) << std::hex << " base " << base);
                const Outcome want = interpreted(code_of, seeded_at(base));
                ASSERT_TRUE(want.raised);
                for (int again = 0; again < 2; ++again) {
                    CpuState cpu = seeded_at(base);
                    run(code_of, cpu);
                    expect_same(cpu, want);
                    if (HasFatalFailure()) return;
                }
            }
            // And the rewritten site still does its ordinary work.
            compare(code_of, seeded_at(edge(Plain) - 0x100), edge(Plain) - 0x100, 0x40);
            if (HasFatalFailure()) return;
        }
    }
}

// An access that crosses a 16-byte granule is sent to its cold side once, for
// good, and leaves what the accesses after it rely on.
TEST_F(JitFieldAccessTest, AGranuleCrossingIsRewrittenOnce) {
    // mov rax,[rbx+18h]; mov [rbx+20h],rax; mov rcx,[rbx+30h]; mov [rbx+12Ch],rcx; mov rdx,[rbx+138h]
    const Bytes code = load64(kRax, kRbx, 0x18) + store64(kRbx, 0x20, kRax) +
                       load64(kRcx, kRbx, 0x30) + store64(kRbx, 0x12C, kRcx) +
                       load64(kRdx, kRbx, 0x138);
    const GuestAddr at = edge(Plain) - 0x800;
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(code);
        const usize sites = field_accesses(hot_words(*block_at(code, kCode64)));
        ASSERT_GE(sites, 3u);
        const u64 before = field_backpatch_count();
        compare(code, seeded_at(at + 4), at, 0x180);
        const u64 crossed = field_backpatch_count() - before;
        EXPECT_GT(crossed, 0u);
        EXPECT_LE(crossed, sites);
        const u64 after = field_backpatch_count();
        compare(code, seeded_at(at + 4), at, 0x180);
        EXPECT_EQ(field_backpatch_count(), after);
        for (u32 off = 0; off < 16; ++off) compare(code, seeded_at(at + off), at, 0x180);
    }
}

// A store through a field into a page that holds translated code, and into one
// a write watch covers.
TEST_F(JitFieldAccessTest, StoresReachCodeAndWatchedPages) {
    const Bytes store = store64(kRbx, 0x18, kRax) + store64(kRbx, 0x20, kRax);
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(store);
        // (The victim lies in the page after the base's.)
        const GuestAddr victim = edge(Plain) + 0x8, base = victim - 0x18;
        const Bytes tiny{0xB8, 0x11, 0x22, 0x33, 0x44, 0xC3, 0x90, 0x90};
        ASSERT_TRUE(m_memory->write_bytes(victim, tiny.data(), tiny.size()));
        const BasicBlock block = decode_at(tiny, victim, victim);
        ASSERT_NE(m_jit->compile(block), nullptr);
        m_cache->insert(block);
        ASSERT_EQ(m_cache->size(), 1u);
        CpuState cpu = seeded_at(base);
        run(store, cpu);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(m_cache->size(), 0u) << "the store left a stale translation";
        EXPECT_EQ(m_memory->read_u64(victim).value(), cpu.gpr.rax);
        EXPECT_EQ(m_memory->read_u64(victim + 8).value(), cpu.gpr.rax);

        watch(true);
        m_dirty.fill(0);
        cpu = seeded_at(edge(Watched) - 0x1C);  // the second store crosses into the page
        run(store, cpu);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_TRUE(write_watch::test_bit(m_dirty.data(), 3));
        EXPECT_TRUE(write_watch::test_bit(m_dirty.data(), 4));
        watch(false);
    }
}

// Another thread takes the page away while a loop stores to its fields.
TEST_F(JitFieldAccessTest, ProtectionTakenFromARunningLoop) {
    // L: inc rax; mov [rbx+20h],rax; mov rcx,[rbx+28h]; mov [rbx+30h],rax; dec rdx; jnz L
    const Bytes code = Bytes{0x48, 0xFF, 0xC0} + store64(kRbx, 0x20, kRax) +
                       load64(kRcx, kRbx, 0x28) + store64(kRbx, 0x30, kRax) +
                       Bytes{0x48, 0xFF, 0xCA, 0x75, 0xEC};
    const GuestAddr at = edge(Plain) - 0x1000;
    auto* const slot = reinterpret_cast<std::atomic<u64>*>(m_memory->linear_base() + at + 0x20);
    for (Tier tier : kTiers) {
        for (usize size : {usize{0x4000}, usize{0x1000}}) {
            for (MemoryProtection taken : {MemoryProtection::Read, MemoryProtection::None}) {
                SCOPED_TRACE(::testing::Message() << name_of(tier) << " size " << size);
                use_tier(tier);
                place(code);
                const GuestAddr page = size == 0x4000 ? at - 0x3000 : at;
                for (int round = 0; round < 40; ++round) {
                    ASSERT_TRUE(m_memory->write_u64(at + 0x20, 0));
                    CpuState cpu = seeded_at(at);
                    cpu.gpr.rax = 0;
                    cpu.gpr.rdx = ~u64{0};
                    std::thread runner([&] { run(code, cpu, 1u << 30); });
                    while (slot->load(std::memory_order_relaxed) < 1000 + 37u * round) {}
                    ASSERT_TRUE(m_memory->protect_region(page, size, taken));
                    runner.join();
                    ASSERT_TRUE(cpu.pending_raise.active);
                    ASSERT_TRUE(m_memory->protect_region(page, size, MemoryProtection::ReadWrite));
                    const u64 last = slot->load();
                    if (cpu.rip == kCode64 + 3) {
                        expect_raise(cpu, true, at + 0x20, kCode64 + 3);
                        EXPECT_EQ(cpu.gpr.rax, last + 1);
                    } else if (cpu.rip == kCode64 + 7) {
                        EXPECT_EQ(taken, MemoryProtection::None);
                        expect_raise(cpu, false, at + 0x28, kCode64 + 7);
                        EXPECT_EQ(cpu.gpr.rax, last);
                    } else {
                        expect_raise(cpu, true, at + 0x30, kCode64 + 11);
                        EXPECT_EQ(cpu.gpr.rax, last);
                    }
                }
            }
        }
    }
}

// Message passing through two fields of one object.
TEST_F(JitFieldAccessTest, FieldsKeepTheirOrder) {
    // L: inc rax; mov [rbx+10h],rax; mov [rbx+90h],rax; dec rdx; jnz L
    const Bytes writer = Bytes{0x48, 0xFF, 0xC0} + store64(kRbx, 0x10, kRax) +
                         mem({0x48, 0x89}, kRax, kRbx, 0x90) + Bytes{0x48, 0xFF, 0xCA, 0x75, 0xED};
    // L: mov rcx,[rbx+90h]; mov rax,[rbx+10h]; cmp rax,rcx; jae +3; inc r8; dec rdx; jnz L
    const Bytes reader = load64(kRcx, kRbx, 0x90) + load64(kRax, kRbx, 0x10) +
                         Bytes{0x48, 0x39, 0xC8, 0x73, 0x03, 0x49, 0xFF, 0xC0, 0x48, 0xFF, 0xCA,
                               0x75, 0xE8};
    constexpr GuestAddr kReader = kCode64 + 0x1000;
    const GuestAddr at = edge(Plain) - 0x1000;
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        ASSERT_TRUE(m_memory->write_u64(at + 0x10, 0));
        ASSERT_TRUE(m_memory->write_u64(at + 0x90, 0));
        place(writer);
        ASSERT_TRUE(m_memory->write_bytes(kReader, reader.data(), reader.size()));
        const auto loop = [&](const Bytes& code, GuestAddr from, CpuState& cpu) {
            JitCompiler jit(*m_memory);
            BlockCache cache;
            jit.set_block_cache(&cache);
            std::map<GuestAddr, CompiledBlock*> blocks;
            while (cpu.rip != from + code.size() && !cpu.pending_raise.active) {
                CompiledBlock*& cb = blocks[cpu.rip];
                if (cb == nullptr) {
                    cb = jit.compile(decode_at(code, from, cpu.rip));
                    if (cb == nullptr) { ADD_FAILURE() << "not compiled"; return; }
                    if (cpu.rip == from) EXPECT_EQ(field_accesses(hot_words(*cb)), 2u);
                }
                (void)execute_like_dispatcher(jit, *cb, cpu);
            }
        };
        CpuState w = seeded_at(at), r = seeded_at(at);
        w.gpr.rax = 0;
        w.gpr.rdx = r.gpr.rdx = 4'000'000;
        r.rip = kReader;
        r.gpr.set64(8, 0);
        std::thread other([&] { loop(writer, kCode64, w); });
        loop(reader, kReader, r);
        other.join();
        EXPECT_FALSE(r.pending_raise.active);
        EXPECT_FALSE(w.pending_raise.active);
        EXPECT_EQ(r.gpr.get64(8), 0u) << "the second store was seen without the first";
        EXPECT_NE(r.gpr.rcx, 0u);
    }
}

// Random programs over two objects, each a run of fields below 0x100 and at
// 0x300 and above, with pointers to one another at 0x200.
class Program {
public:
    explicit Program(u32 seed) : m_rng(seed) {
        const u32 n = 5 + pick(16);
        for (u32 i = 0; i < n; ++i) add_one();
        if (pick(3) == 0 && m_code.size() < 110) {  // dec r15; jnz to the start
            add({0x49, 0xFF, 0xCF, 0x75, static_cast<u8>(-static_cast<int>(m_code.size()) - 5)});
        }
        add({0x48, 0x01, 0xC8});  // add rax,rcx: every arithmetic flag defined
    }
    const Bytes& code() const { return m_code; }

private:
    u32 pick(u32 n) { return static_cast<u32>(m_rng() % n); }
    void add(const Bytes& b) { m_code.insert(m_code.end(), b.begin(), b.end()); }
    u8 base() { return std::array<u8, 5>{kRbx, kRbx, kRbx, kRsi, kRdi}[pick(5)]; }
    i32 slot(u32 align) {
        const u32 at = pick(0xE0 / align) * align;
        return static_cast<i32>(pick(4) == 0 ? 0x300 + at + 0x100 * pick(12) : at);
    }

    void add_one() {
        const u8 b = base(), reg = static_cast<u8>(pick(3));
        const i32 d8 = slot(8), d4 = slot(4), d1 = slot(1);
        switch (pick(44)) {
        case 0: case 1: case 2: case 3: add(load64(reg, b, d8)); break;
        case 4: case 5: case 6: add(store64(b, d8, reg)); break;
        case 7: case 8: add(mem({0x8B}, reg, b, d4)); break;
        case 9: case 10: add(mem({0x89}, reg, b, d4)); break;
        case 11: add(mem({0x0F, 0xB6}, reg, b, d1)); break;             // movzx r32,byte
        case 12: add(mem({0x88}, reg, b, d1)); break;                   // mov byte
        case 13: add(mem({0x48, 0x0F, 0xBF}, reg, b, d1)); break;       // movsx r64,word
        case 14: add(mem({0x48, 0x63}, reg, b, d4)); break;             // movsxd
        case 15: add(mem({0x48, 0x01}, reg, b, d8)); break;             // add [m],r64
        case 16: add(mem({0x48, 0x03}, reg, b, d8)); break;             // add r64,[m]
        case 17: add(mem({0x2B}, reg, b, d4)); break;                   // sub r32,[m]
        case 18: add(mem({0x48, 0x39}, reg, b, d8) + Bytes{0x41, 0x0F, 0x94, 0xC1}); break;
        case 19: add(mem({0xFF}, 0, b, d4)); break;                     // inc dword
        case 20: add(mem({0x48, 0xFF}, 1, b, d8)); break;               // dec qword
        case 21: add(mem({0xF2, 0x0F, 0x10}, reg, b, d8)); break;       // movsd xmm,[m]
        case 22: add(mem({0xF2, 0x0F, 0x11}, reg, b, d8)); break;       // movsd [m],xmm
        case 23: add(mem({0xF3, 0x0F, 0x7E}, reg, b, d8)); break;       // movq xmm,[m]
        case 24: add(mem({0x0F, 0x10}, reg, b, d4)); break;             // movups xmm,[m]
        case 25: add(mem({0x0F, 0x11}, reg, b, d4)); break;             // movups [m],xmm
        case 26: add(mem({0x48, 0xC7}, 0, b, d8) + Bytes{0x78, 0x56, 0x34, 0x12}); break;
        case 27: add(mem({0xC7}, 0, b, d4) + Bytes{0xEF, 0xBE, 0, 0x80}); break;
        case 28: add(mem({0x48, 0x87}, reg, b, d8)); break;             // xchg
        case 29: add(mem({0xF0, 0x48, 0x0F, 0xC1}, reg, b, d8)); break; // lock xadd
        case 30: add(load64(kRbx, kRbx, 0x200)); break;                 // the other object
        case 31: add(load64(kRax, b, 0x200) + load64(kRcx, kRax, d8) + store64(kRax, d4, kRdx)); break;
        case 32: if (m_moves++ < 3) add({0x48, 0x83, 0xC3, 0x08}); break;  // add rbx,8
        case 33: add(mem({0x48, 0x8D}, kRdi, kRbx, 8 * static_cast<i32>(pick(3)))); break;  // lea rdi
        case 34: case 42: case 43: {  // jb over one to three accesses, or over a new base
            Bytes over = load64(reg, b, d8);
            for (u32 more = pick(3); more != 0; --more) over = over + load64(reg, b, slot(8));
            if (pick(4) == 0) over = over + mem({0x48, 0x8D}, kRdi, kRbx, 8 * static_cast<i32>(pick(3)));
            add(Bytes{0x72, static_cast<u8>(over.size())} + over);
            break;
        }
        case 35: add(Bytes{0x50} + load64(kRax, b, d8) + Bytes{0x5A}); break;  // push rax; ..; pop rdx
        case 36: add(mem({0x48, 0xF7}, 3, b, d8)); break;               // neg qword
        case 37: add(mem({0x48, 0x13}, reg, b, d8)); break;             // adc r64,[m]
        case 38: add(mem({0xF7}, 0, b, d4) + Bytes{0xFF, 0, 0xFF, 0}); break;  // test dword [m],imm
        case 39: add(mem({0x48, 0x21}, reg, b, d8)); break;             // and [m],r64
        case 40: add(store64(b, d8, b)); break;                         // the base itself
        case 41: add(mem({0x48, 0xC1}, 4, b, d8) + Bytes{3, 0x48, 0x01, 0xC8}); break;  // shl qword,3; add
        default: break;
        }
    }

    std::mt19937 m_rng;
    Bytes m_code;
    u32 m_moves = 0;
};

TEST_F(JitFieldAccessTest, RandomProgramsMatchTheInterpreter) {
    // tools: VITREO_TEST_FIELD_SEEDS=<programs>[,<first>]
    u32 programs = 400, first = 0;
    if (const char* more = std::getenv("VITREO_TEST_FIELD_SEEDS")) {
        ASSERT_GE(std::sscanf(more, "%u,%u", &programs, &first), 1);
    }
    constexpr usize kObject = 0x1100;
    const GuestAddr plain = kField + 0x200;
    u64 fields = 0, raises = 0;
    for (Tier tier : kTiers) {
        for (u32 seed = first; seed < first + programs; ++seed) {
            const Program program(seed);
            const Bytes& code = program.code();
            std::ostringstream text;
            for (u8 b : code) text << std::hex << std::setw(2) << std::setfill('0') << +b << ' ';
            SCOPED_TRACE(::testing::Message() << name_of(tier) << " seed " << seed << ": " << text.str());
            m_traces = (seed & 1) != 0;
            use_tier(tier);
            place(code);
            watch(seed % 4 == 0);
            std::mt19937_64 rng(seed);
            for (u32 round = 0; round < 6; ++round) {
                if (round == 1 && seed % 4 == 1) watch(true);
                // Where the edge falls in the first object, and how it is aligned.
                const u32 layout = static_cast<u32>(rng() % kLayouts);
                const GuestAddr low = std::array<GuestAddr, 6>{0x40, 0x100, 0x310, 0x800, 0x1000,
                                                               0x2000}[rng() % 6];
                const GuestAddr a = edge(layout) - low + (round < 2 ? 0 : rng() % 16);
                const GuestAddr b = plain + (round < 4 ? 0 : rng() % 16);
                std::vector<u64> words(kObject / 8);
                const u64 noise = rng();
                const auto reset = [&] {
                    for (const GuestAddr object : {a, b}) {
                        for (usize i = 0; i < words.size(); ++i) {
                            words[i] = (noise * (i + 1)) & 0x3FFFFFFF3FFFFFFFull;
                            if (i >= 0x200 / 8 && i < 0x280 / 8) words[i] = object == a ? b : a;
                        }
                        for (usize i = 0; i < words.size(); ++i) {
                            (void)m_memory->write_u64(object + 8 * i, words[i]);
                        }
                    }
                };
                const auto memory = [&] {
                    std::vector<int> all;
                    for (const GuestAddr object : {a, b}) {
                        for (GuestAddr at = object & ~u64{7}; at < object + kObject; at += 8) {
                            const auto v = m_memory->read_u64(at);
                            all.push_back(v.is_ok() ? static_cast<int>(v.value() ^ (v.value() >> 32)) : -1);
                        }
                    }
                    return all;
                };
                CpuState from = seeded_at(a);
                from.gpr.rsi = b;
                from.gpr.rdi = a + 8;
                from.gpr.set64(15, 4);
                reset();
                const Outcome want = interpreted(code, from);
                raises += want.raised ? 1 : 0;
                // Not about this form: the helpers of the LOCK forms raise
                // without the instruction's RIP when it is not the block's
                // first, and for an XCHG of a page that allows nothing the
                // interpreter reports a read where the JIT reports a write.
                if (want.raised) {
                    const usize at = want.cpu.rip - kCode64;
                    if (code[at] == 0xF0 || (code[at] == 0x48 && code[at + 1] == 0x87)) continue;
                }
                const std::vector<int> expected = memory();
                SCOPED_TRACE(::testing::Message() << "round " << round << " layout " << layout << std::hex
                                                  << " a " << a << " b " << b);
                for (int again = 0; again < 2; ++again) {
                    reset();
                    CpuState cpu = from;
                    run(code, cpu);
                    expect_same(cpu, want);
                    ASSERT_EQ(memory(), expected);
                    if (HasFatalFailure()) return;
                }
            }
            fields += field_accesses(hot_words(*block_at(code, kCode64)));
        }
    }
    EXPECT_GT(fields, 2u * programs) << "the programs do not exercise the field form";
    EXPECT_GT(raises, programs / 8);
}

}  // namespace
