// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// How a 16-byte store takes its place behind earlier guest accesses
// (JitCompiler::vector_store_order).
//
// The expected values come from the interpreter and from the contract:
//  - Stores are not reordered with stores, whatever their width (Intel SDM
//    Vol. 3A, "Memory Ordering in P6 and More Recent Processor Families").
//  - A 16-byte MOVAPS/MOVAPD/MOVDQA store is atomic. MOVUPS, MOVUPD, MOVDQU and
//    every 32-byte store may be several accesses ("Guaranteed Atomic
//    Operations"), but a store that faults commits nothing.

#include "jit_field_access_fixture.hpp"

#include <mach/mach.h>
#include <mach/mach_vm.h>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test;

namespace {

struct StoreForm {
    const char* name;
    std::initializer_list<u8> op;
    u32 width;
    bool checked;  // raises #GP off a multiple of its width
};
const StoreForm kForms[] = {
    {"movups", {0x0F, 0x11}, 16, false},       {"movupd", {0x66, 0x0F, 0x11}, 16, false},
    {"movdqu", {0xF3, 0x0F, 0x7F}, 16, false}, {"movaps", {0x0F, 0x29}, 16, true},
    {"movdqa", {0x66, 0x0F, 0x7F}, 16, true},  {"vmovups xmm", {0xC5, 0xF8, 0x11}, 16, false},
    {"vmovdqu ymm", {0xC5, 0xFE, 0x7F}, 32, false}, {"vmovaps ymm", {0xC5, 0xFC, 0x29}, 32, true},
};
const StoreForm& form(std::string_view name) {
    return *std::find_if(std::begin(kForms), std::end(kForms),
                         [&](const StoreForm& f) { return name == f.name; });
}

const u32 kReleaseHalf = arm64::stlr_x(8, 17);
const u32 kAddZero = arm64::staddl_zero_x(17);

/// L: @p f [rbx],xmm0; add rbx,width; dec rdx; jnz L
Bytes fill_loop(const StoreForm& f) {
    Bytes b = mem(f.op, 0, kRbx, 0) +
              Bytes{0x48, 0x83, 0xC3, static_cast<u8>(f.width), 0x48, 0xFF, 0xCA, 0x75};
    b.push_back(static_cast<u8>(-static_cast<int>(b.size()) - 1));
    return b;
}

class JitVectorStoreOrderTest : public JitFieldAccessTest {
protected:
    CpuState vectors_at(u64 base) {
        CpuState cpu = seeded_at(base);
        for (u8 x = 0; x < 16; ++x) {
            cpu.avx.ymm_high[x].u64_[0] = 0x5060708090A0B0C0ull + x;
            cpu.avx.ymm_high[x].u64_[1] = 0xD0E0F00112233445ull + x;
        }
        return cpu;
    }

