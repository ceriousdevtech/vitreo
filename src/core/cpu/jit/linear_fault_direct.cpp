// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file linear_fault_direct.cpp
/// @brief What becomes of a direct access (direct_access.hpp) that the
/// hardware refused.
///
/// The fault handler recognizes the access by its word and sends the thread
/// here, out of signal context. The access has done nothing. Its site gets a
/// CHECKED VARIANT, built from the word alone, and the word becomes a branch
/// to it; the thread goes on in the variant, as every later execution of the
/// site does. The variant
///
///   * looks the page up in the check map and the sub-page map, as a checked
///     access does, and does the access through the view, or through the host
///     view on a page of mixed protection and below the view;
///   * does a scalar access that crosses 16 bytes with a fence;
///   * leaves everything else to a call, vitreo_jit_direct_slow: a page with
///     translated code or a write watch, an access across two pages, an
///     address no memory lies at. The call goes through GuestMemory, so it has
///     every effect and every exception of the access.
///
/// A variant changes no register but the access's own result and X30, which
/// holds nothing inside a block, and no flag. Each access it makes stands
/// behind a branch never taken (direct_variant_locator) that names the call:
/// if memory changed under it and the access is refused, the call makes it.

#include "direct_access.hpp"
#include "jit_code_arena.hpp"
#include "jit_context.hpp"
#include "jit_helpers.hpp"
#include "linear_fault.hpp"
#include "linear_fault_internal.hpp"
#include "stencils.hpp"

#include "core/cpu/jit/core_jit_switches.hpp"
#include "core/cpu/jit/ir/jit_ir.hpp"
#include "core/cpu/state/cpu_state.hpp"

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <unistd.h>

namespace vitreo::cpu::jit {

extern "C" u64 jit_ir_atomic_rmw(CpuState* cpu, GuestMemory* mem, u64 addr,
                                 u64 source, u64 expected, u32 form);

namespace {

constexpr u32 kDmbIsh = 0xD5033BBFu;
constexpr u32 kNop = 0xD503201Fu;

std::atomic<u64> g_direct_patches{0};
std::atomic<u64> g_direct_unplaced{0};
std::atomic<u64> g_direct_refusals{0};
std::atomic<u64> g_direct_instructions{0};
std::atomic<bool> g_direct_given_up{false};

// One refusal for this many translated instructions is too many. Measured:
// a browser's processes stay at one for 25 to 50; a game that runs far faster
// with direct accesses starts out the same (2048 in 77,000 instructions) and
// is at one for 370 by its 8192nd. So the start says nothing.
constexpr u64 kInstructionsPerRefusal = 64;
constexpr u64 kRefusalsToJudge = 16384;

// The file remember_direct_refusals_in names; written once, before any
// translation.
char g_refusal_memo[1024];

void write_refusal_memo() noexcept {
    if (g_refusal_memo[0] == '\0') return;
    const int fd = ::open(g_refusal_memo, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0) ::close(fd);
}

// An access of @p a at @p ea was refused. One that crosses 16 bytes does not
// count: the checked form makes the same access, and is refused there too.
void judge_direct_access(const DirectAccess& a, u64 ea) {
    if (a.width <= 8 && ((ea ^ (ea + a.width - 1)) >> 4) != 0) return;
    const u64 refused = g_direct_refusals.fetch_add(1, std::memory_order_relaxed) + 1;
    if (refused < kRefusalsToJudge || (refused & 255u) != 0 ||
        g_direct_given_up.load(std::memory_order_relaxed)) {
        return;
    }
    const u64 instructions = g_direct_instructions.load(std::memory_order_relaxed);
    if (instructions / kInstructionsPerRefusal >= refused) return;
    g_direct_given_up.store(true, std::memory_order_release);
    write_refusal_memo();
    std::fprintf(stderr,
                 "[jit-view] pid %d: %llu accesses refused in %llu instructions; "
                 "new translations check their accesses\n",
                 static_cast<int>(getpid()), static_cast<unsigned long long>(refused),
                 static_cast<unsigned long long>(instructions));
}

// One variant at a time: a rival for the same site finds the branch.
std::mutex& direct_mutex() {
    static auto* m = new std::mutex();
    return *m;
}

// ---------------------------------------------------------------------------
// The variant's words.
// ---------------------------------------------------------------------------

struct Variant {
    static constexpr u32 kMax = 80;
    u32 word[kMax];
    u32 count{0};
    // `B site + 4`, laid down once the variant has its place.
    u32 back[4];
    u32 backs{0};

