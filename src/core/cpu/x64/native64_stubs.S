// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - x86_64 native backend: guest entry and exit stubs
//
// Three shared, thread-independent stubs. Thread-independent because every
// slot they touch is reached through GS, whose base is the running
// thread's own TEB -- so one copy of this code serves every guest thread.
//
// Offsets MUST match core/cpu/x64/native64_layout.hpp. X64Native64Test
// .LayoutMatchesStubs checks the pairing.
//
// Host libc is unavailable while GS points to a guest TEB.

#define N64_RAX      0x1E00
#define N64_RCX      0x1E08
#define N64_RDX      0x1E10
#define N64_RBX      0x1E18
#define N64_RSP      0x1E20
#define N64_RBP      0x1E28
#define N64_RSI      0x1E30
#define N64_RDI      0x1E38
#define N64_R8       0x1E40
#define N64_R9       0x1E48
#define N64_R10      0x1E50
#define N64_R11      0x1E58
#define N64_R12      0x1E60
#define N64_R13      0x1E68
#define N64_R14      0x1E70
#define N64_R15      0x1E78
#define N64_RIP      0x1E80
#define N64_FLAGS    0x1E88
#define N64_HOSTRSP  0x1E90
#define N64_REASON   0x1E98
#define N64_FXSAVE   0x1C00

#define EXIT_SENTINEL 0
#define EXIT_THUNK    1
#define EXIT_FAULT    2

// Host-owned phase values shared with Native64Phase.
#define PHASE_HOST     0
#define PHASE_BOUNDARY 1
#define PHASE_GUEST    2

// SysV has RSP % 16 == 8 on entry. Allocate 512 aligned FXSAVE bytes,
// then room for the original FS selector and the phase-word pointer.
#define INLINE_HOST_FS    512
#define INLINE_PHASE_WORD 520
#define HOST_GS_BASE      528
#define HOST_GS_SELF      536
#define HOST_RESULT       544
#define INLINE_FRAME_SIZE 552

// XNU machdep_call_table64[3] updates the current thread's user GS base.
#define SET_TSD_BASE 0x03000003
#define EXIT_SETUP_FAILED 3

.text

.globl _native64_enter
.p2align 4
_native64_enter:
    xorq    %rdx, %rdx
    jmp     Lnative64_boundary

// (guest TEB, host GS base, optional phase word)
// Signals are masked before entry. No host C++ can observe the guest's
// selector, direction flag or FP state, including after a Mach fault exit.
.globl _native64_enter_inline
.p2align 4
_native64_enter_inline:
Lnative64_boundary:
    subq    $INLINE_FRAME_SIZE, %rsp
    fxsave64 (%rsp)
    movw    %fs, INLINE_HOST_FS(%rsp)
    movq    %rdx, INLINE_PHASE_WORD(%rsp)
    movq    %rsi, HOST_GS_BASE(%rsp)
    movq    %gs:0, %rax
    movq    %rax, HOST_GS_SELF(%rsp)
    testq   %rdx, %rdx
    jz      Lnative64_switch
    movl    $PHASE_BOUNDARY, (%rdx)
Lnative64_switch:
    movq    %rdi, %r8
    movl    $SET_TSD_BASE, %eax
    syscall
    cmpq    %r8, %gs:0x30
    jne     Lnative64_setup_failed
    xorl    %eax, %eax
    movw    %ax, %fs
    movq    %r8, %rdi
    movq    INLINE_PHASE_WORD(%rsp), %rsi
    callq   Lnative64_enter_frame
    jmp     Lnative64_restore
Lnative64_setup_failed:
    movl    $EXIT_SETUP_FAILED, %eax
Lnative64_restore:
    movq    %rax, HOST_RESULT(%rsp)
    movq    HOST_GS_BASE(%rsp), %rdi
    movl    $SET_TSD_BASE, %eax
    syscall
    movq    HOST_GS_SELF(%rsp), %rax
    cmpq    %rax, %gs:0
    jne     Lnative64_restore_failed
    movw    INLINE_HOST_FS(%rsp), %fs
    cld
    fxrstor64 (%rsp)
    movq    INLINE_PHASE_WORD(%rsp), %r11
    testq   %r11, %r11
    jz      Lnative64_return
    movl    $PHASE_HOST, (%r11)
Lnative64_return:
    movq    HOST_RESULT(%rsp), %rax
    addq    $INLINE_FRAME_SIZE, %rsp
    retq
Lnative64_restore_failed:
    // A C++ return with the wrong GS would corrupt host TLS.
    ud2

// ---------------------------------------------------------------------------
// The shared boundary has installed the guest GS base.
Lnative64_enter_frame:
    // Preserve the host's callee-saved registers on the host stack. The guest
    // owns all sixteen while it runs, so nothing may be left live in one.
    pushq   %rbp
    pushq   %rbx
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15

    movq    %rdi, %r11

    // Park the host stack pointer where every exit path can find it.
    movq    %rsp, N64_HOSTRSP(%r11)
    testq   %rsi, %rsi
    jz      Lnative64_load_guest
    movl    $PHASE_GUEST, (%rsi)

Lnative64_load_guest:
    // Load the guest register file. RAX last: it carries the jump target.
    movq    N64_FLAGS(%r11), %rax
    pushq   %rax
    popfq

    movq    N64_RCX(%r11), %rcx
    movq    N64_RDX(%r11), %rdx
    movq    N64_RBX(%r11), %rbx
    movq    N64_RBP(%r11), %rbp
    movq    N64_RSI(%r11), %rsi
    movq    N64_RDI(%r11), %rdi
    movq    N64_R8(%r11),  %r8
    movq    N64_R9(%r11),  %r9
    movq    N64_R10(%r11), %r10
    movq    N64_R12(%r11), %r12
    movq    N64_R13(%r11), %r13
    movq    N64_R14(%r11), %r14
    movq    N64_R15(%r11), %r15

    // Restore the guest's x87/MMX/SSE file. XMM6-XMM15 are non-volatile in
    // the Win64 ABI, and the host C++ that just ran used them freely.
    fxrstor64 N64_FXSAVE(%r11)

    // Guest RSP last before the jump: after this the host stack is
    // unreachable except through N64_HOSTRSP.
    movq    N64_RSP(%r11), %rsp
    pushq   N64_RIP(%r11)
    movq    N64_RAX(%r11), %rax
    movq    N64_R11(%r11), %r11
    retq