    /// @p code at @p from until its end, on this thread's own compiler.
    void loop(const Bytes& code, GuestAddr from, CpuState& cpu) {
        JitCompiler jit(*m_memory);
        BlockCache cache;
        jit.set_block_cache(&cache);
        std::map<GuestAddr, CompiledBlock*> blocks;
        while (cpu.rip != from + code.size() && !cpu.pending_raise.active) {
            CompiledBlock*& cb = blocks[cpu.rip];
            if (cb == nullptr) cb = jit.compile(decode_at(code, from, cpu.rip));
            if (cb == nullptr) {
                ADD_FAILURE() << "not compiled";
                return;
            }
            (void)execute_like_dispatcher(jit, *cb, cpu);
        }
    }
    /// Both programs at once.
    void race(const Bytes& writer, CpuState& w, const Bytes& reader, CpuState& r) {
        constexpr GuestAddr kReader = kCode64 + 0x1000;
        place(writer);
        ASSERT_TRUE(m_memory->write_bytes(kReader, reader.data(), reader.size()));
        r.rip = kReader;
        std::thread other([&] { loop(writer, kCode64, w); });
        loop(reader, kReader, r);
        other.join();
        ASSERT_FALSE(w.pending_raise.active);
        ASSERT_FALSE(r.pending_raise.active);
    }
};

TEST_F(JitVectorStoreOrderTest, TheHotPathWaitsForNoOtherStore) {
    for (Tier tier : kTiers) {
        for (const StoreForm& f : kForms) {
            SCOPED_TRACE(::testing::Message() << name_of(tier) << " " << f.name);
            use_tier(tier);
            const bool splits = !f.checked && f.op.begin()[0] != 0xC5;
            const Bytes once = mem(f.op, 0, kRbx, 0x20);
            place(once);
            const std::vector<u32> alone = hot_words(*block_at(once, kCode64));
            EXPECT_EQ(count(alone, kReleaseHalf), splits ? 2u : 0u) << listing(alone);
            EXPECT_EQ(count(alone, kDmbIsh), splits ? 0u : 1u) << listing(alone);
            EXPECT_EQ(count(alone, kAddZero), 0u);

            if (splits) {  // each byte once
                EXPECT_EQ(std::count_if(alone.begin(), alone.end(), [](u32 w) {
                    return (w & ~u32{31}) == arm64::str_q_uoff(0, 17, 0) || is_linear_q_access(w, true);
                }), 0) << listing(alone);
            }

            const Bytes again = fill_loop(f);
            place(again);
            const std::vector<u32> looped = hot_words(*block_at(again, kCode64));
            const bool atomic = m_jit->ir_emit_active() && f.checked && f.width == 16;
            EXPECT_EQ(count(looped, kAddZero), atomic ? 1u : 0u) << listing(looped);
            EXPECT_EQ(count(looped, kReleaseHalf), splits ? 2u : 0u) << listing(looped);
        }
    }
}

TEST_F(JitVectorStoreOrderTest, EveryAddressAndEveryKindOfPage) {
    for (const bool watched : {false, true}) {
        watch(watched);
        for (Tier tier : kTiers) {
            for (const StoreForm& f : kForms) {
                use_tier(tier);
                // cmp rax,rcx: the store keeps the flags.
                const Bytes code = Bytes{0x48, 0x39, 0xC8} + mem(f.op, 3, kRbx, 0x20);
                place(code);
                for (u32 layout = 0; layout < kLayouts; ++layout) {
                    for (i32 at = -48; at <= 16; ++at) {
                        if (f.checked && at % static_cast<i32>(f.width) != 0) continue;
                        const GuestAddr to = edge(layout) + at;
                        SCOPED_TRACE(::testing::Message() << name_of(tier) << " " << f.name << " layout "
                                                          << layout << " at " << at);
                        compare(code, vectors_at(to - 0x20), edge(layout) - 0x40, 0x80);
                        if (HasFatalFailure()) return;
                    }
                }
            }
        }
    }
}

TEST_F(JitVectorStoreOrderTest, LoopsOverTheEdge) {
    for (Tier tier : kTiers) {
        for (const StoreForm& f : kForms) {
            use_tier(tier);
            const Bytes code = fill_loop(f);
            place(code);
            for (u32 layout = 0; layout < kLayouts; ++layout) {
                for (const u32 off : {0u, 8u, 4u, 1u}) {
                    if (f.checked && off != 0) continue;
                    SCOPED_TRACE(::testing::Message() << name_of(tier) << " " << f.name << " layout "
                                                      << layout << " off " << off);
                    const GuestAddr from = edge(layout) - 0x100 + off;
                    CpuState cpu = vectors_at(from);
                    cpu.gpr.rdx = 0x200 / f.width;
                    compare(code, cpu, from - 0x20, 0x240);
                    if (HasFatalFailure()) return;
                }
            }
        }
    }
}

TEST_F(JitVectorStoreOrderTest, AStoreIsNotSeenBeforeAnEarlierOne) {
    struct Case { const char* name; u32 flag; };
    const Case cases[] = {{"movups", 0x90}, {"movups", 0x98}, {"movdqu", 0x94}, {"movdqa", 0x90},
                          {"vmovdqu ymm", 0xA0}, {"vmovdqu ymm", 0x98}};
    for (Tier tier : kTiers) {
        for (const Case& c : cases) {
            const StoreForm& f = form(c.name);
            for (u32 half = 0; half < f.width; half += 8) {
                SCOPED_TRACE(::testing::Message() << name_of(tier) << " " << c.name << " at " << c.flag
                                                  << " read at " << half);
                use_tier(tier);
                // L: inc rax; movq xmm0,rax; punpcklqdq xmm0,xmm0; vinsertf128 ymm0,ymm0,xmm0,1
                //    mov [rbx+10h],rax; movups [rbx+20h],xmm0; <form> [rbx+flag],xmm0; dec rdx; jnz L
                Bytes writer = Bytes{0x48, 0xFF, 0xC0, 0x66, 0x48, 0x0F, 0x6E, 0xC0, 0x66, 0x0F, 0x6C, 0xC0};
                if (f.width == 32) writer = writer + Bytes{0xC4, 0xE3, 0x7D, 0x18, 0xC0, 0x01};
                writer = writer + store64(kRbx, 0x10, kRax) + mem({0x0F, 0x11}, 0, kRbx, 0x20) +
                         mem(f.op, 0, kRbx, static_cast<i32>(c.flag)) + Bytes{0x48, 0xFF, 0xCA, 0x75};
                writer.push_back(static_cast<u8>(-static_cast<int>(writer.size()) - 1));
                // L: mov rcx,[rbx+flag+half]; mov rax,[rbx+10h]; mov rsi,[rbx+28h]; cmp rax,rcx; jae +3
                //    inc r8; cmp rsi,rcx; jae +3; inc r9; dec rdx; jnz L
                Bytes reader = load64(kRcx, kRbx, static_cast<i32>(c.flag + half)) +
                               load64(kRax, kRbx, 0x10) + load64(kRsi, kRbx, 0x28) +
                               Bytes{0x48, 0x39, 0xC8, 0x73, 0x03, 0x49, 0xFF, 0xC0, 0x48, 0x39, 0xCE,
                                     0x73, 0x03, 0x49, 0xFF, 0xC1, 0x48, 0xFF, 0xCA, 0x75};
                reader.push_back(static_cast<u8>(-static_cast<int>(reader.size()) - 1));
                const GuestAddr at = edge(Plain) - 0x1000;
                for (u32 i = 0; i < 0x100; i += 8) ASSERT_TRUE(m_memory->write_u64(at + i, 0));
                CpuState w = seeded_at(at), r = seeded_at(at);
                w.gpr.rax = 0;
                w.gpr.rdx = r.gpr.rdx = 1'000'000;
                r.gpr.set64(8, 0);
                r.gpr.set64(9, 0);
                race(writer, w, reader, r);
                if (HasFatalFailure()) return;
                EXPECT_EQ(r.gpr.get64(8), 0u) << "seen without the scalar store before it";
                EXPECT_EQ(r.gpr.get64(9), 0u) << "seen without the vector store before it";
                EXPECT_NE(r.gpr.rcx, 0u);
            }
        }
    }
}

// However many accesses a store is, it writes each byte once: what another
// thread puts there after seeing it stays.
TEST_F(JitVectorStoreOrderTest, AStoreWritesEachByteOnce) {
    for (Tier tier : kTiers) {
        for (const char* name : {"movups", "movdqa", "vmovdqu ymm"}) {
            for (const u32 to : {0x80u, 0x88u, 0x84u}) {
                if (to != 0x80 && form(name).checked) continue;
                for (u32 half = 0; half < form(name).width; half += 8) {
                    SCOPED_TRACE(::testing::Message() << name_of(tier) << " " << name << " at " << to
                                                      << " half " << half);
                    use_tier(tier);
                    // L: inc rax; movq xmm0,rax; punpcklqdq xmm0,xmm0; vinsertf128 ymm0,ymm0,xmm0,1
                    //    <form> [rbx+to],xmm0; W: mov rcx,[rbx+to+half]; test rcx,rcx; jnz W
                    //    dec rdx; jnz L
                    Bytes code = Bytes{0x48, 0xFF, 0xC0, 0x66, 0x48, 0x0F, 0x6E, 0xC0, 0x66, 0x0F, 0x6C, 0xC0,
                                       0xC4, 0xE3, 0x7D, 0x18, 0xC0, 0x01} +
                                 mem(form(name).op, 0, kRbx, static_cast<i32>(to)) +
                                 load64(kRcx, kRbx, static_cast<i32>(to + half)) +
                                 Bytes{0x48, 0x85, 0xC9, 0x75, 0xF4, 0x48, 0xFF, 0xCA, 0x75};
                    code.push_back(static_cast<u8>(-static_cast<int>(code.size()) - 1));
                    ASSERT_EQ(load64(kRcx, kRbx, static_cast<i32>(to + half)).size(), 7u);
                    const GuestAddr at = edge(Plain) - 0x1000;
                    for (u32 i = 0; i < 0x100; i += 8) ASSERT_TRUE(m_memory->write_u64(at + i, 0));
                    auto* const slot = reinterpret_cast<u64*>(m_memory->linear_base() + at + to + half);
                    CpuState w = seeded_at(at);
                    w.gpr.rax = 0;
                    w.gpr.rdx = 150'000;
                    place(code);
                    std::atomic<bool> done{false};
                    std::thread writer([&] {
                        loop(code, kCode64, w);
                        done.store(true);
                    });
                    u64 last = 0, again = 0;
                    while (!done.load(std::memory_order_relaxed)) {
                        const u64 seen = __atomic_load_n(slot, __ATOMIC_RELAXED);
                        if (seen == 0) continue;
                        if (seen == last) ++again;
                        last = seen;
                        __atomic_store_n(slot, u64{0}, __ATOMIC_RELAXED);
                    }
                    writer.join();
                    ASSERT_FALSE(w.pending_raise.active);
                    EXPECT_EQ(again, 0u) << "an answer was overwritten by the store it answered";
                    EXPECT_EQ(last, 150'000u);
                }
            }
        }
    }
}

TEST_F(JitVectorStoreOrderTest, AnAlignedStoreIsOneAccess) {
    // L: inc rax; movq xmm0,rax; punpcklqdq xmm0,xmm0; movdqa [rbx+90h],xmm0; dec rdx; jnz L
    Bytes writer = Bytes{0x48, 0xFF, 0xC0, 0x66, 0x48, 0x0F, 0x6E, 0xC0, 0x66, 0x0F, 0x6C, 0xC0} +
                   mem({0x66, 0x0F, 0x7F}, 0, kRbx, 0x90) + Bytes{0x48, 0xFF, 0xCA, 0x75};
    writer.push_back(static_cast<u8>(-static_cast<int>(writer.size()) - 1));
    // L: movaps xmm1,[rbx+90h]; movq rax,xmm1; punpckhqdq xmm1,xmm1; movq rcx,xmm1; cmp rax,rcx
    //    je +3; inc r8; dec rdx; jnz L
    Bytes reader = mem({0x0F, 0x28}, 1, kRbx, 0x90) +
                   Bytes{0x66, 0x48, 0x0F, 0x7E, 0xC8, 0x66, 0x0F, 0x6D, 0xC9, 0x66, 0x48, 0x0F, 0x7E,
                         0xC9, 0x48, 0x39, 0xC8, 0x74, 0x03, 0x49, 0xFF, 0xC0, 0x48, 0xFF, 0xCA, 0x75};
    reader.push_back(static_cast<u8>(-static_cast<int>(reader.size()) - 1));
    const GuestAddr at = edge(Plain) - 0x1000;
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        ASSERT_TRUE(m_memory->write_u64(at + 0x90, 0));
        ASSERT_TRUE(m_memory->write_u64(at + 0x98, 0));
        CpuState w = seeded_at(at), r = seeded_at(at);
        w.gpr.rax = 0;
        w.gpr.rdx = r.gpr.rdx = 3'000'000;
        r.gpr.set64(8, 0);
        race(writer, w, reader, r);
        if (HasFatalFailure()) return;
        EXPECT_EQ(r.gpr.get64(8), 0u) << "half of a MOVDQA was seen without the other";
        EXPECT_NE(r.gpr.rcx, 0u);
    }
}

// Write-combined memory (a D3D12 heap with that page property) takes no atomic
// access. A store there gets its fence back, once, and every thread that was
// about to run the old word carries on.
TEST_F(JitVectorStoreOrderTest, WriteCombinedMemory) {
    const GuestAddr page = edge(Plain) - 0x4000;
    memory_object_size_t size = 0x4000;
    mach_port_t entry = MACH_PORT_NULL;
    vm_prot_t how = VM_PROT_READ | VM_PROT_WRITE | MAP_MEM_NAMED_CREATE;
    SET_MAP_MEM(MAP_MEM_WCOMB, how);
    ASSERT_EQ(mach_make_memory_entry_64(mach_task_self(), &size, 0, how, &entry, MACH_PORT_NULL),
              KERN_SUCCESS);
    mach_vm_address_t host = reinterpret_cast<mach_vm_address_t>(m_memory->linear_base()) + page;
    ASSERT_EQ(mach_vm_map(mach_task_self(), &host, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, entry, 0,
                          FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
                          VM_INHERIT_NONE),
              KERN_SUCCESS);
    mach_port_deallocate(mach_task_self(), entry);

    const Bytes code = fill_loop(form("movdqa"));
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(code);
        CompiledBlock* const cb = block_at(code, kCode64);
        ASSERT_NE(cb, nullptr);
        const usize atomics = m_jit->ir_emit_active() ? 1u : 0u;
        ASSERT_EQ(count(hot_words(*cb), kAddZero), atomics);
        const usize fences = count(hot_words(*cb), kDmbIsh);
        std::array<CpuState, 4> cpus;
        std::vector<std::thread> threads;
        std::atomic<u32> ready{0};
        for (u32 n = 0; n < cpus.size(); ++n) {
            cpus[n] = vectors_at(page + 0x800 * n);
            cpus[n].gpr.rdx = 0x80;
            cpus[n].sse.xmm[0].u64_[0] = 0x1111111111111111ull * (n + 1);
            threads.emplace_back([&, n] {
                ready.fetch_add(1);
                while (ready.load() != cpus.size()) {}
                while (cpus[n].rip != kCode64 + code.size() && !cpus[n].pending_raise.active) {
                    (void)execute_like_dispatcher(*m_jit, *cb, cpus[n]);
                }
            });
        }
        for (std::thread& t : threads) t.join();
        for (u32 n = 0; n < cpus.size(); ++n) {
            ASSERT_FALSE(cpus[n].pending_raise.active);
            EXPECT_EQ(cpus[n].gpr.rbx, page + 0x800 * (n + 1));
            for (u32 i = 0; i < 0x800; i += 16) {
                ASSERT_EQ(m_memory->read_u64(page + 0x800 * n + i).value(), cpus[n].sse.xmm[0].u64_[0]);
                ASSERT_EQ(m_memory->read_u64(page + 0x800 * n + i + 8).value(), cpus[n].sse.xmm[0].u64_[1]);
            }
        }
        EXPECT_EQ(count(hot_words(*cb), kAddZero), 0u);
        EXPECT_EQ(count(hot_words(*cb), kDmbIsh), fences + atomics);
        compare(code, [&] { CpuState c = vectors_at(edge(Plain)); c.gpr.rdx = 16; return c; }(),
                edge(Plain), 0x120);
    }
}