    u32 emit(u32 w) {
        if (count == kMax) std::abort();
        word[count] = w;
        return count++;
    }
    void emit_back() {
        back[backs++] = emit(0);
    }
    [[nodiscard]] i64 from(u32 at) const { return (i64{count} - i64{at}) * 4; }
};

// A branch laid down before its target is known.
struct Forward {
    enum class Kind : u8 { CbnzW, CbnzX, CbzX, Tbnz, Tbz, Locator } kind;
    u8 reg;
    u8 bit;
    u32 at;
};

struct ForwardList {
    Forward item[8];
    u32 count{0};
    void add(Variant& v, Forward::Kind kind, u8 reg, u8 bit = 0) {
        item[count++] = Forward{kind, reg, bit, v.emit(0)};
    }
    void land(Variant& v) {
        for (u32 i = 0; i < count; ++i) {
            const Forward& f = item[i];
            const i64 d = v.from(f.at);
            switch (f.kind) {
            case Forward::Kind::CbnzW: v.word[f.at] = arm64::cbnz_w(f.reg, d); break;
            case Forward::Kind::CbnzX: v.word[f.at] = arm64::cbnz_x(f.reg, d); break;
            case Forward::Kind::CbzX: v.word[f.at] = arm64::cbz_x(f.reg, d); break;
            case Forward::Kind::Tbnz: v.word[f.at] = arm64::tbnz(f.reg, f.bit, d); break;
            case Forward::Kind::Tbz: v.word[f.at] = arm64::tbz(f.reg, f.bit, d); break;
            case Forward::Kind::Locator: v.word[f.at] = arm64::cbnz_x(31, d); break;
            }
        }
        count = 0;
    }
};

// STP Xa, Xb, [SP, #-16]!  and  LDP Xa, Xb, [SP], #16.
constexpr u32 push_pair(u8 a, u8 b) noexcept {
    return 0xA9BF03E0u | (u32{b} << 10) | a;
}
constexpr u32 pop_pair(u8 a, u8 b) noexcept {
    return 0xA8C103E0u | (u32{b} << 10) | a;
}
static_assert(push_pair(16, 9) == 0xA9BF27F0u);
static_assert(pop_pair(16, 9) == 0xA8C127F0u);

u32 plain_scalar(const DirectAccess& a, u8 base) noexcept {
    const bool load = a.kind == DirectAccess::Kind::Load;
    switch (a.width) {
    case 1: return load ? arm64::ldrb_uoff(a.t, base, 0) : arm64::strb_uoff(a.t, base, 0);
    case 2: return load ? arm64::ldrh_uoff(a.t, base, 0) : arm64::strh_uoff(a.t, base, 0);
    case 4: return load ? arm64::ldr_w_uoff(a.t, base, 0) : arm64::str_w_uoff(a.t, base, 0);
    default: return load ? arm64::ldr_x_uoff(a.t, base, 0) : arm64::str_x_uoff(a.t, base, 0);
    }
}

// The variant of @p word, an access of the instruction at @p rip, for a view
// over [low, high).
void build_variant(Variant& v, u32 word, const DirectAccess& a, GuestAddr rip,
                   u64 low, u64 high) {
    using FK = Forward::Kind;
    const bool writes = a.writes();
    const bool atomic = a.atomic();
    const bool vector = a.vector();
    const u8 low_bits = static_cast<u8>(std::countr_zero(low));
    const u8 high_bits = static_cast<u8>(std::countr_zero(high));
    // The address in @p into, or the base that holds it.
    const auto address = [&](u8 into) -> u8 {
        if (a.disp == 0) return a.base;
        const bool down = a.disp < 0;
        const u32 by = static_cast<u32>(down ? -a.disp : a.disp);
        u8 from = a.base;
        if (by >= 4096) {
            v.emit(down ? arm64::sub_x_imm_lsl12(into, from, by >> 12)
                        : arm64::add_x_imm_lsl12(into, from, by >> 12));
            from = into;
        }
        if (by < 4096 || (by & 4095u) != 0) {
            v.emit(down ? arm64::sub_x_imm(into, from, by & 4095u)
                        : arm64::add_x_imm(into, from, by & 4095u));
        }
        return into;
    };

    // One refusal sends a site here for good, and nearly every later access of
    // a hot one (a C library's memmove) is to a page the view allows. Those
    // need no register but X30: the tests, and the access as it was.
    ForwardList full;
    ForwardList slow_unsaved;
    v.emit(arm64::lsr_x_imm(30, address(30), low_bits));
    full.add(v, FK::CbzX, 30);
    v.emit(arm64::lsr_x_imm(30, 30, static_cast<u8>(high_bits - low_bits)));
    full.add(v, FK::CbnzX, 30);
    v.emit(arm64::lsr_x_imm(30, address(30), kLinearHostPageShift));
    v.emit(arm64::ldrb_reg(30, 15, 30));
    if (writes) {
        full.add(v, FK::CbnzW, 30);
    } else {
        full.add(v, FK::Tbnz, 30, kLinearCheckMixedReadBit);
    }
    if (a.width > 1) {
        const u8 unit = vector ? static_cast<u8>(kLinearHostPageShift) : u8{4};
        v.emit(arm64::ubfx_x(30, address(30), 0, unit));
        v.emit(arm64::add_x_imm(30, 30, a.width - 1u));
        full.add(v, FK::Tbnz, 30, unit);
    }
    slow_unsaved.add(v, FK::Locator, 31);
    v.emit(word);
    v.emit_back();
    full.land(v);

    // Two registers the access does not name, and X30 behind them.
    u8 s[2];
    u32 found = 0;
    for (const u8 r : {u8{16}, u8{9}, u8{8}, u8{3}, u8{4}, u8{5}}) {
        if (r == a.base || r == a.t || r == a.t2 || r == a.s) continue;
        s[found++] = r;
        if (found == 2) break;
    }
    const u8 ea = s[0];
    const u8 tmp = s[1];
    ForwardList slow;
    ForwardList mixed;
    ForwardList cross;

    v.emit(push_pair(ea, tmp));
    if (address(ea) != ea) v.emit(arm64::mov_x(ea, a.base));
    v.emit(arm64::lsr_x_imm(tmp, ea, high_bits));
    slow.add(v, FK::CbnzX, tmp);
    v.emit(arm64::lsr_x_imm(tmp, ea, kLinearHostPageShift));
    v.emit(arm64::ldrb_reg(tmp, 15, tmp));
    if (writes) {
        mixed.add(v, FK::CbnzW, tmp);
    } else {
        mixed.add(v, FK::Tbnz, tmp, kLinearCheckMixedReadBit);
    }
    // Below the view the access goes through the host view.
    v.emit(arm64::lsr_x_imm(tmp, ea, low_bits));
    v.emit(arm64::cbnz_x(tmp, 8));
    v.emit(arm64::add_x(ea, 14, ea));
    const u32 have = v.count;
    if (a.width > 1) {
        v.emit(arm64::add_x_imm(tmp, ea, a.width - 1u));
        v.emit(arm64::eor_x(tmp, tmp, ea));
        if (vector) {
            slow.add(v, FK::Tbnz, tmp, kLinearHostPageShift);
        } else if (atomic) {
            slow.add(v, FK::Tbnz, tmp, 4);
        } else {
            cross.add(v, FK::Tbnz, tmp, 4);
        }
    }
    slow.add(v, FK::Locator, 31);
    v.emit(rebase_direct_access(word, a, ea));
    const u32 out = v.count;
    v.emit(pop_pair(ea, tmp));
    v.emit_back();

    if (cross.count != 0) {
        cross.land(v);
        slow.add(v, FK::Tbnz, tmp, kLinearHostPageShift);
        if (writes) v.emit(kDmbIsh);
        slow.add(v, FK::Locator, 31);
        v.emit(plain_scalar(a, ea));
        if (!writes) v.emit(kDmbIsh);
        v.emit(arm64::b_imm(-v.from(out)));
    }

    // A page of mixed protection: the 4 KiB page decides.
    mixed.land(v);
    if (writes) {
        v.emit(arm64::and_w_imm(tmp, tmp, kLinearCheckHoldsCode | kLinearCheckWatched));
        slow.add(v, FK::CbnzW, tmp);
    }
    if (a.width > 1) {
        v.emit(arm64::add_x_imm(tmp, ea, a.width - 1u));
        v.emit(arm64::eor_x(tmp, tmp, ea));
        slow.add(v, FK::Tbnz, tmp, 12);
    }
    v.emit(arm64::lsr_x_imm(tmp, ea, kLinearHostPageShift));
    v.emit(arm64::ldr_x_uoff(30, 20, JIT_CTX_OFF_LINEAR_SUBPAGE_MAP >> 3));
    v.emit(arm64::ldrb_reg(30, 30, tmp));
    v.emit(arm64::ubfx_x(tmp, ea, 12, 2));
    if (writes) v.emit(arm64::add_x_imm(tmp, tmp, 4));
    v.emit(arm64::lsrv_w(30, 30, tmp));
    slow.add(v, FK::Tbz, 30, 0);
    v.emit(arm64::add_x(ea, 14, ea));
    v.emit(arm64::b_imm(-v.from(have)));

    slow.land(v);
    v.emit(pop_pair(ea, tmp));
    slow_unsaved.land(v);
    v.emit(arm64::ldr_x_uoff(30, 20, JIT_CTX_OFF_DIRECT_SLOW_ENTRY >> 3));
    v.emit(0xD63F03C0u);  // BLR X30
    v.emit(word);
    v.emit(rip == 0 ? kNop : static_cast<u32>(rip));
    v.emit(rip == 0 ? kNop : static_cast<u32>(static_cast<u64>(rip) >> 32));
    v.emit_back();
}

// The variant of @p word in a 32-bit guest's code. Its view shows what the guest
// has, less the stores somebody has to see, so there is one question for a
// store, the check byte, and none for a load. Changes no register but X30.
void build_variant32(Variant& v, u32 word, const DirectAccess& a, GuestAddr rip) {
    using FK = Forward::Kind;
    constexpr u8 kViewBase = 15;
    const bool writes = a.writes();
    const bool vector = a.vector();
    const auto address = [&] {
        const u32 by = static_cast<u32>(a.disp < 0 ? -a.disp : a.disp);
        const auto add = [&](u8 from, u32 imm, bool high) {
            if (a.disp < 0) {
                v.emit(high ? arm64::sub_x_imm_lsl12(30, from, imm)
                            : arm64::sub_x_imm(30, from, imm));
            } else {
                v.emit(high ? arm64::add_x_imm_lsl12(30, from, imm)
                            : arm64::add_x_imm(30, from, imm));
            }
        };
        const bool high = by >= 4096;
        if (high) add(a.base, by >> 12, true);
        if (!high || (by & 4095u) != 0) add(high ? u8{30} : a.base, by & 4095u, false);
    };
    ForwardList slow;
    ForwardList cross;
    if (writes) {
        address();
        v.emit(arm64::ubfx_x(30, 30, kLinearHostPageShift, 32 - kLinearHostPageShift));
        v.emit(arm64::ldr_x_uoff(kViewBase, 20, JIT_CTX_OFF_LINEAR_CHECK_MAP >> 3));
        v.emit(arm64::ldrb_reg(30, kViewBase, 30));
        v.emit(arm64::ldr_x_uoff(kViewBase, 20, JIT_CTX_OFF_LINEAR32_VIEW_BASE >> 3));
        slow.add(v, FK::CbnzW, 30);
    }
    if (a.width > 1 && (writes || !vector)) {
        // A scalar that crosses 16 bytes has no ordered form; a store on two
        // host pages has two check bytes.
        const u8 unit = vector ? static_cast<u8>(kLinearHostPageShift) : u8{4};
        address();
        v.emit(arm64::ubfx_x(30, 30, 0, unit));
        v.emit(arm64::add_x_imm(30, 30, a.width - 1u));
        (vector ? slow : cross).add(v, FK::Tbnz, 30, unit);
    }
    slow.add(v, FK::Locator, 31);
    v.emit(word);
    v.emit_back();
    if (cross.count != 0) {
        cross.land(v);
        if (writes) {
            address();
            v.emit(arm64::ubfx_x(30, 30, 0, static_cast<u8>(kLinearHostPageShift)));
            v.emit(arm64::add_x_imm(30, 30, a.width - 1u));
            slow.add(v, FK::Tbnz, 30, static_cast<u8>(kLinearHostPageShift));
            v.emit(kDmbIsh);
        }
        address();
        slow.add(v, FK::Locator, 31);
        v.emit(plain_scalar(a, 30));
        if (!writes) v.emit(kDmbIsh);
        v.emit_back();
    }
    slow.land(v);
    v.emit(arm64::ldr_x_uoff(30, 20, JIT_CTX_OFF_DIRECT_SLOW_ENTRY >> 3));
    v.emit(0xD63F03C0u);  // BLR X30
    v.emit(word);
    v.emit(rip == 0 ? kNop : static_cast<u32>(rip));
    v.emit(rip == 0 ? kNop : static_cast<u32>(static_cast<u64>(rip) >> 32));
    v.emit_back();
}

// VITREO_JIT_VIEW_PATCH_LOG=<file>: one line per rewritten site, naming its
// guest instruction, the guest address refused and why: the view's protection
// of the page against the host view's (NONE/RW: a page with an uncommitted,
// guard or NOACCESS part; R/RW: code, a write watch or an R/RW mixed page;
// RW/RW: a crossing of 16 bytes). -1 = not known. A rewritten site keeps a
// checked path's cost, so the hot weight of these instructions is what is
// left to gain.
void log_direct_patch(const u32* site, GuestAddr rip, u64 ea, const u32* variant,
                      usize bytes, u32 word) noexcept {
    const char* path = switches::core_jit::jit_view_patch_log.read_now();
    if (path == nullptr || path[0] == '\0') return;
    const auto prot_at = [](u64 addr) -> int {
        mach_vm_address_t a = addr;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &a, &size, VM_REGION_BASIC_INFO_64,
                           reinterpret_cast<vm_region_info_t>(&info), &count,
                           &object) != KERN_SUCCESS || a > addr) {
            return -1;
        }
        return info.protection & (VM_PROT_READ | VM_PROT_WRITE);
    };
    int view_prot = -1;
    int host_prot = -1;
    const u64 view32 = jit_view32_base();
    if (view32 != 0 || jit_view_contains(ea)) {
        view_prot = prot_at(view32 + ea);
        for (int i = 0; i < kMaxWindows; ++i) {
            u8* const b = g_windows[i].base.load(std::memory_order_acquire);
            if (b != nullptr && ea < g_windows[i].size.load(std::memory_order_acquire)) {
                host_prot = prot_at(reinterpret_cast<uintptr_t>(b) + ea);
                break;
            }
        }
    }
    static std::mutex log_mutex;
    std::lock_guard<std::mutex> lock(log_mutex);
    if (FILE* f = std::fopen(path, "a")) {
        std::fprintf(f, "direct-patch site=%p rip=0x%llx ea=0x%llx view=%d host=%d pid=%d "
                        "variant=%p+%zu word=%08x\n",
                     static_cast<const void*>(site),
                     static_cast<unsigned long long>(rip),
                     static_cast<unsigned long long>(ea), view_prot, host_prot,
                     static_cast<int>(::getpid()), static_cast<const void*>(variant),
                     bytes, word);
        std::fclose(f);
    }
}

