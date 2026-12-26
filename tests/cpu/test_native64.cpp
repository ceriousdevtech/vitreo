// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_native64.cpp
/// @brief Native Win64 guest execution: entry, thunk collection, resume, exit.
///
/// The guest program here is hand-assembled rather than loaded from a PE, for
/// the same reason the compat32 tests do it: this exercises the hardware
/// hand-off, and a PE would drag the loader, the thunk registry and the whole
/// WinAPI layer into a test whose subject is nine instructions.
///
/// What is actually being proved is that guest code runs on the CPU. The
/// arithmetic below is never interpreted -- no Vitreo code reads those opcodes
/// -- so a correct result can only come from the processor having executed
/// them.

#include <gtest/gtest.h>

#include "core/cpu/x64/native64.hpp"
#include "core/cpu/x64/segment_override_rewrite.hpp"
#include "core/cpu/x64/x64_exception_bridge.hpp"
#include "core/cpu/x64/x64_guest_thread.hpp"

#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <vector>

using namespace vitreo;
using namespace vitreo::cpu::x64;

namespace {

TEST(Native64SegmentRewrite, TranslatesOnlyEffectiveFsAndGsPrefixes) {
    // First instruction has two segment prefixes: only the final/effective GS
    // prefix changes. The second is guest FS. The third has no segment prefix.
    std::vector<u8> code = {
        0x64, 0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00,
        0x64, 0x48, 0x8B, 0x00,
        0x48, 0x8B, 0x00,
    };

    EXPECT_EQ(rewrite_segment_overrides(code.data(), code.size()), 2u);
    const std::vector<u8> expected = {
        0x64, 0x64, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00,
        0x3E, 0x48, 0x8B, 0x00,
        0x48, 0x8B, 0x00,
    };
    EXPECT_EQ(code, expected);
}

TEST(Native64SegmentRewrite, LeavesInertPrefixBytesInInlineDataUntouched) {
    // MSVC places switch RVAs inline in .text. This is the byte boundary from
    // a real table that was corrupted when 0x64 (the low byte of an RVA) was
    // decoded as an FS prefix on JNE. Segment prefixes have no effect on a
    // branch and therefore must not be translated.
    std::vector<u8> bytes = {
        0x64, 0x75, 0x11, 0x00, // RVA 0x00117564
        0x6E, 0x75, 0x11, 0x00, // next RVA
    };
    const auto original = bytes;

    EXPECT_EQ(rewrite_segment_overrides(bytes.data(), bytes.size()), 0u);
    EXPECT_EQ(bytes, original);
}

TEST(Native64SegmentRewrite, RangeFormLeavesDataOutsideFunctionsUntouched) {
    // The bytes 0x65 0x20 0x66 0x6F are the ASCII "e fo" of a literal that
    // real .text sections carry, and they decode as
    // `and byte ptr gs:[rsi + 0x6f], ah` -- a segment-prefixed MEMORY operand,
    // so the inert-prefix guard does not save them. A linear sweep rewrites
    // that 0x65 and silently corrupts the literal; steamclient64.dll alone has
    // 219 such sites. Confining the rewrite to .pdata function ranges is what
    // makes the difference.
    const std::vector<u8> original = {
        0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00,  // mov rax,gs:[0x58]
        0xC3,                                                  // ret
        0x65, 0x20, 0x66, 0x6F,                                // literal "e fo"
    };

    std::vector<u8> swept = original;
    EXPECT_EQ(rewrite_segment_overrides(swept.data(), swept.size()), 2u);
    EXPECT_EQ(swept[10], 0x64) << "the linear sweep corrupts the literal";

    std::vector<u8> guided = original;
    const CodeRange function{0, 10};
    EXPECT_EQ(rewrite_segment_overrides_ranges(guided.data(), guided.size(),
                                               &function, 1),
              1u);
    EXPECT_EQ(guided[0], 0x64) << "the real instruction is still translated";
    EXPECT_EQ(guided[10], 0x65) << "the literal is left alone";
}

TEST(Native64SegmentRewrite, RangeFormResyncsPastBytesTheDecoderRejects) {
    // Every byte inside a .pdata function range is code, so a byte this
    // decoder does not know must not cost the rest of the function. It cost
    // SDL3.dll exactly that: two leaf functions reading `gs:[0x30]` stayed
    // untranslated, read a null TEB, and spun in a fault storm.
    std::vector<u8> bytes = {
        0xC3,                                                  // ret
        0x06,                                                  // invalid in 64-bit mode
        0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00,  // mov rax,gs:[0x58]
    };
    const CodeRange function{0, bytes.size()};

    EXPECT_EQ(rewrite_segment_overrides_ranges(bytes.data(), bytes.size(),
                                               &function, 1),
              1u);
    EXPECT_EQ(bytes[2], 0x64);
}

TEST(Native64SegmentRewrite, GapSweepTakesTebReadsAndLeavesLiteralsAlone) {
    // Between the functions .pdata names sit both literals and the leaf
    // functions the ABI lets it omit. The gap pass accepts only the shape a
    // TEB access has -- no base, no index, small displacement -- which is
    // every real one measured across Steam's modules and none of the junk.
    std::vector<u8> bytes = {
        0xC3,                                                  // ret: the named function
        0xCC, 0xCC,                                            // padding
        0x65, 0x48, 0x8B, 0x04, 0x25, 0x30, 0x00, 0x00, 0x00,  // mov rax,gs:[0x30]
        0x65, 0x20, 0x66, 0x6F,                                // literal "e fo"
        0x65, 0x2A, 0x3E,                                      // literal: sub bh,gs:[rsi]
    };
    const CodeRange function{0, 1};

    EXPECT_EQ(rewrite_segment_overrides_ranges(bytes.data(), bytes.size(),
                                               &function, 1),
              1u);
    EXPECT_EQ(bytes[3], 0x64) << "the leaf function's TEB read is translated";
    EXPECT_EQ(bytes[12], 0x65) << "a literal with a base register is not";
    EXPECT_EQ(bytes[16], 0x65) << "nor is one that indexes off a register";
}

TEST(Native64SegmentRewrite, OverlappingRangesTranslateEachSiteOnlyOnce) {
    // .pdata carries several entries for one function (chained unwind
    // fragments), so the same bytes are seeded more than once. Translating a
    // site twice reads the host FS byte the first pass wrote (0x64) as a
    // guest FS access and turns it into DS, whose base is zero -- steam.exe
    // faulted reading absolute 0x58 that way.
    std::vector<u8> bytes = {
        0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00,  // mov rax,gs:[0x58]
        0xC3,
    };
    const CodeRange ranges[2] = {{0, bytes.size()}, {0, bytes.size()}};

    EXPECT_EQ(rewrite_segment_overrides_ranges(bytes.data(), bytes.size(),
                                               ranges, 2),
              1u);
    EXPECT_EQ(bytes[0], 0x64);
}

TEST(Native64ThunkStub, GuardDispatchTailJumpsThroughRax) {
    std::vector<u8> stub(thunk_stub_size(), 0xCC);

    emit_guard_dispatch_stub(stub.data());

    const std::vector<u8> expected = {
        0xFF, 0xE0,
        0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
    };
    EXPECT_EQ(stub, expected);
}

constexpr u64 kTebAddr    = 0x30000000ULL;  // must be < 4GB: descriptor base
constexpr u64 kCodeAddr   = 0x40000000ULL;
constexpr u64 kStackAddr  = 0x41000000ULL;
constexpr u64 kStackSize  = 0x10000ULL;
constexpr u64 kThunkSlot  = kCodeAddr + 0x100;
/// ThunkRegistry treats slot_base + STUB_SIZE as the dispatch gateway, and
/// that is the address the stub's own call pushes.
constexpr u64 kThunkGateway = kThunkSlot + 8;

constexpr u64 kMarkerRax = 0x1111;
constexpr u64 kMarkerRcx = 0x2222;
/// Value the host injects as the thunk's return, to prove the guest resumes
/// with what the host put there rather than with what it had before.
constexpr u64 kInjectedRax = 0x5555000;

void* map_fixed(u64 addr, u64 size, int prot) {
    void* p = mmap(reinterpret_cast<void*>(addr), size, prot,
                   MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

/// mov rax, 0x1111 / mov rcx, 0x2222 / call <slot> / add rax,1 / ret
///
/// The `ret` returns to whatever the host pushed as the guest's return
/// address, which is the sentinel stub.
void assemble_guest(u8* code) {
    usize n = 0;
    auto emit = [&](std::initializer_list<u8> bytes) {
        for (const u8 b : bytes) code[n++] = b;
    };
    emit({0x48, 0xC7, 0xC0, 0x11, 0x11, 0x00, 0x00});  // mov rax, 0x1111
    emit({0x48, 0xC7, 0xC1, 0x22, 0x22, 0x00, 0x00});  // mov rcx, 0x2222

    // call rel32 -> kThunkSlot, relative to the next instruction
    const usize call_at = n;
    emit({0xE8, 0, 0, 0, 0});
    const i32 rel = static_cast<i32>(
        static_cast<i64>(kThunkSlot) -
        static_cast<i64>(kCodeAddr + call_at + 5));
    std::memcpy(code + call_at + 1, &rel, sizeof(rel));

    emit({0x48, 0x83, 0xC0, 0x01});                    // add rax, 1
    emit({0xC3});                                      // ret

    // The thunk slot itself, exactly as ThunkRegistry would fill it.
    emit_thunk_stub(code + 0x100);
}

/// Shared between the guest thread and the test.
struct Ctl {
    volatile u64 entries{0};
    volatile u64 last_reason{0};
    volatile bool stop{false};
    u64 max_iters{8};
};

/// Guest-side driver. LIBC-FREE.
void guest_body(GuestHostHop& hop, void* user) {
    auto* ctl = static_cast<Ctl*>(user);
    const u64 host_gs = current_gs_base();
    for (u64 i = 0; i < ctl->max_iters && !ctl->stop; ++i) {
        const Native64Exit why = enter(kTebAddr, host_gs);
        ctl->entries = i + 1;
        ctl->last_reason = static_cast<u64>(why);
        hop.guest_request();   // host inspects and edits the transfer block
    }
}

} // namespace

class Native64Test : public ::testing::Test {
protected:
    void SetUp() override {
        teb_ = static_cast<u8*>(
            map_fixed(kTebAddr, kN64RequiredTebSize, PROT_READ | PROT_WRITE));
        ASSERT_NE(teb_, nullptr) << "no TEB mapping below 4GB";
        // NT_TIB.Self, which the guest probes through GS.
        std::memcpy(teb_ + 0x30, &kTebAddr, sizeof(kTebAddr));

        code_ = static_cast<u8*>(map_fixed(kCodeAddr, 0x1000,
                                           PROT_READ | PROT_WRITE));
        ASSERT_NE(code_, nullptr);
        assemble_guest(code_);
        ASSERT_EQ(mprotect(code_, 0x1000, PROT_READ | PROT_EXEC), 0);

        stack_ = static_cast<u8*>(
            map_fixed(kStackAddr, kStackSize, PROT_READ | PROT_WRITE));
        ASSERT_NE(stack_, nullptr);

        publish_gs_hooks(teb_);
        xfer_ = Native64Transfer::at(teb_);
    }

    void TearDown() override {
        if (teb_ != nullptr)   munmap(teb_, kN64RequiredTebSize);
        if (code_ != nullptr)  munmap(code_, 0x1000);
        if (stack_ != nullptr) munmap(stack_, kStackSize);
    }

    /// Guest stack primed with the sentinel as the outermost return address.
    u64 prime_stack() {
        const u64 top = kStackAddr + kStackSize - 64;
        const u64 sp = top - 8;
        const u64 sentinel = sentinel_return_address();
        std::memcpy(stack_ + (sp - kStackAddr), &sentinel, sizeof(sentinel));
        return sp;
    }

    u8* teb_{nullptr};
    u8* code_{nullptr};
    u8* stack_{nullptr};
    Native64Transfer* xfer_{nullptr};
};

TEST_F(Native64Test, InlineBoundaryPreservesHostAndRoutesOnlyGuestFaults) {
    ASSERT_EQ(mprotect(code_, 0x1000, PROT_READ | PROT_WRITE), 0);
    const u8 dirty_return[] = {
        0xD9, 0x39,                    // fnstcw [rcx]
        0x0F, 0xAE, 0x59, 0x04,        // stmxcsr [rcx+4]
        0xD9, 0x69, 0x08,              // fldcw [rcx+8]
        0x0F, 0xAE, 0x51, 0x0C,        // ldmxcsr [rcx+12]
        0xFD,                          // std
        0xC3,                          // ret
    };
    const u8 fault[] = {0xFD, 0x0F, 0x0B};  // std; ud2
    constexpr u64 kFaultOffset = 0x80;
    std::memcpy(code_, dirty_return, sizeof(dirty_return));
    std::memcpy(code_ + kFaultOffset, fault, sizeof(fault));
    ASSERT_EQ(mprotect(code_, 0x1000, PROT_READ | PROT_EXEC), 0);

    // A child contains both the guest fault and a genuine idle host fault.
    const pid_t child = fork();
    ASSERT_NE(child, -1);
    if (child == 0) {
        alarm(5);
        const u64 host_gs = current_gs_base();
        if (host_gs == 0 || host_gs == kTebAddr) _exit(20);
        Native64PhaseWord phase{Native64Phase::Host};
        const u32 port =
            X64ExceptionBridge::register_inline_native64_thread(kTebAddr, phase);
        if (port == 0) _exit(21);

        u16 host_cw = 0;
        u32 host_mxcsr = 0;
        u16 host_fs = 0;
        __asm__ volatile("fnstcw %0; stmxcsr %1; movw %%fs, %2"
                         : "=m"(host_cw), "=m"(host_mxcsr), "=r"(host_fs));
        constexpr u16 kDirtyCw = 0x0B7F;
        constexpr u32 kDirtyMxcsr = 0x3F80;
        std::memcpy(stack_ + 8, &kDirtyCw, sizeof(kDirtyCw));
        std::memcpy(stack_ + 12, &kDirtyMxcsr, sizeof(kDirtyMxcsr));
        // This nondefault host mask must survive both inline returns.
        sigset_t blocked;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGUSR2);
        if (pthread_sigmask(SIG_SETMASK, &blocked, nullptr) != 0) _exit(22);
        const auto check_return = [&](const char* name, Native64Exit actual,
                                      Native64Exit expected) {
            u16 cw;
            u32 mxcsr;
            u16 selector;
            u64 flags;
            // PUSHFQ must write below the compiler's 128-byte SysV red zone.
            // LEA adjusts the stack without changing the flags under test.
            __asm__ volatile("leaq -128(%%rsp), %%rsp; pushfq; popq %0; "
                             "leaq 128(%%rsp), %%rsp; cld"
                             : "=r"(flags) : : "cc", "memory");
            __asm__ volatile("fnstcw %0; stmxcsr %1; movw %%fs, %2"
                             : "=m"(cw), "=m"(mxcsr), "=r"(selector));
            const u64 gs = current_gs_base();
            if (gs != host_gs) return false;
            sigset_t current{};
            const int mask_error = pthread_sigmask(SIG_SETMASK, nullptr, &current);
            const auto current_phase = phase.load(std::memory_order_acquire);
            constexpr u64 kDirectionFlag = 1u << 10;
            const auto df = static_cast<unsigned>((flags & kDirectionFlag) != 0);
            std::fprintf(stderr,
                         "[inline-test] %s reason=%u/%u fs=%04x/%04x "
                         "cw=%04x/%04x mxcsr=%08x/%08x df=%u phase=%u "
                         "mask=%08x/%08x mask_error=%d guest_flags=%llx "
                         "guest_rip=%llx guest_status=%08x\n",
                         name, static_cast<unsigned>(actual), static_cast<unsigned>(expected),
                         selector, host_fs, cw, host_cw, mxcsr, host_mxcsr, df,
                         static_cast<unsigned>(current_phase), current, blocked, mask_error,
                         static_cast<unsigned long long>(xfer_->flags),
                         static_cast<unsigned long long>(xfer_->rip),
                         static_cast<unsigned>(xfer_->fault_status));
            return actual == expected && selector == host_fs && cw == host_cw &&
                   mxcsr == host_mxcsr && df == 0 &&
                   current_phase == Native64Phase::Host && mask_error == 0 &&
                   current == blocked && (xfer_->flags & kDirectionFlag) != 0;
        };

        xfer_->rip = kCodeAddr;
        xfer_->rsp = prime_stack();
        xfer_->rcx = kStackAddr;
        xfer_->flags = 0x202;
        if (!check_return("sentinel", enter_inline(kTebAddr, host_gs, phase),
                          Native64Exit::ReturnedToSentinel)) _exit(23);
        u16 guest_cw;
        u32 guest_mxcsr;
        std::memcpy(&guest_cw, stack_, sizeof(guest_cw));
        std::memcpy(&guest_mxcsr, stack_ + 4, sizeof(guest_mxcsr));
        if (guest_cw != 0x027F || guest_mxcsr != 0x1F80) _exit(24);

        xfer_->rip = kCodeAddr + kFaultOffset;
        xfer_->rsp = prime_stack();
        xfer_->flags = 0x202;
        if (!check_return("guest-fault", enter_inline(kTebAddr, host_gs, phase),
                          Native64Exit::Fault) ||
            xfer_->rip != kCodeAddr + kFaultOffset + 1 ||
            xfer_->fault_status != 0xC000001Du) _exit(25);

        struct sigaction action{};
        action.sa_handler = [](int sig) { _exit(sig == SIGILL ? 0 : 26); };
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGILL, &action, nullptr) != 0) _exit(27);
        // Use an anonymous executable mapping outside Vitreo's Mach-O text.
        // Phase, rather than the main image's text range, must reject it.
        reinterpret_cast<void (*)()>(code_ + kFaultOffset + 1)();
        _exit(28);
    }
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status)) << "wait status " << status;
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

