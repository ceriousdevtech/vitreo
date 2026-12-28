// SPDX-License-Identifier: LGPL-2.1-only

/// @file host_fenv.cpp
/// @brief See host_fenv.hpp.

#include "core/math/host_fenv.hpp"

#include "core/base/core_base_switches.hpp"

#include <cfenv>
#include <cstdio>

#if defined(__aarch64__)
#include <sys/sysctl.h>
#elif defined(__x86_64__)
#include <xmmintrin.h>
#endif

// Reading and writing the FP environment is exactly what this file is for, so
// the compiler must not assume the default environment and hoist arithmetic
// across these calls.
#if defined(__clang__)
#pragma STDC FENV_ACCESS ON
#endif

namespace vitreo::math {

namespace {

// The host has one rounding mode; x86 has TWO independent architectural ones
// (x87 FCW.RC and SSE MXCSR.RC). So the host FPCR is not "the guest's rounding
// mode" -- it is whichever mode the class of the instruction being executed
// needs, installed at the moment that class runs. `install_rc` is the single
// choke point, and it memoises because writing FPCR serialises the FP pipeline
// on arm64.
//
// FLDCW is not rare: MSVC's float-to-int helper brackets every conversion with
// a pair of them, and the restoring half usually puts back the mode it started
// from, so the memo hit rate is high.

// ---------------------------------------------------------------------------
// Which x86 exception accumulator owns the host's flags right now.
//
// The host has one sticky accumulator; x86 has TWO (x87 FSW and MXCSR), and
// they are architecturally independent. Harvesting the host's flags into
// whichever one the guest happens to read is therefore wrong in both
// directions: an SSE-only snippet that rounds inexactly would raise PE in the
// x87 status word, where nothing happened. That is a real, measured effect --
// it is why CompareOpts::fsw_mask excludes the six FSW sticky bits by default,
// 138 false diffs, every one `interp=0020 oracle=0000`.
//
// So the flags are ATTRIBUTED at each class transition. apply_x87_rounding and
// apply_sse_rounding are already called before their class's arithmetic
// (because the host has one FPCR for x86's two rounding-control fields), which
// makes them exactly the right hook: whatever the host accumulated since the
// last transition belongs to the class that was running, so fold it there and
// take ownership.
enum class FpOwner : u8 { None, X87, Sse, Host };
}  // namespace
// Keep the per-thread environment together: Darwin resolves a TLS base through
// a descriptor call. Separate scalars require repeated resolutions on every
// native-call transition. This object is constant-initialized, never moved,
// and its SSE certificate member remains address-stable for the JIT.
struct FpEnvironmentState {
    u64 installed_sse_key{~u64{0}};
    // Advances whenever the installed environment or its memo changes.
    u32 environment_epoch{0};
    // See installed_x87_rounding.
    u32 installed_x87_rc{kNoInstalledX87Rounding};
    int applied_rc{-1};
    u32 applied_flush{0xFFFFFFFFu};
    FpOwner owner{FpOwner::None};
    u16 pending_x87{0};
    u16 pending_sse{0};
    // The running chain's dirty word (sse_dirty_binding), or null.
    u32* sse_dirty{nullptr};
    // The control register holds the host's default and `owner` is Host.
    bool host_installed{false};
};
namespace {
constinit thread_local FpEnvironmentState g_environment;

#if defined(__aarch64__) && defined(__APPLE__)
int take_host_exceptions() noexcept {
    // Darwin's fenv.h defines FE_* in FPSR layout, including input denormal.
    // Preserve QC and every status bit outside the SDK's exception mask.
    const u64 status = __builtin_arm_rsr64("fpsr");
    const int raised = static_cast<int>(status & FE_ALL_EXCEPT);
    if (raised != 0) {
        __builtin_arm_wsr64("fpsr", status & ~static_cast<u64>(FE_ALL_EXCEPT));
    }
    return raised;
}
#endif

void clear_host_exceptions() noexcept {
#if defined(__aarch64__) && defined(__APPLE__)
    (void)take_host_exceptions();
#else
    if (std::fetestexcept(FE_ALL_EXCEPT) != 0) {
        (void)std::feclearexcept(FE_ALL_EXCEPT);
    }
#endif
}

/// Read and clear the host's sticky flags, in x87 status-word layout.
///
/// MXCSR uses the same bit positions for these five (IE 0, ZE 2, OE 3, UE 4,
/// PE 5), so one conversion serves both. DE (bit 1) is FPSR.IDC, which reports
/// a denormal operand that was not flushed only under FPCR.AH; SSE takes it
/// there, x87 (whose operands are not the host's) never.
u16 raw_harvest() noexcept {
#if defined(__aarch64__) && defined(__APPLE__)
    const int raised = take_host_exceptions();
#else
    const int raised = std::fetestexcept(FE_ALL_EXCEPT);
    if (raised == 0) return 0;
    (void)std::feclearexcept(FE_ALL_EXCEPT);
#endif
    u16 sw = 0;
    if (raised & FE_INVALID)   sw |= 0x0001u;   // IE
    if (raised & FE_DIVBYZERO) sw |= 0x0004u;   // ZE
    if (raised & FE_OVERFLOW)  sw |= 0x0008u;   // OE
    if (raised & FE_UNDERFLOW) sw |= 0x0010u;   // UE
    if (raised & FE_INEXACT)   sw |= 0x0020u;   // PE
#if defined(__aarch64__) && defined(__APPLE__)
    if ((raised & FE_FLUSHTOZERO) != 0 && sse_alternate_nan_handling()) sw |= 0x0002u;  // DE
#endif
    return sw;
}

/// Move whatever the host has accumulated into the owning class's pending set.
void attribute_to_owner(FpEnvironmentState& thread = g_environment) noexcept {
    const u16 f = raw_harvest();
    if (f == 0) return;
    switch (thread.owner) {
        case FpOwner::X87: thread.pending_x87 |= f & ~u16{0x0002}; break;
        case FpOwner::Sse: thread.pending_sse |= f; break;
        case FpOwner::Host: break;
        case FpOwner::None:
            // Nothing has claimed the host accumulator yet, so there is no
            // basis for attributing these to one class over the other. Give
            // them to both rather than dropping them: that preserves the
            // pre-existing x87 behaviour exactly (it used to take everything),
            // and in practice both engines install a rounding class before any
            // guest FP instruction, so this path is startup-only. It is also
            // why a host thread must start guest code with the host's flags
            // clear (see run.cpp): anything left there would be reported here.
            thread.pending_x87 |= f & ~u16{0x0002};
            thread.pending_sse |= f;
            break;
    }
}

// ---------------------------------------------------------------------------
// Denormal handling: MXCSR.FTZ (bit 15, flush tiny RESULTS to zero) and
// MXCSR.DAZ (bit 6, treat denormal INPUTS as zero), Intel SDM Vol. 1 10.2.3.
// Guests set both at startup. The x87 and SSE models must honor them, or
// every SSE/AVX result stays denormal where silicon returns signed zero.
//
// The host does it in hardware, per the FPCR, for interpreter C++ arithmetic
// and JIT-emitted ARM alike:
//   FPCR.FZ  (bit 24) flushes denormal inputs AND tiny outputs (AH = 0);
//   FPCR.FIZ (bit 0, FEAT_AFP) flushes denormal inputs only;
//   FPCR.AH  (bit 1, FEAT_AFP) makes FZ flush tiny outputs only.
// So FTZ+DAZ -> FZ|FIZ, DAZ alone -> FIZ and FTZ alone -> FZ|AH, each exact:
// measured against an Intel i9-12900KF (Windows) and the M4 with
// MULSS/ADDSS/CVTSS2SD/CVTSD2SS/MULSD over a denormal times 1, a denormal
// times 2^20 (input kept), FLT_MIN * 0.5 and (1 - 2^-24) * FLT_MIN, which
// both flush under FTZ although it rounds to FLT_MIN.
//
// AH = 1 also changes other results, all toward x86 (measured on the M4):
// FMAX/FMIN return the second operand for a NaN or +-0 pair, the default NaN
// is 0xFFC00000 (x86's QNaN indefinite), and FRECPE/FRSQRTE estimate more
// precisely. None reaches guest-visible SSE semantics: the JIT emits no
// FMAX/FMIN/FRECPE/FRSQRTE for SSE (MIN/MAX are compare+select), its
// indefinite fixups only SET the NaN sign, and the interpreter's selections
// are C++ compares.
//
// And AH = 1 is what makes ARM ADD/SUB/MUL produce x86's NaN results (Intel
// SDM Vol. 1 4.8.3.5, Table 4-7): two NaN operands return the FIRST, quieted,
// whether or not the second signals, and an invalid operation returns the
// negative default NaN, x86's indefinite. With AH clear ARM prefers the
// signalling operand and returns a positive default NaN, which is the whole
// reason the JIT checked every SSE ADD/SUB/MUL result for NaN. So the SSE
// class installs AH in every mode (FZ = flush outputs, FIZ = flush inputs:
// FTZ -> FZ|AH, DAZ -> FIZ|AH, FTZ+DAZ -> FZ|FIZ|AH, neither -> AH, still
// exact against the silicon expectations of X64MxcsrFlushModesMatchX86Silicon)
// and the JIT drops the check when sse_alternate_nan_handling() says so. The
// x87 class clears AH: x87 never flushes, and its NaN rules are not SSE's.
// VITREO_JIT_SSE_NAN_GATE=1 restores AH for FTZ-only alone, and the check.
//
// x87 has no flush mode, so the x87 class installs neither bit. Memoised like
// the rounding mode: writing FPCR serialises the FP pipeline.

#if defined(__aarch64__)
bool host_has_fiz() noexcept {
    static const bool has = [] {
        int v = 0;
        size_t len = sizeof(v);
        return ::sysctlbyname("hw.optional.arm.FEAT_AFP", &v, &len, nullptr, 0) == 0 &&
               v != 0;
    }();
    return has;
}
#endif

void report_unsupported_flush(const char* what) noexcept {
    static bool reported = false;
    if (reported) return;
    reported = true;
    std::fprintf(stderr,
                 "[vitreo] UNIMPLEMENTED MXCSR %s: denormals are not flushed for "
                 "this combination\n", what);
}

bool legacy_nan_gate() noexcept {
    static const bool on = [] {
        return switches::core_base::jit_sse_nan_gate.enabled();
    }();
    return on;
}

#if defined(__aarch64__)
constexpr u64 kFpcrFZ = u64{1} << 24;
constexpr u64 kFpcrFIZ = u64{1} << 0;
constexpr u64 kFpcrAH = u64{1} << 1;
constexpr u64 kFpcrNEP = u64{1} << 2;
constexpr u64 kFpcrRMode = u64{3} << 22;

// FPCR.NEP (bit 2, FEAT_AFP) goes wherever AH does: a scalar operation then
// keeps the upper elements of its first operand (of its destination, for a
// one-operand form or a conversion) instead of zeroing them, which is x86's
// scalar SSE rule exactly (Intel SDM Vol. 1 10.3 and 11.3). ADDSS is one FADD
// on the guest register; without NEP it is FADD plus an INS that doubles its
// latency. FMOV and loads still zero, and x87 values use lane 0 alone.

/// The FPCR FZ/FIZ/AH/NEP bits a class needs (see the comments above).
u64 flush_bits(bool ftz, bool daz, bool sse) noexcept {
    u64 want = 0;
    // The x87 class (ftz = daz = false) takes AH as well. With FZ and FIZ
    // clear, AH changes only NaN selection, the default NaN (negative, which
    // is x87's indefinite too) and FMAX/FMIN/FRECPE/FRSQRTE, none of which the
    // x87 lowerings emit. So an x87 <-> SSE class switch under the default
    // MXCSR installs the same FPCR and the memo below skips the write: MSVC
    // x87 code calling SSE routines (and back) used to serialise the FP
    // pipeline twice per transition.
    if (host_has_fiz() && !legacy_nan_gate() && (sse || (!ftz && !daz))) {
        want = kFpcrAH | kFpcrNEP | (ftz ? kFpcrFZ : 0) | (daz ? kFpcrFIZ : 0);
    } else if (ftz && daz) {
        want = kFpcrFZ | (host_has_fiz() ? kFpcrFIZ : 0);
    } else if (daz) {
        if (host_has_fiz()) want = kFpcrFIZ;
        else report_unsupported_flush("DAZ without FTZ (host lacks FEAT_AFP)");
    } else if (ftz) {
        // FEAT_AFP provides AH as well as FIZ.
        if (host_has_fiz()) want = kFpcrFZ | kFpcrAH;
        else report_unsupported_flush("FTZ without DAZ (host lacks FEAT_AFP)");
    }
    return want;
}
#endif

/// @param ftz MXCSR.FTZ   @param daz MXCSR.DAZ
/// @param sse the SSE class owns the environment (it alone takes AH; see above)
void install_flush(bool ftz, bool daz, bool sse) noexcept {
#if defined(__aarch64__)
    const u64 want = flush_bits(ftz, daz, sse);
    // Keyed on the FPCR bits themselves, so classes that need the same
    // control bits share one memo entry.
    const u32 key = static_cast<u32>(want);
    if (g_environment.applied_flush == key) return;
    g_environment.applied_flush = key;
    ++g_environment.environment_epoch;
    u64 fpcr = __builtin_arm_rsr64("fpcr");
    fpcr = (fpcr & ~(kFpcrFZ | kFpcrFIZ | kFpcrAH | kFpcrNEP)) | want;
    __builtin_arm_wsr64("fpcr", fpcr);
#elif defined(__x86_64__)
    const u32 key = (ftz ? 2u : 0u) | (daz ? 1u : 0u);
    if (g_environment.applied_flush == key) return;
    g_environment.applied_flush = key;
    ++g_environment.environment_epoch;
    // The host IS x86: its own MXCSR has both bits.
    unsigned csr = _mm_getcsr() & ~0x8040u;
    if (ftz) csr |= 0x8000u;
    if (daz) csr |= 0x0040u;
    _mm_setcsr(csr);
#endif
}

void install_rc(int rc) noexcept {
    if (g_environment.applied_rc == rc) return;
    g_environment.applied_rc = rc;
    ++g_environment.environment_epoch;
    switch (rc) {
        case 1: (void)std::fesetround(FE_DOWNWARD);   break;
        case 2: (void)std::fesetround(FE_UPWARD);     break;
        case 3: (void)std::fesetround(FE_TOWARDZERO); break;
        default: (void)std::fesetround(FE_TONEAREST); break;
    }
}

/// install_rc + install_flush with ONE FPCR write. After every native call
/// both memos are forgotten (HostFpEnvironmentScope), and installing them
/// separately wrote FPCR twice -- fesetround, then the flush bits -- each a
/// serialising write, on the first guest FP instruction after every API call.
void install_class(int rc, bool ftz, bool daz, bool sse) noexcept {
#if defined(__aarch64__)
    const u64 want = flush_bits(ftz, daz, sse);
    const u32 key = static_cast<u32>(want);
    if (g_environment.applied_rc == rc && g_environment.applied_flush == key) {
        return;
    }
    // x86 RC: 0 nearest, 1 down, 2 up, 3 toward zero. FPCR.RMode: 0 nearest,
    // 1 toward +inf, 2 toward -inf, 3 toward zero.
    static constexpr u64 kRMode[4] = {0, 2, 1, 3};
    g_environment.applied_rc = rc;
    g_environment.applied_flush = key;
    ++g_environment.environment_epoch;
    u64 fpcr = __builtin_arm_rsr64("fpcr");
    fpcr = (fpcr & ~(kFpcrRMode | kFpcrFZ | kFpcrFIZ | kFpcrAH | kFpcrNEP)) |
           (kRMode[rc & 3] << 22) | want;
    __builtin_arm_wsr64("fpcr", fpcr);
#else
    install_rc(rc);
    install_flush(ftz, daz, sse);
#endif
}

}  // namespace

namespace {
/// Whether the FPCR installed under @p key serves guest @p mxcsr: DAZ (6),
/// RC (14:13) and FTZ (15) agree. Anything else leaves FPCR as it is.
bool environment_serves(u64 key, u32 mxcsr) noexcept {
    return key <= 0xFFFFFFFFull &&
           ((static_cast<u32>(key) ^ mxcsr) & 0xE040u) == 0;
}
}  // namespace

void apply_x87_rounding(u16 control_word) noexcept {
    g_environment.host_installed = false;
    g_environment.installed_sse_key = ~u64{0};
    mark_sse_environment_dirty();
    if (g_environment.owner != FpOwner::X87) {
        attribute_to_owner();
        g_environment.owner = FpOwner::X87;
    }
    const u32 rc = (control_word >> 10) & 3u;
    install_class(static_cast<int>(rc), false, false, /*sse=*/false);
    g_environment.installed_x87_rc = rc;
}

void apply_sse_rounding(u32 mxcsr) noexcept {
    g_environment.host_installed = false;
    g_environment.installed_x87_rc = kNoInstalledX87Rounding;
    if (!environment_serves(g_environment.installed_sse_key, mxcsr)) {
        mark_sse_environment_dirty();
    }
    if (g_environment.owner != FpOwner::Sse) {
        attribute_to_owner();
        g_environment.owner = FpOwner::Sse;
    }
    // MXCSR.RC is bits 14:13, and uses the same 0..3 encoding as FCW.RC.
    install_class(static_cast<int>((mxcsr >> 13) & 3u),
                  (mxcsr & 0x8000u) != 0, (mxcsr & 0x0040u) != 0,
                  /*sse=*/true);
    g_environment.installed_sse_key = mxcsr;
}

bool sse_alternate_nan_handling() noexcept {
#if defined(__aarch64__)
    return host_has_fiz() && !legacy_nan_gate();
#else
    return false;
#endif
}

const u64* installed_sse_environment_key() noexcept {
    return &g_environment.installed_sse_key;
}

const u32* installed_x87_rounding() noexcept { return &g_environment.installed_x87_rc; }

u32** sse_dirty_binding() noexcept { return &g_environment.sse_dirty; }

void mark_sse_environment_dirty() noexcept {
    if (g_environment.sse_dirty != nullptr) *g_environment.sse_dirty = 1;
}

void clear_sse_environment_dirty() noexcept {
    if (g_environment.sse_dirty != nullptr) *g_environment.sse_dirty = 0;
}

namespace {
void forget_rounding(FpEnvironmentState& thread) noexcept {
    ++thread.environment_epoch;
    thread.installed_sse_key = ~u64{0};
    thread.installed_x87_rc = kNoInstalledX87Rounding;
    if (thread.sse_dirty != nullptr) *thread.sse_dirty = 1;
    thread.applied_rc = -1;
    thread.applied_flush = 0xFFFFFFFFu;
}
}  // namespace

void forget_host_rounding() noexcept {
    g_environment.host_installed = false;
    forget_rounding(g_environment);
}

FpEnvironmentState& thread_fp_environment() noexcept { return g_environment; }

u16 harvest_x87_exceptions() noexcept {
    attribute_to_owner();
    const u16 out = g_environment.pending_x87;
    g_environment.pending_x87 = 0;
    return out;
}

u16 harvest_sse_exceptions() noexcept {
    attribute_to_owner();
    const u16 out = g_environment.pending_sse;
    g_environment.pending_sse = 0;
    return out;
}

void discard_sse_exceptions() noexcept {
    attribute_to_owner();
    g_environment.pending_sse = 0;
    mark_sse_environment_dirty();
}

void clear_host_fp_exceptions() noexcept {
    clear_host_exceptions();
    g_environment.pending_x87 = 0;
    g_environment.pending_sse = 0;
}

namespace {

// The control fields install_rc / install_flush write; everything else in the
// register is the platform's and is left alone.
#if defined(__aarch64__)
constexpr u64 kGuestControlMask =
    (u64{3} << 22) |  // RMode
    (u64{1} << 24) |  // FZ
    (u64{1} << 2) |   // NEP
    (u64{1} << 1) |   // AH
    (u64{1} << 0);    // FIZ
u64 read_host_control() noexcept { return __builtin_arm_rsr64("fpcr"); }
void write_host_control(u64 v) noexcept { __builtin_arm_wsr64("fpcr", v); }
#elif defined(__x86_64__)
constexpr u64 kGuestControlMask =
    0x6000u |  // RC
    0x8000u |  // FTZ
    0x0040u;   // DAZ
u64 read_host_control() noexcept { return _mm_getcsr(); }
void write_host_control(u64 v) noexcept { _mm_setcsr(static_cast<unsigned>(v)); }
#endif

}  // namespace

const bool& host_fp_environment_installed(const FpEnvironmentState& thread) noexcept {
    return thread.host_installed;
}

void install_host_fp_environment(FpEnvironmentState& thread) noexcept {
    if (thread.host_installed) return;
    if (thread.owner != FpOwner::Host) attribute_to_owner(thread);
#if defined(__aarch64__) || defined(__x86_64__)
    const u64 control = read_host_control();
    if ((control & kGuestControlMask) != 0) write_host_control(control & ~kGuestControlMask);
#if defined(__x86_64__)
    if (thread.applied_rc > 0) (void)std::fesetround(FE_TONEAREST);
#endif
#endif
    thread.owner = FpOwner::Host;
    forget_rounding(thread);
    thread.host_installed = true;
}

HostFpEnvironmentScope::HostFpEnvironmentScope(FpEnvironmentState& thread,
                                               const u16& control_word,
                                               const u32& mxcsr,
                                               Restore restore) noexcept
    : m_thread(thread), m_control_word(control_word), m_mxcsr(mxcsr),
      m_restore(restore) {
    if (restore == Restore::Immediately || m_thread.owner != FpOwner::Host) {
        attribute_to_owner(m_thread);
    }
    m_saved_rc = m_thread.applied_rc;
    m_saved_flush = m_thread.applied_flush;
    m_saved_sse_key = m_thread.installed_sse_key;
    m_saved_x87_rounding = m_thread.installed_x87_rc;
    m_saved_sse_dirty = m_thread.sse_dirty != nullptr ? *m_thread.sse_dirty : u32{1};
    m_saved_owner = static_cast<u8>(m_thread.owner);
    m_saved_host = m_thread.host_installed;
#if defined(__aarch64__) || defined(__x86_64__)
    m_saved_control = read_host_control();
    m_wrote_control = (m_saved_control & kGuestControlMask) != 0;
    if (m_wrote_control) {
        write_host_control(m_saved_control & ~kGuestControlMask);
    }
#if defined(__x86_64__)
    // fesetround also moved the host x87 control word's RC.
    if (m_saved_rc > 0) (void)std::fesetround(FE_TONEAREST);
#endif
#endif
    m_thread.owner = FpOwner::Host;
    forget_rounding(m_thread);
    m_thread.host_installed = true;
    m_epoch = m_thread.environment_epoch;
}

HostFpEnvironmentScope::~HostFpEnvironmentScope() {
    const bool untouched = m_thread.environment_epoch == m_epoch;
    const auto owner = static_cast<FpOwner>(m_saved_owner);
    if (untouched) {
#if defined(__aarch64__) && defined(__APPLE__)
        if (m_restore == Restore::OnGuestFpUse) {
            // Host-owned flags can stay in FPSR across native calls (AAPCS64).
            // The next guest FP use or status query discards them.
            return;
        }
#endif
        clear_host_exceptions();
#if defined(__aarch64__) || defined(__x86_64__)
        // Native code leaves FPCR as it found it (AAPCS64), so it still holds
        // what the constructor wrote. Reading it back would wait on that
        // serialising write.
        if (m_wrote_control) write_host_control(m_saved_control);
#if defined(__x86_64__)
        if (m_saved_rc > 0) {
            m_thread.applied_rc = -1;
            install_rc(m_saved_rc);
        }
#endif
#endif
        m_thread.applied_rc = m_saved_rc;
        m_thread.applied_flush = m_saved_flush;
        m_thread.installed_sse_key = m_saved_sse_key;
        m_thread.installed_x87_rc = m_saved_x87_rounding;
        m_thread.owner = owner;
        m_thread.host_installed = m_saved_host;
        // The exact environment is back, and so is the chain's trust in it,
        // unless the guest's MXCSR now asks for another one.
        if (m_thread.sse_dirty != nullptr) {
            *m_thread.sse_dirty =
                environment_serves(m_saved_sse_key, m_mxcsr) ? m_saved_sse_dirty : u32{1};
        }
        return;
    }
    // Something installed a guest mode during the call; the memo describes
    // it, not the caller's. Re-install the caller's class from its state.
    attribute_to_owner(m_thread);
    forget_rounding(m_thread);
    switch (owner) {
        case FpOwner::X87: apply_x87_rounding(m_control_word); break;
        case FpOwner::Sse: apply_sse_rounding(m_mxcsr); break;
        case FpOwner::None:
        case FpOwner::Host:
            m_thread.owner = owner;
            m_thread.host_installed = m_saved_host;
#if defined(__aarch64__) || defined(__x86_64__)
            write_host_control(m_saved_control);
#endif
            break;
    }
}

} // namespace vitreo::math