// ---------------------------------------------------------------------------
// The register file the trampolines hand over.
// ---------------------------------------------------------------------------

struct Frame {
    u64 x[31];
    u64 nzcv;
    alignas(16) u8 q[32][16];

    [[nodiscard]] u64 reg(u8 r) const noexcept { return r == 31 ? 0 : x[r]; }
    void set(u8 r, u64 value) noexcept {
        if (r != 31) x[r] = value;
    }
};
static_assert(sizeof(Frame) == 768 && offsetof(Frame, q) == 256);

// The access @p word names; a 32-bit guest's code has more registers for it.
DirectAccess access_of(u32 word) noexcept {
    return jit_view32_base() != 0 ? decode_direct32_access(word) : decode_direct_access(word);
}

// The guest address @p a reaches: the one in its base register, or its low half
// in a 32-bit guest's view.
GuestAddr guest_address_of(const Frame* f, const DirectAccess& a) noexcept {
    const u64 at = f->reg(a.base) + static_cast<u64>(static_cast<i64>(a.disp));
    return jit_view32_base() != 0 ? at & 0xFFFF'FFFFull : at;
}

// Where to go: @ref pc with every register as in the frame, or, when @ref sp
// is not 0, out of the block with that stack pointer.
struct Resume {
    uintptr_t pc;
    uintptr_t sp;
};