// On the stack window the offsets from RSP tell the alignment.
TEST_F(JitVectorStoreOrderTest, StoresToTheStack) {
    // sub rsp,88h; movups [rsp+20h],xmm6; movdqu [rsp+38h],xmm7; movups [rsp+53h],xmm1
    // movups xmm0,[rsp+20h]; mov rax,[rsp+40h]; add rsp,88h
    const Bytes code{0x48, 0x81, 0xEC, 0x88, 0, 0, 0,          //
                     0x0F, 0x11, 0x74, 0x24, 0x20,             //
                     0xF3, 0x0F, 0x7F, 0x7C, 0x24, 0x38,       //
                     0x0F, 0x11, 0x4C, 0x24, 0x53,             //
                     0x0F, 0x10, 0x44, 0x24, 0x20,             //
                     0x48, 0x8B, 0x44, 0x24, 0x40,             //
                     0x48, 0x81, 0xC4, 0x88, 0, 0, 0};
    // sub rsp,88h; movaps [rsp+20h],xmm6; movups [rsp+30h],xmm7; movups [rsp+48h],xmm8; add rsp,88h
    const Bytes aligned{0x48, 0x81, 0xEC, 0x88, 0, 0, 0,       //
                        0x0F, 0x29, 0x74, 0x24, 0x20,          //
                        0x0F, 0x11, 0x7C, 0x24, 0x30,          //
                        0x44, 0x0F, 0x11, 0x44, 0x24, 0x48,    //
                        0x48, 0x81, 0xC4, 0x88, 0, 0, 0};
    for (Tier tier : kTiers) {
        for (const Bytes& program : {code, aligned}) {
            SCOPED_TRACE(name_of(tier));
            use_tier(tier);
            place(program);
            for (const u64 rsp : {kRsp + 8, kRsp, kRsp + 4, kRsp + 1, kRsp + 8}) {
                if (program == aligned && rsp != kRsp + 8) continue;
                CpuState cpu = vectors_at(kData64 + 0x800);
                cpu.gpr.rsp = rsp;
                compare(program, cpu, kRsp - 0x100, 0x120);
                if (HasFatalFailure()) return;
            }
        }
    }
}

// An image is signed and stays as it was written, so nothing in it may need a
// rewrite.
TEST_F(JitVectorStoreOrderTest, AnImageHoldsNoStoreThatMayBeRewritten) {
    for (const StoreForm& f : kForms) {
        SCOPED_TRACE(f.name);
        const Bytes code = fill_loop(f);
        place(code);
        JitCompiler builder(*m_memory);
        JitCompiler::ImageBlockInput in;
        in.addr = kCode64;
        in.guest_bytes = code;
        ASSERT_TRUE(builder.compile_for_image(decode_at(code, kCode64, kCode64), in.emission));
        EXPECT_EQ(count(in.emission.words, kAddZero), 0u);
        const bool splits = !f.checked && f.op.begin()[0] != 0xC5;
        EXPECT_GE(count(in.emission.words, kReleaseHalf), splits ? 2u : 0u);
    }
}

}  // namespace
