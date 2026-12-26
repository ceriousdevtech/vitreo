// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Cost of the page, alignment and ordering checks around 64-bit guest memory
// accesses: for each shape and tier, the ARM words its hot path takes (from
// the block's entry to a marker behind the shape, less the same count for an
// empty shape) and its time, with one and with eight copies in a self-loop.
// With one copy the processor hides much of a shape behind the loop's own
// latency; with eight the shape itself is the limit.
//
//   vitreo_jit_memory_check_bench [name substring]
//
// Prints: tier, shape, guest instructions, hot words, nanoseconds per pass with
// one copy, nanoseconds per copy with eight.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "core/cpu/decode/decoder.hpp"
#include "core/cpu/jit/block_cache.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/jit_helpers.hpp"
#include "core/cpu/jit/linear_fault.hpp"
#include "core/memory/guest_memory.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using Clock = std::chrono::steady_clock;

namespace {

constexpr GuestAddr kCode = 0x140000000ull;
constexpr GuestAddr kData = 0x180000000ull;
constexpr GuestAddr kStack = 0x190000000ull;
constexpr usize kReservation = usize{8} << 30;

struct Shape {
    const char* name;
    std::vector<u8> code;  // rbx, rsi: data; rsp: stack; r15: loop counter
};

const std::vector<Shape>& shapes() {
    static const std::vector<Shape> s{
        // movaps xmm0,[rbx]
        {"load16 aligned", {0x0F, 0x28, 0x03}},
        // movups xmm0,[rbx]
        {"load16 unaligned form", {0x0F, 0x10, 0x03}},
        // movaps [rsi],xmm0
        {"store16 aligned", {0x0F, 0x29, 0x06}},
        // addps xmm0,[rbx]
        {"addps m128", {0x0F, 0x58, 0x03}},
        // pshufd xmm0,[rbx],1Bh
        {"pshufd m128", {0x66, 0x0F, 0x70, 0x03, 0x1B}},
        // paddd xmm0,[rbx]
        {"paddd m128", {0x66, 0x0F, 0xFE, 0x03}},
        // movaps xmm0,[rbx]; mulps xmm0,[rbx+10h]; addps xmm0,[rbx+20h];
        // minps xmm0,[rbx+30h]; movaps [rsi],xmm0
        {"vector kernel", {0x0F, 0x28, 0x03, 0x0F, 0x59, 0x43, 0x10, 0x0F, 0x58,
                           0x43, 0x20, 0x0F, 0x5D, 0x43, 0x30, 0x0F, 0x29, 0x06}},
        // four of: movups xmmN,[rbx+16N]; then four movups [rsi+16N],xmmN
        {"copy64", {0x0F, 0x10, 0x03, 0x0F, 0x10, 0x4B, 0x10, 0x0F, 0x10, 0x53, 0x20,
                    0x0F, 0x10, 0x5B, 0x30, 0x0F, 0x11, 0x06, 0x0F, 0x11, 0x4E, 0x10,
                    0x0F, 0x11, 0x56, 0x20, 0x0F, 0x11, 0x5E, 0x30}},
        // mov rax,[rbx+8]
        {"one field load", {0x48, 0x8B, 0x43, 0x08}},
        // mov rax,[rbx+8]; mov rcx,[rbx+10h]; mov edx,[rbx+18h]; mov r8,[rbx+20h]
        {"four field loads", {0x48, 0x8B, 0x43, 0x08, 0x48, 0x8B, 0x4B, 0x10,
                              0x8B, 0x53, 0x18, 0x4C, 0x8B, 0x43, 0x20}},
        // mov [rbx+8],rax; mov [rbx+10h],rcx; mov [rbx+18h],edx; mov [rbx+20h],r8
        {"four field stores", {0x48, 0x89, 0x43, 0x08, 0x48, 0x89, 0x4B, 0x10,
                               0x89, 0x53, 0x18, 0x4C, 0x89, 0x43, 0x20}},
        // mov rax,[rsp+20h]; mov rcx,[rsp+28h]; mov rdx,[rsp+30h]
        {"three stack loads", {0x48, 0x8B, 0x44, 0x24, 0x20, 0x48, 0x8B, 0x4C, 0x24,
                               0x28, 0x48, 0x8B, 0x54, 0x24, 0x30}},
        // push rbx,rbp,rsi,rdi; pop rdi,rsi,rbp,rbx
        {"push x4 pop x4", {0x53, 0x55, 0x56, 0x57, 0x5F, 0x5E, 0x5D, 0x5B}},
        // mov [rsp+8],rbx; mov [rsp+10h],rbp; mov [rsp+18h],rsi; push rdi;
        // sub rsp,20h; add rsp,20h; pop rdi; mov rbx,[rsp+8]; mov rbp,[rsp+10h];
        // mov rsi,[rsp+18h]
        {"prologue epilogue",
         {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10,
          0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x20,
          0x48, 0x83, 0xC4, 0x20, 0x5F, 0x48, 0x8B, 0x5C, 0x24, 0x08,
          0x48, 0x8B, 0x6C, 0x24, 0x10, 0x48, 0x8B, 0x74, 0x24, 0x18}},
    };
    return s;
}

BasicBlock decode(const std::vector<u8>& code) {
    BasicBlock b;
    b.start_addr = kCode;
    b.is_64bit = true;
    MemoryByteReader r(code.data(), code.size());
    while (r.remaining() > 0) {
        DecodedInstruction i;
        if (decode_instruction(r, DecodeMode::Mode64, i) != DecodeError::Success) break;
        b.instructions.push_back(i);
    }
    b.byte_length = static_cast<u32>(r.position());
    b.instruction_count = static_cast<u32>(b.instructions.size());
    return b;
}

struct Measured {
    u32 guest = 0;
    int words = -1;  // entry to marker
    double ns = 0;
};

Measured measure(GuestMemory& memory, const Shape& shape, bool ir, u32 copies) {
    JitCompiler::set_ir_tier_threshold_for_test(ir ? 0 : 512);
    std::vector<u8> code;
    for (u32 i = 0; i < copies; ++i) code.insert(code.end(), shape.code.begin(), shape.code.end());
    const std::vector<u8> tail{0x4D, 0x8D, 0xB6, 0x21, 0x03, 0x00, 0x00,  // lea r14,[r14+321h]
                               0x49, 0xFF, 0xCF};                         // dec r15
    code.insert(code.end(), tail.begin(), tail.end());
    code.push_back(0x0F);  // jnz start
    code.push_back(0x85);
    const i32 back = -static_cast<i32>(code.size() + 4);
    const auto* p = reinterpret_cast<const u8*>(&back);
    code.insert(code.end(), p, p + 4);
    if (!memory.write_bytes(kCode, code.data(), code.size())) std::abort();
    BlockCache cache;
    JitCompiler jit(memory);
    jit.set_block_cache(&cache);
    const BasicBlock block = decode(code);
    CompiledBlock* cb = jit.compile(block);
    Measured r;
    if (cb == nullptr || (ir && !jit.ir_emit_active())) return r;
    r.guest = block.instruction_count - 3;
    const auto* w = static_cast<const u32*>(cb->code);
    for (u32 i = 0; i < cb->code_size / 4; ++i) {
        if ((w[i] & 0xFFFFFC00u & ~(31u << 5)) == (0x91000000u | (0x321u << 10))) {
            r.words = static_cast<int>(i);
            break;
        }
    }
    constexpr u64 kPasses = 4000000;
    double best = 1e30;
    for (int round = 0; round < 7; ++round) {
        CpuState cpu;
        cpu.init_long_mode();
        cpu.gpr.set64(static_cast<u8>(RegIndex::RBX), kData + 0x100);
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSI), kData + 0x800);
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), kStack + 0x8800);
        cpu.gpr.set64(15, kPasses);
        const auto t0 = Clock::now();
        while (cpu.gpr.get64(15) != 0) {
            cpu.rip = kCode;
            const JitExecResult e = jit.execute(*cb, cpu);
            if ((e != JitExecResult::Continue && e != JitExecResult::StaleCode) ||
                cpu.pending_raise.active) {
                std::fprintf(stderr, "%s: stopped, result %d\n", shape.name,
                             static_cast<int>(e));
                return r;
            }
        }
        const double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
        best = std::min(best, ns / kPasses);
    }
    r.ns = best / copies;
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    setenv("VITREO_JIT_LINEAR64", "1", 1);
    if (!install_linear_fault_handler()) return 1;
    GuestMemory memory;
    if (!memory.enable_linear_reservation(kReservation) ||
        !memory.enable_linear_hardware_protection() ||
        !register_linear_reservation(memory.linear_base(), kReservation) ||
        !memory.map_region(kCode, 0x4000, MemoryProtection::ReadWrite) ||
        !memory.map_region(kData, 0x4000, MemoryProtection::ReadWrite) ||
        !memory.map_region(kStack, 0x10000, MemoryProtection::ReadWrite)) {
        std::fprintf(stderr, "no linear reservation\n");
        return 1;
    }
    JitCompileMemo::disable_compile_memo();
    std::printf("tier\tshape\tinsns\twords\tns x1\tns x8\n");
    for (const bool ir : {false, true}) {
        const Measured empty = measure(memory, {"empty", {}}, ir, 1);
        std::printf("%s\t(loop alone)\t%u\t%d\t%.3f\t-\n", ir ? "ir" : "t0", empty.guest,
                    empty.words, empty.ns);
        for (const Shape& s : shapes()) {
            if (argc > 1 && std::string(s.name).find(argv[1]) == std::string::npos) continue;
            const Measured r = measure(memory, s, ir, 1);
            const Measured many = measure(memory, s, ir, 8);
            if (r.words < 0) {
                std::printf("%s\t%s\t-\t-\t-\t-\n", ir ? "ir" : "t0", s.name);
                continue;
            }
            std::printf("%s\t%s\t%u\t%d\t%.3f\t%.3f\n", ir ? "ir" : "t0", s.name, r.guest,
                        r.words - empty.words, r.ns, many.ns);
        }
    }
    unregister_linear_reservation(memory.linear_base());
    return 0;
}