// Leave the block at its instruction. CpuState and pending_raise say why.
Resume leave(const Frame* f, uintptr_t pc) noexcept {
    _STRUCT_MCONTEXT64 mc{};
    ucontext_t uc{};
    uc.uc_mcontext = &mc;
    std::memcpy(mc.__ss.__x, f->x, sizeof(mc.__ss.__x));
    mc.__ss.__fp = f->x[29];
    mc.__ss.__lr = f->x[30];
    mc.__ss.__sp = reinterpret_cast<uintptr_t>(f) + sizeof(Frame);
    mc.__ss.__pc = pc;
    static_assert(sizeof(mc.__ns.__v) == sizeof(f->q));
    std::memcpy(mc.__ns.__v, f->q, sizeof(f->q));
    if (!leave_block_at(&uc, pc)) {
        std::fprintf(stderr, "[jit] FATAL: no way out of the block at %p\n",
                     reinterpret_cast<void*>(pc));
        std::abort();
    }
    return Resume{static_cast<uintptr_t>(mc.__ss.__pc),
                  static_cast<uintptr_t>(mc.__ss.__sp)};
}

// The access @p word names, through GuestMemory. False: it raised, or has to
// be left to the interpreter, and the guest's registers are as before.
bool access_through_memory(Frame* f, u32 word, const DirectAccess& a) noexcept {
    using K = DirectAccess::Kind;
    auto* const cpu = reinterpret_cast<CpuState*>(f->x[19]);
    auto* const ctx = reinterpret_cast<JitContext*>(f->x[20]);
    const GuestAddr ea = guest_address_of(f, a);
    const auto raised = [&] { return cpu->pending_raise.active; };
    switch (a.kind) {
    case K::Load: {
        u64 value = 0;
        switch (a.width) {
        case 1: value = jit_mem_read8(ctx, ea); break;
        case 2: value = jit_mem_read16(ctx, ea); break;
        case 4: value = jit_mem_read32(ctx, ea); break;
        default: value = jit_mem_read64(ctx, ea); break;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (raised()) return false;
        f->set(a.t, value);
        return true;
    }
    case K::Store: {
        const u64 value = f->reg(a.t);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        switch (a.width) {
        case 1: jit_mem_write8(ctx, ea, static_cast<u8>(value)); break;
        case 2: jit_mem_write16(ctx, ea, static_cast<u16>(value)); break;
        case 4: jit_mem_write32(ctx, ea, static_cast<u32>(value)); break;
        default: jit_mem_write64(ctx, ea, value); break;
        }
        return !raised();
    }
    case K::LoadQ: case K::LoadPair: {
        // Into copies: a load refused anywhere changes no register.
        alignas(16) u8 lo[16];
        alignas(16) u8 hi[16];
        jit_mem_read_span(ctx, ea, lo, hi, a.width);
        if (raised()) return false;
        std::memcpy(f->q[a.t], lo, 16);
        if (a.kind == K::LoadPair) std::memcpy(f->q[a.t2], hi, 16);
        return true;
    }
    case K::StoreQ: case K::StorePair:
        jit_mem_write_span(ctx, ea, f->q[a.t], f->q[a.t2], a.width);
        return !raised();
    case K::Atomic: case K::Cas: {
        // The helper waits for every thread inside an emitted atomic, and this
        // one's slot says it is inside one.
        if (ctx->lock_reader_active != nullptr) {
            ctx->lock_reader_active->store(0, std::memory_order_release);
        }
        ir::AtomicKind kind = ir::AtomicKind::Cas;
        if (a.kind == K::Atomic) {
            switch (static_cast<arm64::LseOp>((word >> 12) & 15u)) {
            case arm64::LseOp::Add: kind = ir::AtomicKind::Add; break;
            case arm64::LseOp::Clr: kind = ir::AtomicKind::Clr; break;
            case arm64::LseOp::Eor: kind = ir::AtomicKind::Eor; break;
            case arm64::LseOp::Set: kind = ir::AtomicKind::Set; break;
            case arm64::LseOp::Swp: kind = ir::AtomicKind::Swp; break;
            }
        }
        const bool cas = kind == ir::AtomicKind::Cas;
        const u64 old = jit_ir_atomic_rmw(
            cpu, ctx->memory, ea, f->reg(cas ? a.t : a.s), cas ? f->reg(a.s) : 0,
            (static_cast<u32>(kind) << 4) | (word >> 30));
        if (raised()) return false;
        f->set(cas ? a.s : a.t, old);
        return true;
    }
    case K::Order:
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return true;
    case K::None: break;
    }
    std::fprintf(stderr, "[jit] FATAL: %08x is no direct access\n", word);
    std::abort();
}

// Lay the variant of @p site down, send the site to it, and return it. Null:
// it has no place.
u32* place_variant(u32* site, u32 word, const DirectAccess& a, u64 ea) {
    const uintptr_t at = reinterpret_cast<uintptr_t>(site);
    JitFaultMetadata md{};
    const bool known = jit_fault_metadata_for_pc(at, md);
    Variant v;
    const GuestAddr rip = known && md.has_guest_rip ? md.guest_rip : 0;
    if (jit_view32_base() != 0) {
        build_variant32(v, word, a, rip);
    } else {
        build_variant(v, word, a, rip, g_view_low.load(std::memory_order_acquire),
                      g_view_high.load(std::memory_order_acquire));
    }

    const u64 generation = JitCodeArena::arena_live_generation(site);
    if (!known || generation == 0) return nullptr;
    const usize bytes = v.count * sizeof(u32);
    u64 variant_generation = 0;
    auto* const variant = static_cast<u32*>(
        JitCodeArena::alloc_near_island(site, generation, bytes, variant_generation));
    if (variant == nullptr) return nullptr;
    const i64 to_variant = reinterpret_cast<i64>(variant) - reinterpret_cast<i64>(site);
    constexpr i64 kReach = i64{1} << 27;  // B
    if (to_variant >= kReach - 4096 || to_variant < -kReach + 4096) return nullptr;
    for (u32 i = 0; i < v.backs; ++i) {
        v.word[v.back[i]] = arm64::b_imm(4 - to_variant - i64{v.back[i]} * 4);
    }
    pthread_jit_write_protect_np(0);
    std::memcpy(variant, v.word, bytes);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(variant, bytes);
    // The variant is the site's instruction: same registers, same recovery.
    const JitRipSite interval{0, static_cast<u32>(bytes), md.guest_rip, md.flags};
    if (!publish_jit_rip_block(reinterpret_cast<uintptr_t>(variant),
                               static_cast<u32>(bytes), &interval,
                               md.has_guest_rip ? 1 : 0, md.pins)) {
        return nullptr;
    }
    // A variant in another chunk dies with that chunk, whose retirement puts
    // the access back. Filed before the site changes, so a retirement from
    // here on finds it; one that has already run is caught behind the change.
    const bool elsewhere = !JitCodeArena::same_chunk(variant, site);
    if (elsewhere) {
        JitCodeArena::arena_note_incoming_link(variant, site, generation, site, word);
    }
    const u32 branch = arm64::b_imm(to_variant);
    std::atomic_ref<u32> cell{*site};
    pthread_jit_write_protect_np(0);
    u32 expected = word;
    const bool patched =
        cell.compare_exchange_strong(expected, branch, std::memory_order_acq_rel);
    if (patched && elsewhere &&
        !JitCodeArena::arena_code_live(variant, variant_generation)) {
        // This thread still runs the variant: its lease keeps the bytes.
        expected = branch;
        cell.compare_exchange_strong(expected, word, std::memory_order_acq_rel);
    }
    sys_icache_invalidate(site, 4);
    pthread_jit_write_protect_np(1);
    if (patched) {
        log_direct_patch(site, md.has_guest_rip ? md.guest_rip : 0, ea, variant, bytes, word);
        const u64 n = g_direct_patches.fetch_add(1, std::memory_order_relaxed) + 1;
        // What the view cannot save; at powers of two.
        if (n >= 1024 && (n & (n - 1)) == 0) {
            std::fprintf(stderr,
                         "[jit-view] pid %d: %llu sites have a checked variant, "
                         "%llu instructions translated\n",
                         static_cast<int>(getpid()), static_cast<unsigned long long>(n),
                         static_cast<unsigned long long>(
                             g_direct_instructions.load(std::memory_order_relaxed)));
        }
        judge_direct_access(a, ea);
    }
    return variant;
}

}  // namespace