/// The full round trip: guest executes, calls an import, the host services it
/// and injects a return value, the guest resumes and exits through the
/// sentinel.
TEST_F(Native64Test, GuestRunsNativelyThroughThunkAndSentinel) {
    const u64 initial_sp = prime_stack();

    std::memset(xfer_, 0, sizeof(*xfer_));
    publish_gs_hooks(teb_);
    xfer_->rip = kCodeAddr;
    xfer_->rsp = initial_sp;
    xfer_->flags = 0x202;

    Ctl ctl{};
    GuestTebThread thread;
    ASSERT_TRUE(thread.start(kTebAddr, &guest_body, &ctl).is_ok());

    std::vector<u64> reasons;
    std::vector<u64> thunk_gateways;
    u64 rax_at_thunk = 0;
    u64 rcx_at_thunk = 0;
    u64 guest_return_addr = 0;

    const bool clean = thread.serve([&] {
        const auto why = static_cast<Native64Exit>(xfer_->reason);
        reasons.push_back(xfer_->reason);

        if (why == Native64Exit::ThunkCall) {
            thunk_gateways.push_back(xfer_->rip);
            rax_at_thunk = xfer_->rax;
            rcx_at_thunk = xfer_->rcx;

            // The guest stack is as the guest's own `call` left it: its return
            // address on top. Consume it exactly as the shared dispatch path
            // does, and hand back a result in RAX.
            std::memcpy(&guest_return_addr,
                        stack_ + (xfer_->rsp - kStackAddr),
                        sizeof(guest_return_addr));
            xfer_->rip = guest_return_addr;
            xfer_->rsp += 8;
            xfer_->rax = kInjectedRax;
        } else {
            ctl.stop = true;
        }
    }, /*timeout_ns=*/5'000'000'000ULL);

    ASSERT_TRUE(clean) << "guest thread wedged";

    ASSERT_EQ(reasons.size(), 2u) << "expected one thunk call then the sentinel";
    EXPECT_EQ(reasons[0], static_cast<u64>(Native64Exit::ThunkCall));
    EXPECT_EQ(reasons[1], static_cast<u64>(Native64Exit::ReturnedToSentinel));

    // Registers the guest set with instructions no Vitreo code ever read.
    EXPECT_EQ(rax_at_thunk, kMarkerRax);
    EXPECT_EQ(rcx_at_thunk, kMarkerRcx);

    // The collector identified the slot from the return address its own call
    // pushed, with no register spent on carrying it.
    ASSERT_EQ(thunk_gateways.size(), 1u);
    EXPECT_EQ(thunk_gateways[0], kThunkGateway);

    // The guest resumed at its own instruction after the call...
    EXPECT_EQ(guest_return_addr, kCodeAddr + 19);
    // ...and ran `add rax, 1` on the value the host injected.
    EXPECT_EQ(xfer_->rax, kInjectedRax + 1);

    // Stack discipline: the sentinel's `ret` consumed exactly the one return
    // address that was primed, leaving nothing behind.
    EXPECT_EQ(xfer_->rsp, initial_sp + 8);

    // The TEB holds the transfer block, and TearDown unmaps it.
    EXPECT_TRUE(thread.wait_until_exited());
}

TEST_F(Native64Test, GuestUsesGsForTebAndZeroBasedFs) {
    // Use GS with a register offset. A displacement-only TEB read would
    // also work on a backend that rewrote only the common access pattern.
    const u8 segment_reads[] = {
        0x65, 0x48, 0x8B, 0x01,  // mov rax, gs:[rcx]
        0x64, 0x48, 0x8B, 0x1A,  // mov rbx, fs:[rdx]
        0xC3,                    // ret
    };
    ASSERT_EQ(mprotect(code_, 0x1000, PROT_READ | PROT_WRITE), 0);
    std::memcpy(code_, segment_reads, sizeof(segment_reads));
    ASSERT_EQ(mprotect(code_, 0x1000, PROT_READ | PROT_EXEC), 0);

    constexpr u64 kStackMarker = 0x123456789abcdef0;
    std::memcpy(stack_, &kStackMarker, sizeof(kStackMarker));

    std::memset(xfer_, 0, sizeof(*xfer_));
    publish_gs_hooks(teb_);
    xfer_->rip = kCodeAddr;
    xfer_->rsp = prime_stack();
    xfer_->rcx = 0x30;  // NT_TIB.Self
    xfer_->rdx = kStackAddr;
    xfer_->flags = 0x202;

    Ctl ctl{};
    GuestTebThread thread;
    ASSERT_TRUE(thread.start(kTebAddr, &guest_body, &ctl).is_ok());

    ASSERT_TRUE(thread.serve([&] { ctl.stop = true; }, 5'000'000'000ULL));
    ASSERT_TRUE(thread.wait_until_exited());
    EXPECT_EQ(xfer_->reason, static_cast<u64>(Native64Exit::ReturnedToSentinel));
    EXPECT_EQ(xfer_->rax, kTebAddr);
    EXPECT_EQ(xfer_->rbx, kStackMarker);
}

/// The stub is exactly ThunkRegistry::STUB_SIZE and encodes the offset the
/// assembler stubs read. A mismatch here would send the first import call to
/// a wild address.
TEST_F(Native64Test, ThunkStubEncodingMatchesTheLayout) {
    u8 stub[16]{};
    emit_thunk_stub(stub);

    EXPECT_EQ(thunk_stub_size(), 8u);
    EXPECT_EQ(stub[0], 0x65);  // GS segment prefix
    EXPECT_EQ(stub[1], 0xFF);  // CALL r/m64
    EXPECT_EQ(stub[2], 0x14);  // mod=00 reg=/2 rm=SIB
    EXPECT_EQ(stub[3], 0x25);  // SIB: disp32, no base, no index

    u32 disp = 0;
    std::memcpy(&disp, stub + 4, sizeof(disp));
    EXPECT_EQ(disp, static_cast<u32>(kN64Collect));
    EXPECT_EQ(stub[8], 0u) << "stub wrote past ThunkRegistry::STUB_SIZE";
}

/// publish_gs_hooks writes the two addresses the guest-side stubs read; an
/// unpublished TEB would call through zero on the first import.
TEST_F(Native64Test, LayoutMatchesStubs) {
    std::memset(xfer_, 0, sizeof(*xfer_));
    publish_gs_hooks(teb_);

    u64 collect = 0;
    u64 sentinel = 0;
    std::memcpy(&collect, teb_ + kN64Collect, sizeof(collect));
    std::memcpy(&sentinel, teb_ + kN64Sentinel, sizeof(sentinel));

    EXPECT_EQ(collect, collect_address());
    EXPECT_EQ(sentinel, sentinel_return_address());
    EXPECT_NE(collect, 0u);
    EXPECT_NE(sentinel, 0u);
    EXPECT_NE(collect, sentinel);
}

// ---------------------------------------------------------------------------
// Guest-side API stubs: GetCurrentThreadId and the uncontended exclusive SRW
// lock operations run natively in the guest thread. Each test calls the stub
// from real guest code and checks the result against srw_word's in-word
// protocol (EXCL bit 0, WAITERS bit 1, owner tid from bit 2), and that every
// case the host must decide reaches the collector exactly as the slot's own
// call would have: gateway = slot + 8, arguments untouched.
// ---------------------------------------------------------------------------

namespace {

constexpr u64 kStubBodyAddr = kCodeAddr + 0x800;
constexpr u32 kGuestTid = 0x1234;

struct StubCall {
    u64 rax = 0;
    unsigned thunk_calls = 0;
    u64 thunk_gateway = 0;
    u64 thunk_rcx = 0;
    bool clean = false;
};

class Native64StubTest : public Native64Test {
protected:
    enum class Kind { ThreadId, TryAcquire, Release };

    /// mov rcx, <arg> / call <slot> / ret, with the slot holding the stub.
    void assemble(Kind kind, u64 arg) {
        ASSERT_EQ(mprotect(code_, 0x1000, PROT_READ | PROT_WRITE), 0);
        std::memset(code_, 0xCC, 0x1000);
        usize n = 0;
        auto emit = [&](std::initializer_list<u8> bytes) {
            for (const u8 b : bytes) code_[n++] = b;
        };
        emit({0x48, 0xB9});                              // mov rcx, imm64
        std::memcpy(code_ + n, &arg, 8); n += 8;
        const usize call_at = n;
        emit({0xE8, 0, 0, 0, 0});                        // call kThunkSlot
        const i32 rel = static_cast<i32>(static_cast<i64>(kThunkSlot) -
                                         static_cast<i64>(kCodeAddr + call_at + 5));
        std::memcpy(code_ + call_at + 1, &rel, sizeof(rel));
        emit({0xC3});                                    // ret
        u8* slot = code_ + (kThunkSlot - kCodeAddr);
        u8* body = code_ + (kStubBodyAddr - kCodeAddr);
        switch (kind) {
        case Kind::ThreadId:
            emit_get_current_thread_id_stub(slot);
            break;
        case Kind::TryAcquire:
            ASSERT_LE(emit_srw_try_acquire_exclusive_body(body, kThunkGateway,
                                                          &recursion_), kN64SrwBodyMax);
            emit_absolute_jump(slot, kStubBodyAddr);
            break;
        case Kind::Release:
            ASSERT_LE(emit_srw_release_exclusive_body(body, kThunkGateway,
                                                      &recursion_), kN64SrwBodyMax);
            emit_absolute_jump(slot, kStubBodyAddr);
            break;
        }
        ASSERT_EQ(mprotect(code_, 0x1000, PROT_READ | PROT_EXEC), 0);
    }

    StubCall run(Kind kind, u64 arg) {
        assemble(kind, arg);
        StubCall out;
        const u32 tid = kGuestTid;
        std::memset(teb_ + kTebClientIdThread, 0, 8);
        std::memcpy(teb_ + kTebClientIdThread, &tid, sizeof(tid));
        const u64 initial_sp = prime_stack();
        std::memset(xfer_, 0, sizeof(*xfer_));
        publish_gs_hooks(teb_);
        xfer_->rip = kCodeAddr;
        xfer_->rsp = initial_sp;
        xfer_->flags = 0x202;
        Ctl ctl{};
        GuestTebThread thread;
        if (!thread.start(kTebAddr, &guest_body, &ctl).is_ok()) return out;
        out.clean = thread.serve([&] {
            const auto why = static_cast<Native64Exit>(xfer_->reason);
            if (why == Native64Exit::ThunkCall) {
                ++out.thunk_calls;
                out.thunk_gateway = xfer_->rip;
                out.thunk_rcx = xfer_->rcx;
                u64 ret = 0;
                std::memcpy(&ret, stack_ + (xfer_->rsp - kStackAddr), sizeof(ret));
                xfer_->rip = ret;
                xfer_->rsp += 8;
                xfer_->rax = kInjectedRax;
            } else {
                ctl.stop = true;
            }
        }, 5'000'000'000ULL);
        out.rax = xfer_->rax;
        (void)thread.wait_until_exited();
        return out;
    }

    static u64 owned(u64 waiters = 0) {
        return 1u | (static_cast<u64>(kGuestTid) << 2) | waiters;
    }

    alignas(8) u64 lock_word_[2]{};
    u64 recursion_ = 0;
    u64 lock_addr() const { return reinterpret_cast<u64>(&lock_word_[0]); }
};

TEST_F(Native64StubTest, GetCurrentThreadIdReadsTebClientIdThread) {
    const StubCall c = run(Kind::ThreadId, 0);
    ASSERT_TRUE(c.clean);
    EXPECT_EQ(c.thunk_calls, 0u);
    EXPECT_EQ(c.rax, kGuestTid);
}

TEST_F(Native64StubTest, TryAcquireTakesAFreeWordWithOwnerTid) {
    lock_word_[0] = 0;
    const StubCall c = run(Kind::TryAcquire, lock_addr());
    ASSERT_TRUE(c.clean);
    EXPECT_EQ(c.thunk_calls, 0u);
    EXPECT_EQ(c.rax, 1u);
    EXPECT_EQ(lock_word_[0], owned());
}

TEST_F(Native64StubTest, TryAcquireKeepsTheWaitersBit) {
    lock_word_[0] = 2;   // free, but a waiter may be parked
    const StubCall c = run(Kind::TryAcquire, lock_addr());
    ASSERT_TRUE(c.clean);
    EXPECT_EQ(c.thunk_calls, 0u);
    EXPECT_EQ(c.rax, 1u);
    EXPECT_EQ(lock_word_[0], owned(2));
}

TEST_F(Native64StubTest, TryAcquireFailsOnAHeldWordWithoutTheHost) {
    for (const u64 held : {owned(), owned(2), u64{1} << 2 /* one shared holder */,
                           (u64{3} << 2) | 2}) {
        lock_word_[0] = held;
        const StubCall c = run(Kind::TryAcquire, lock_addr());
        ASSERT_TRUE(c.clean);
        EXPECT_EQ(c.thunk_calls, 0u) << std::hex << held;
        EXPECT_EQ(c.rax, 0u) << std::hex << held;
        EXPECT_EQ(lock_word_[0], held) << "a failed try must not change the word";
    }
}

TEST_F(Native64StubTest, TryAcquireDefersToTheHostForUnusualCases) {
    // Misaligned pointer, null pointer, and a live recursion entry.
    const u64 misaligned = lock_addr() + 4;
    for (const u64 arg : {misaligned, u64{0}}) {
        const StubCall c = run(Kind::TryAcquire, arg);
        ASSERT_TRUE(c.clean);
        EXPECT_EQ(c.thunk_calls, 1u);
        EXPECT_EQ(c.thunk_gateway, kThunkGateway);
        EXPECT_EQ(c.thunk_rcx, arg);
        EXPECT_EQ(c.rax, kInjectedRax);
    }
    recursion_ = 1;
    lock_word_[0] = 0;
    const StubCall c = run(Kind::TryAcquire, lock_addr());
    ASSERT_TRUE(c.clean);
    EXPECT_EQ(c.thunk_calls, 1u);
    EXPECT_EQ(c.thunk_gateway, kThunkGateway);
    EXPECT_EQ(lock_word_[0], 0u) << "the host, not the stub, decides";
}

TEST_F(Native64StubTest, ReleaseClearsAnOwnedUncontendedWord) {
    lock_word_[0] = owned();
    const StubCall c = run(Kind::Release, lock_addr());
    ASSERT_TRUE(c.clean);
    EXPECT_EQ(c.thunk_calls, 0u);
    EXPECT_EQ(lock_word_[0], 0u);
}

TEST_F(Native64StubTest, ReleaseDefersWaitersUnheldForeignAndRecursionToTheHost) {
    const u64 foreign = 1u | (u64{0x999} << 2);
    for (const u64 word : {owned(2), u64{0}, u64{1} << 2, foreign}) {
        lock_word_[0] = word;
        const StubCall c = run(Kind::Release, lock_addr());
        ASSERT_TRUE(c.clean);
        EXPECT_EQ(c.thunk_calls, 1u) << std::hex << word;
        EXPECT_EQ(c.thunk_gateway, kThunkGateway);
        EXPECT_EQ(c.thunk_rcx, lock_addr());
        EXPECT_EQ(lock_word_[0], word) << "only the host changes this word";
    }
    recursion_ = 1;
    lock_word_[0] = owned();
    const StubCall c = run(Kind::Release, lock_addr());
    ASSERT_TRUE(c.clean);
    EXPECT_EQ(c.thunk_calls, 1u);
    EXPECT_EQ(lock_word_[0], owned());
}

TEST_F(Native64StubTest, StubsFitTheirSlotsAndBudget) {
    std::vector<u8> buf(kN64SrwBodyMax + 64, 0xCC);
    EXPECT_LE(emit_srw_try_acquire_exclusive_body(buf.data(), 0x1000, &recursion_),
              kN64SrwBodyMax);
    EXPECT_LE(emit_srw_release_exclusive_body(buf.data(), 0x1000, &recursion_),
              kN64SrwBodyMax);
    std::vector<u8> slot(16, 0xCC);
    emit_absolute_jump(slot.data(), 0x1122334455667788ULL);
    EXPECT_EQ(slot[14], 0xCC) << "the absolute jump fits a 16-byte slot";
}

} // namespace