// ---------------------------------------------------------------------------
// _native64_collect -- guest called an imported API.
//
// Reached by the guest-side thunk stub `call *%gs:N64_COLLECT`, so the top of
// the guest stack holds the address just past that stub, which is the slot's
// dispatch gateway and therefore the thunk's identity.
//
// Captures the guest register file and returns to _native64_enter's caller
// with the guest stack exactly as the guest's own `call` left it -- the
// gateway address popped off -- so the shared dispatch path sees precisely
// what the interpreter would have produced.
// ---------------------------------------------------------------------------
.globl _native64_collect
.p2align 4
_native64_collect:
    // Preserve R11 and the guest flags, then load the TEB base.
    pushq   %r11
    pushfq
    movq    %gs:0x30, %r11
    movq    %rax, N64_RAX(%r11)
    movq    8(%rsp), %rax
    movq    %rax, N64_R11(%r11)

    // Publish the flags saved at the boundary.
    popq    %rax
    movq    %rax, N64_FLAGS(%r11)

    // The gateway address the stub's call pushed: the thunk's identity.
    movq    8(%rsp), %rax
    movq    %rax, N64_RIP(%r11)

    // Undo that push, so the guest stack is as the guest's own call left it.
    leaq    16(%rsp), %rax
    movq    %rax, N64_RSP(%r11)

    movq    $EXIT_THUNK, %rax
    movq    %rax, N64_REASON(%r11)

    jmp     _native64_capture_rest

// ---------------------------------------------------------------------------
// _native64_sentinel -- guest returned to the address pushed as its return.
//
// The guest's `ret` already popped the sentinel, so RSP is final as-is.
// ---------------------------------------------------------------------------
.globl _native64_sentinel
.p2align 4
_native64_sentinel:
    pushq   %r11
    pushfq
    movq    %gs:0x30, %r11
    movq    %rax, N64_RAX(%r11)
    movq    8(%rsp), %rax
    movq    %rax, N64_R11(%r11)

    popq    %rax
    movq    %rax, N64_FLAGS(%r11)

    leaq    8(%rsp), %rax
    movq    %rax, N64_RSP(%r11)

    // RIP is meaningless on this path; record the sentinel itself so a stale
    // value from the previous entry can never be mistaken for a live one.
    leaq    _native64_sentinel(%rip), %rax
    movq    %rax, N64_RIP(%r11)

    movq    $EXIT_SENTINEL, %rax
    movq    %rax, N64_REASON(%r11)

    // Explicit jump, NOT fall-through. Falling through to whatever text
    // happens to follow has now broken twice -- once on alignment padding the
    // assembler inserted, once on a stub added between the two. The edge is
    // spelled out so it cannot depend on layout.
    jmp     _native64_capture_rest

// ---------------------------------------------------------------------------
// _native64_process_sentinel -- the return address of a thread's outermost
// frame (the process-return sentinel). Same capture as _native64_sentinel; a
// distinct address so an unwinder can tell the end of a thread's stack from
// a nested host callback boundary. A jmp changes no register or flag.
// ---------------------------------------------------------------------------
.globl _native64_process_sentinel
.p2align 4
_native64_process_sentinel:
    jmp     _native64_sentinel

// ---------------------------------------------------------------------------
// _native64_fault_return -- a faulting guest thread walks back out here.
//
// The Mach bridge has already written the faulting register file and the fault
// detail into the transfer block, so nothing is captured here; this only
// unwinds to the host frame.
//
// The Mach bridge passes the registered TEB in RDI.
.globl _native64_fault_return
.p2align 4
_native64_fault_return:
    movq    %rdi, %r11
    movq    $EXIT_FAULT, N64_REASON(%r11)

    // Reason in RAX for the caller, as the shared tail does.
    movq    $EXIT_FAULT, %rax
    movq    N64_HOSTRSP(%r11), %rsp
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbx
    popq    %rbp
    retq

// ---------------------------------------------------------------------------
// Shared tail: save the registers both exits treat identically, restore the
// host frame, and return into C++.
// ---------------------------------------------------------------------------
.globl _native64_capture_rest
_native64_capture_rest:
    // Capture the guest's FP/SSE file before any host code can touch it.
    fxsave64 N64_FXSAVE(%r11)

    movq    %rcx, N64_RCX(%r11)
    movq    %rdx, N64_RDX(%r11)
    movq    %rbx, N64_RBX(%r11)
    movq    %rbp, N64_RBP(%r11)
    movq    %rsi, N64_RSI(%r11)
    movq    %rdi, N64_RDI(%r11)
    movq    %r8,  N64_R8(%r11)
    movq    %r9,  N64_R9(%r11)
    movq    %r10, N64_R10(%r11)
    movq    %r12, N64_R12(%r11)
    movq    %r13, N64_R13(%r11)
    movq    %r14, N64_R14(%r11)
    movq    %r15, N64_R15(%r11)

    movq    N64_REASON(%r11), %rax

    // Back onto the host stack, then unwind exactly what _native64_enter
    // pushed.
    movq    N64_HOSTRSP(%r11), %rsp
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbx
    popq    %rbp
    retq