bool direct_access_given_up() noexcept {
    return g_direct_given_up.load(std::memory_order_acquire);
}

void reset_direct_refusals_for_test(bool given_up) noexcept {
    g_direct_refusals.store(0, std::memory_order_relaxed);
    g_direct_instructions.store(0, std::memory_order_relaxed);
    g_direct_given_up.store(given_up, std::memory_order_release);
}

void remember_direct_refusals_in(const std::string& path) {
    if (path.size() < sizeof(g_refusal_memo)) {
        std::memcpy(g_refusal_memo, path.c_str(), path.size() + 1);
    }
}

void note_direct_instructions(u32 count) noexcept {
    g_direct_instructions.fetch_add(count, std::memory_order_relaxed);
}

// The fault handler's way in: X30 is the site.
extern "C" __attribute__((used)) Resume vitreo_jit_direct_fault_take(Frame* f) noexcept {
    auto* const site = reinterpret_cast<u32*>(f->x[30]);
    std::atomic_ref<u32> cell{*site};
    const auto branch_target = [&](u32 w) {
        const i64 words = static_cast<i32>(w << 6) >> 6;
        return Resume{reinterpret_cast<uintptr_t>(site) + static_cast<uintptr_t>(words * 4), 0};
    };
    const auto is_branch = [](u32 w) { return (w & 0xFC000000u) == 0x14000000u; };
    u32 word = cell.load(std::memory_order_acquire);
    if (is_branch(word)) return branch_target(word);
    const DirectAccess a = access_of(word);
    if (!a) return Resume{reinterpret_cast<uintptr_t>(site), 0};  // run what it is now
    if (a.kind == DirectAccess::Kind::Order) {
        // The store behind it meets the same page. What was asked for is order.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        pthread_jit_write_protect_np(0);
        cell.compare_exchange_strong(word, kDmbIsh, std::memory_order_acq_rel);
        sys_icache_invalidate(site, 4);
        pthread_jit_write_protect_np(1);
        return Resume{reinterpret_cast<uintptr_t>(site + 1), 0};
    }
    const u64 ea = guest_address_of(f, a);
    {
        std::lock_guard<std::mutex> lock(direct_mutex());
        word = cell.load(std::memory_order_acquire);
        if (is_branch(word)) return branch_target(word);
        if (u32* const variant = place_variant(site, word, a, ea)) {
            return Resume{reinterpret_cast<uintptr_t>(variant), 0};
        }
    }
    // No place for a variant: make this one access, and leave the site to the
    // next.
    judge_direct_access(a, ea);
    const u64 n = g_direct_unplaced.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0) {
        std::fprintf(stderr, "[jit-view] pid %d: no room for a checked variant (%llu so far)\n",
                     static_cast<int>(getpid()), static_cast<unsigned long long>(n));
    }
    JitFaultMetadata md{};
    if (jit_fault_metadata_for_pc(reinterpret_cast<uintptr_t>(site), md) && md.has_guest_rip) {
        reinterpret_cast<CpuState*>(f->x[19])->rip = md.guest_rip;
    }
    if (!access_through_memory(f, word, a)) {
        return leave(f, reinterpret_cast<uintptr_t>(site));
    }
    return Resume{reinterpret_cast<uintptr_t>(site + 1), 0};
}

// Called by a variant, and by a store that straddles two pages
// (jit_memory_emit_direct.cpp): X30 is at the access's word, its instruction's
// RIP (two NOPs: look it up) and the way on.
extern "C" __attribute__((used)) Resume vitreo_jit_direct_slow_take(Frame* f) noexcept {
    const auto* const d = reinterpret_cast<const u32*>(f->x[30]);
    const uintptr_t pc = reinterpret_cast<uintptr_t>(d);
    GuestAddr rip = static_cast<u64>(d[1]) | (static_cast<u64>(d[2]) << 32);
    if (d[1] == kNop && d[2] == kNop) {
        JitFaultMetadata md{};
        rip = jit_fault_metadata_for_pc(pc, md) && md.has_guest_rip ? md.guest_rip : 0;
    }
    if (rip != 0) reinterpret_cast<CpuState*>(f->x[19])->rip = rip;
    if (!access_through_memory(f, d[0], access_of(d[0]))) return leave(f, pc);
    return Resume{pc + 12, 0};
}

// Both are entered with X30 the only register that holds nothing. They hand
// the register file over and go on as they are told (Resume).
#define VITREO_DIRECT_TRAMPOLINE(take)                                          \
    __asm__ volatile(                                                           \
        "sub sp, sp, #768\n"                                                    \
        "stp x0, x1, [sp, #0]\n"     "stp x2, x3, [sp, #16]\n"                  \
        "stp x4, x5, [sp, #32]\n"    "stp x6, x7, [sp, #48]\n"                  \
        "stp x8, x9, [sp, #64]\n"    "stp x10, x11, [sp, #80]\n"                \
        "stp x12, x13, [sp, #96]\n"  "stp x14, x15, [sp, #112]\n"               \
        "stp x16, x17, [sp, #128]\n" "stp x18, x19, [sp, #144]\n"               \
        "stp x20, x21, [sp, #160]\n" "stp x22, x23, [sp, #176]\n"               \
        "stp x24, x25, [sp, #192]\n" "stp x26, x27, [sp, #208]\n"               \
        "stp x28, x29, [sp, #224]\n" "str x30, [sp, #240]\n"                    \
        "mrs x9, nzcv\n" "str x9, [sp, #248]\n"                                 \
        "stp q0, q1, [sp, #256]\n"   "stp q2, q3, [sp, #288]\n"                 \
        "stp q4, q5, [sp, #320]\n"   "stp q6, q7, [sp, #352]\n"                 \
        "stp q8, q9, [sp, #384]\n"   "stp q10, q11, [sp, #416]\n"               \
        "stp q12, q13, [sp, #448]\n" "stp q14, q15, [sp, #480]\n"               \
        "stp q16, q17, [sp, #512]\n" "stp q18, q19, [sp, #544]\n"               \
        "stp q20, q21, [sp, #576]\n" "stp q22, q23, [sp, #608]\n"               \
        "stp q24, q25, [sp, #640]\n" "stp q26, q27, [sp, #672]\n"               \
        "stp q28, q29, [sp, #704]\n" "stp q30, q31, [sp, #736]\n"               \
        "mov x0, sp\n"                                                          \
        "bl _" take "\n"                                                        \
        "cbnz x1, 1f\n"                                                         \
        "str x0, [sp, #240]\n"                                                  \
        "ldp q0, q1, [sp, #256]\n"   "ldp q2, q3, [sp, #288]\n"                 \
        "ldp q4, q5, [sp, #320]\n"   "ldp q6, q7, [sp, #352]\n"                 \
        "ldp q8, q9, [sp, #384]\n"   "ldp q10, q11, [sp, #416]\n"               \
        "ldp q12, q13, [sp, #448]\n" "ldp q14, q15, [sp, #480]\n"               \
        "ldp q16, q17, [sp, #512]\n" "ldp q18, q19, [sp, #544]\n"               \
        "ldp q20, q21, [sp, #576]\n" "ldp q22, q23, [sp, #608]\n"               \
        "ldp q24, q25, [sp, #640]\n" "ldp q26, q27, [sp, #672]\n"               \
        "ldp q28, q29, [sp, #704]\n" "ldp q30, q31, [sp, #736]\n"               \
        "ldr x9, [sp, #248]\n" "msr nzcv, x9\n"                                 \
        "ldp x0, x1, [sp, #0]\n"     "ldp x2, x3, [sp, #16]\n"                  \
        "ldp x4, x5, [sp, #32]\n"    "ldp x6, x7, [sp, #48]\n"                  \
        "ldp x8, x9, [sp, #64]\n"    "ldp x10, x11, [sp, #80]\n"                \
        "ldp x12, x13, [sp, #96]\n"  "ldp x14, x15, [sp, #112]\n"               \
        "ldp x16, x17, [sp, #128]\n" "ldr x19, [sp, #152]\n"                    \
        "ldp x20, x21, [sp, #160]\n" "ldp x22, x23, [sp, #176]\n"               \
        "ldp x24, x25, [sp, #192]\n" "ldp x26, x27, [sp, #208]\n"               \
        "ldp x28, x29, [sp, #224]\n" "ldr x30, [sp, #240]\n"                    \
        "add sp, sp, #768\n"                                                    \
        "ret\n"                                                                 \
        /* Out of the block: its registers are in CpuState, and X19-X28 are */  \
        /* execute()'s to restore, as after a fault raised to the guest. */     \
        "1:\n"                                                                  \
        "mov sp, x1\n"                                                          \
        "br x0\n")

extern "C" __attribute__((naked)) void vitreo_jit_direct_fault() {
    VITREO_DIRECT_TRAMPOLINE("vitreo_jit_direct_fault_take");
}

extern "C" __attribute__((naked)) void vitreo_jit_direct_slow() {
    VITREO_DIRECT_TRAMPOLINE("vitreo_jit_direct_slow_take");
}

#undef VITREO_DIRECT_TRAMPOLINE

void* direct_slow_entry_address() noexcept {
    return reinterpret_cast<void*>(&vitreo_jit_direct_slow);
}

u64 direct_site_patch_count() noexcept {
    return g_direct_patches.load(std::memory_order_relaxed);
}

}  // namespace vitreo::cpu::jit
