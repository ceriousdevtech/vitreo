/// @file ntdll_crt_math.cpp
/// @brief ntdll.dll's math functions, the x86 compiler helpers (_alldiv
///        family, _chkstk / _alloca_probe*, _ftol*, _CI*, _libm_sse2_*) and
///        x64 _setjmp / _setjmpex / longjmp.
///        Contract: tests/winapi/ntdll/oracle/ntdll_crt_probe.c (m, x and j
///        rows) on Windows 10.0.26200.
///
/// Measured math rules (x86 and x64 alike unless noted):
///  * a NaN argument comes back quieted, sign and payload kept, errno EDOM;
///  * an invalid operation (sin/cos/tan of +-inf, sqrt/log of a negative,
///    pow of a negative base to a non-integer) gives the x87 indefinite
///    (FFF8...), errno EDOM; log(+-0) and pow overflow/pole give +-inf with
///    ERANGE;
///  * results are correctly rounded where Windows is (atan, tan: Vitreo's
///    exact:: refinements); x86 sin/cos follow the x87 FSIN/FCOS reduction.

#include "winapi/system/ntdll/ntdll_crt.hpp"
#include "winapi/system/ntdll/ntdll_crt_internal.hpp"

#include "core/math/x87_transcendental.hpp"
#include "winapi/msvcrt/math/crt_math_exact.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::ntdll_crt::detail {

namespace {

u64 bits_of(double d) { u64 b; std::memcpy(&b, &d, 8); return b; }
double from_bits(u64 b) { double d; std::memcpy(&d, &b, 8); return d; }
constexpr u64 kIndefinite = 0xFFF8000000000000ull;
double quiet(double x) { return from_bits(bits_of(x) | 0x0008000000000000ull); }

struct MathResult {
    double value;
    u32 err = 0;  // 0 = errno untouched
};

/// How a function's x86 build computes: the plain exports and _CI* run the
/// x87 code paths, _libm_sse2_* the SSE2 ones; x64 is all SSE2.
enum class Path { X64, X87, Sse2 };

MathResult one_arg(const char* name, double x, Path path, cpu::FpuState* fpu = nullptr) {
    const std::string n = name;
    if (std::isnan(x)) {
        // x64 fabs hands a NaN back bit for bit; everything else quiets it.
        if (n == "fabs" && path == Path::X64) return {x, kEDOM};
        if (n == "sqrt" && path == Path::Sse2) return {quiet(x)};
        return {quiet(x), kEDOM};
    }
    if (n == "fabs") return {std::fabs(x)};
    if (n == "ceil") return {std::ceil(x)};
    if (n == "floor") return {std::floor(x)};
    if (x == 0 && (n == "atan" || n == "tan" || n == "sin")) return {x};  // keeps -0
    if (n == "atan") return {exact::atan(x)};
    if (n == "sqrt") {
        if (x < 0) return {from_bits(kIndefinite), path == Path::Sse2 ? 0u : kEDOM};
        // x87 FSQRT rounds at the caller's precision control, then the
        // result is stored as a double (double rounding under 64-bit PC).
        if (path == Path::X87 && fpu != nullptr) return {fpu->sqrt_x87(cpu::Float80(x)).to_double()};
        return {std::sqrt(x)};
    }
    if (n == "log") {
        if (x == 0) return {-HUGE_VAL, kERANGE};
        if (x < 0) return {from_bits(kIndefinite), kEDOM};
        return {std::log(x)};
    }
    if (std::isinf(x)) return {from_bits(kIndefinite), kEDOM};  // sin, cos, tan
    const bool x87 = path == Path::X87 && !math::x87_trig_out_of_range(x);
    if (path != Path::X64 && math::x87_trig_out_of_range(x)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!%s (x86): |x| >= 2^63 uses Windows' own "
                                 "argument reduction, not modelled; result is the exact one\n", name);
        }
    }
    // _libm_sse2_sin/cos compute small arguments themselves and hand large
    // ones to the x87 code (measured: identical results from 1e16 up;
    // accurate SSE2 results below 65536; the switch point between 65536 and
    // 85000 is not pinned down, 65536 is used).
    const bool via_x87 = x87 || (path == Path::Sse2 && std::fabs(x) >= 65536.0 &&
                                 !math::x87_trig_out_of_range(x));
    if (n == "tan") return {via_x87 ? math::x87_tan(x) : exact::tan(x)};
    if (n == "sin") return {via_x87 ? math::x87_sin(x) : std::sin(x)};
    if (n == "cos") return {via_x87 ? math::x87_cos(x) : std::cos(x)};
    return {x};
}

MathResult pow_r(double x, double y, bool x86) {
    if (std::isnan(x) || std::isnan(y)) {
        // x64: pow(1, NaN) and pow(NaN, 0) are 1; the x86 build propagates.
        if (!x86 && x == 1.0) return {1.0};
        if (!x86 && y == 0.0) return {1.0};
        return {quiet(std::isnan(x) ? x : y), kEDOM};
    }
    const double r = std::pow(x, y);
    if (std::isnan(r)) return {from_bits(kIndefinite), kEDOM};
    if (std::isinf(r) && std::isfinite(x) && std::isfinite(y)) return {r, kERANGE};
    return {r};
}

MathResult atan2_r(double y, double x, bool x86) {
    if (std::isnan(y) || std::isnan(x)) return {quiet(std::isnan(y) ? y : x), kEDOM};
    // x86 (x87 FPATAN path): both infinite is an invalid operation.
    if (x86 && std::isinf(y) && std::isinf(x)) return {from_bits(kIndefinite), kEDOM};
    return {std::atan2(y, x)};
}

double xmm0(Marshaler& m) { return from_bits(m.cpu()->sse.xmm[0].u64_[0]); }
void set_xmm0(Marshaler& m, double v) {
    m.cpu()->sse.xmm[0].u64_[0] = bits_of(v);
    m.cpu()->sse.xmm[0].u64_[1] = 0;
}
/// A double result: XMM0 on x64, ST(0) on x86.
void ret_double(Marshaler& m, double v) {
    if (m.cpu_is_64bit()) set_xmm0(m, v);
    else (void)m.cpu()->fpu.push(cpu::Float80(v));
}
double arg_double(Marshaler& m, usize index) {
    if (m.cpu_is_64bit()) return from_bits(m.cpu()->sse.xmm[index].u64_[0]);
    return m.arg_f64(index * 2);
}

void add(DllExports& e, const char* name, std::function<void(Marshaler&)> h, u16 stdcall = 0) {
    e.entries.push_back(ExportEntry{name, 0,
        [h = std::move(h)](Marshaler& m) { if (m.has_cpu()) guarded(m, [&] { h(m); }); }, stdcall});
}

/// x87 FISTP of ST(0) to 64 bits with truncation: out of range and NaN give
/// the integer indefinite 0x8000000000000000 (measured _ftol / _ftol2 /
/// _ftol2_sse alike, which all return EDX:EAX).
u64 ftol64(double v) {
    if (std::isnan(v)) return 0x8000000000000000ull;
    const double t = std::trunc(v);
    if (t >= 9223372036854775808.0 || t < -9223372036854775808.0) return 0x8000000000000000ull;
    return static_cast<u64>(static_cast<i64>(t));
}

// ---- x64 setjmp / longjmp ---------------------------------------------------
// _JUMP_BUFFER (setjmp.h, x64): Frame, Rbx, Rsp, Rbp, Rsi, Rdi, R12..R15,
// Rip, MxCsr (u32), FpCsr (u16), Spare (u16, untouched), Xmm6..Xmm15 (16
// bytes each, from offset 0x60).
constexpr u64 kJbFrame = 0x00, kJbRbx = 0x08, kJbRsp = 0x10, kJbRbp = 0x18, kJbRsi = 0x20,
              kJbRdi = 0x28, kJbR12 = 0x30, kJbRip = 0x50, kJbMxcsr = 0x58, kJbFpcsr = 0x5C,
              kJbXmm6 = 0x60;

}  // namespace

void add_math_exports(DllExports& exports, bool is64) {
    const bool x86 = !is64;
    for (const char* name : {"atan", "ceil", "cos", "fabs", "floor", "log", "sin", "sqrt", "tan"}) {
        add(exports, name, [name, x86](Marshaler& m) {
            const MathResult r = one_arg(name, arg_double(m, 0), x86 ? Path::X87 : Path::X64, &m.cpu()->fpu);
            if (r.err) set_errno(m, r.err);
            ret_double(m, r.value);
        });
    }
    add(exports, "pow", [x86](Marshaler& m) {
        const MathResult r = pow_r(arg_double(m, 0), arg_double(m, 1), x86);
        if (r.err) set_errno(m, r.err);
        ret_double(m, r.value);
    });
    add(exports, "atan2", [x86](Marshaler& m) {
        const MathResult r = atan2_r(arg_double(m, 0), arg_double(m, 1), x86);
        if (r.err) set_errno(m, r.err);
        ret_double(m, r.value);
    });

    if (is64) {
        // int _setjmp(jmp_buf, void* frame) / _setjmpex: record the caller's
        // non-volatile state; RSP/RIP are the caller's after the return.
        for (const char* name : {"_setjmp", "_setjmpex"}) {
            add(exports, name, [](Marshaler& m) {
                Mem g(m);
                auto& cpu = *m.cpu();
                const GuestAddr jb = m.arg(0);
                const u64 rsp = cpu.gpr.rsp;
                const u64 ret = g.r64(rsp);
                g.w64(jb + kJbFrame, m.arg(1));
                g.w64(jb + kJbRbx, cpu.gpr.rbx);
                g.w64(jb + kJbRsp, rsp + 8);
                g.w64(jb + kJbRbp, cpu.gpr.rbp);
                g.w64(jb + kJbRsi, cpu.gpr.rsi);
                g.w64(jb + kJbRdi, cpu.gpr.rdi);
                const u64 hi[4] = {cpu.gpr.r12, cpu.gpr.r13, cpu.gpr.r14, cpu.gpr.r15};
                for (int i = 0; i < 4; ++i) g.w64(jb + kJbR12 + 8 * i, hi[i]);
                g.w64(jb + kJbRip, ret);
                g.w32(jb + kJbMxcsr, cpu.sse.mxcsr);
                g.w16(jb + kJbFpcsr, cpu.fpu.control_word);
                for (int i = 0; i < 10; ++i) {
                    g.w64(jb + kJbXmm6 + 16 * i, cpu.sse.xmm[6 + i].u64_[0]);
                    g.w64(jb + kJbXmm6 + 16 * i + 8, cpu.sse.xmm[6 + i].u64_[1]);
                }
                m.set_return(0);
            });
        }
        // void longjmp(jmp_buf, int value): a value of 0 returns 1. A nonzero
        // Frame asks for an unwind of the frames in between (RtlUnwindEx with
        // STATUS_LONGJUMP), which Vitreo does not implement here.
        add(exports, "longjmp", [](Marshaler& m) {
            Mem g(m);
            auto& cpu = *m.cpu();
            const GuestAddr jb = m.arg(0);
            u32 value = static_cast<u32>(m.arg(1));
            if (value == 0) value = 1;
            if (g.r64(jb + kJbFrame) != 0) {
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!longjmp: jmp_buf.Frame != 0 "
                                         "(unwinding through RtlUnwindEx); restoring without "
                                         "running termination handlers\n");
                }
            }
            cpu.gpr.rbx = g.r64(jb + kJbRbx);
            cpu.gpr.rbp = g.r64(jb + kJbRbp);
            cpu.gpr.rsi = g.r64(jb + kJbRsi);
            cpu.gpr.rdi = g.r64(jb + kJbRdi);
            cpu.gpr.r12 = g.r64(jb + kJbR12);
            cpu.gpr.r13 = g.r64(jb + kJbR12 + 8);
            cpu.gpr.r14 = g.r64(jb + kJbR12 + 16);
            cpu.gpr.r15 = g.r64(jb + kJbR12 + 24);
            for (int i = 0; i < 10; ++i) {
                cpu.sse.xmm[6 + i].u64_[0] = g.r64(jb + kJbXmm6 + 16 * i);
                cpu.sse.xmm[6 + i].u64_[1] = g.r64(jb + kJbXmm6 + 16 * i + 8);
            }
            cpu.sse.mxcsr = g.r32(jb + kJbMxcsr);
            cpu.fpu.control_word = g.r16(jb + kJbFpcsr);
            // A control transfer: resume at Rip with Rsp and the restored
            // non-volatile registers (the dispatcher keeps them as set).
            cpu.gpr.rsp = g.r64(jb + kJbRsp);
            cpu.rip = g.r64(jb + kJbRip);
            cpu.gpr.rax = value;
            cpu.thunk_sets_fp_control = true;
            cpu.thunk_control_transfer = true;
        });
        return;
    }

    // ---- x86 only ----
    // _CI*: argument(s) on the x87 stack (two-argument forms: x in ST(1), y in
    // ST(0), popped once), result in ST(0).
    for (const char* name : {"_CIcos", "_CIlog", "_CIsin", "_CIsqrt"}) {
        const char* base = name + 3;
        add(exports, name, [base](Marshaler& m) {
            auto& fpu = m.cpu()->fpu;
            const MathResult r = one_arg(base, fpu.get_st(0).to_double(), Path::X87, &fpu);
            if (r.err) set_errno(m, r.err);
            fpu.set_st(0, cpu::Float80(r.value));
        });
    }
    add(exports, "_CIpow", [](Marshaler& m) {
        auto& fpu = m.cpu()->fpu;
        const double y = fpu.get_st(0).to_double();
        const double x = fpu.get_st(1).to_double();
        (void)fpu.pop();
        const MathResult r = pow_r(x, y, true);
        if (r.err) set_errno(m, r.err);
        fpu.set_st(0, cpu::Float80(r.value));
    });
    // _libm_sse2_*_precise: argument and result in XMM0.
    for (const char* name : {"_libm_sse2_cos_precise", "_libm_sse2_sin_precise", "_libm_sse2_sqrt_precise"}) {
        const char* base = std::strcmp(name, "_libm_sse2_cos_precise") == 0 ? "cos"
                         : std::strcmp(name, "_libm_sse2_sin_precise") == 0 ? "sin" : "sqrt";
        add(exports, name, [base](Marshaler& m) {
            const MathResult r = one_arg(base, xmm0(m), Path::Sse2);
            if (r.err) set_errno(m, r.err);
            set_xmm0(m, r.value);
        });
    }
    for (const char* name : {"_ftol", "_ftol2", "_ftol2_sse"}) {
        add(exports, name, [](Marshaler& m) {
            auto& fpu = m.cpu()->fpu;
            const double v = fpu.get_st(0).to_double();
            (void)fpu.pop();
            m.set_return_i64(ftol64(v));
        });
    }
    // 64-bit arithmetic helpers: stdcall, two 64-bit stack arguments, result
    // in EDX:EAX (the _dvrm forms also return the remainder in EBX:ECX).
    struct Div { const char* name; bool is_signed; int kind; };  // 0 div, 1 rem, 2 both, 3 mul
    for (const Div d : {Div{"_alldiv", true, 0}, {"_allrem", true, 1}, {"_aulldiv", false, 0},
                        {"_aullrem", false, 1}, {"_alldvrm", true, 2}, {"_aulldvrm", false, 2},
                        {"_allmul", false, 3}}) {
        add(exports, d.name, [d](Marshaler& m) {
            usize i = 0;
            const u64 a = arg_q(m, i);
            const u64 b = arg_q(m, i);
            if (d.kind == 3) return m.set_return_i64(a * b);
            if (b == 0) {
                auto& pr = m.cpu()->pending_raise;
                pr.active = true;
                pr.from_helper = false;
                pr.code = 0xC0000094u;  // STATUS_INTEGER_DIVIDE_BY_ZERO
                pr.flags = 0;
                pr.num_args = 0;
                return;
            }
            u64 q, r;
            if (d.is_signed) {
                // Magnitudes divided unsigned, signs applied after (so
                // INT64_MIN / -1 is INT64_MIN, no overflow trap).
                const bool na = static_cast<i64>(a) < 0, nb = static_cast<i64>(b) < 0;
                const u64 ua = na ? ~a + 1 : a, ub = nb ? ~b + 1 : b;
                q = ua / ub;
                r = ua % ub;
                if (na != nb) q = ~q + 1;
                if (na) r = ~r + 1;
            } else {
                q = a / b;
                r = a % b;
            }
            if (d.kind == 2) {
                // EBX is non-volatile, so the dispatcher would put it back:
                // return to the caller here instead (stdcall, 16 bytes).
                Mem g(m);
                auto& cpu = *m.cpu();
                const u32 esp = static_cast<u32>(cpu.gpr.rsp);
                cpu.rip = g.r32(esp);
                cpu.gpr.rsp = esp + 4 + 16;
                cpu.gpr.rcx = static_cast<u32>(r);
                cpu.gpr.rbx = static_cast<u32>(r >> 32);
                cpu.gpr.rax = static_cast<u32>(q);
                cpu.gpr.rdx = static_cast<u32>(q >> 32);
                cpu.thunk_control_transfer = true;
                return;
            }
            m.set_return_i64(d.kind == 1 ? r : q);
        }, 16);
    }
    // Shifts: value in EDX:EAX, count in CL (only CL: 0x100 shifts by 0); a
    // count of 64 or more gives 0 (or the sign for _allshr).
    for (const int kind : {0, 1, 2}) {
        add(exports, kind == 0 ? "_allshl" : kind == 1 ? "_allshr" : "_aullshr", [kind](Marshaler& m) {
            auto& gpr = m.cpu()->gpr;
            const u64 v = (static_cast<u64>(static_cast<u32>(gpr.rdx)) << 32) | static_cast<u32>(gpr.rax);
            const u32 c = static_cast<u8>(gpr.rcx);
            u64 r;
            if (kind == 0) r = c >= 64 ? 0 : v << c;
            else if (kind == 1) r = static_cast<u64>(static_cast<i64>(v) >> (c >= 64 ? 63 : c));
            else r = c >= 64 ? 0 : v >> c;
            m.set_return_i64(r);
        });
    }
    // _chkstk / _alloca_probe(EAX = size): probe the pages and return with
    // ESP lowered by the size (_alloca_probe_16 / _8 then align ESP down to
    // 16 / 8). The return address moves with the stack.
    struct Probe { const char* name; u32 align; };
    for (const Probe pr : {Probe{"_chkstk", 1}, {"_alloca_probe", 1}, {"_alloca_probe_16", 16},
                           {"_alloca_probe_8", 8}}) {
        const u32 align = pr.align;
        add(exports, pr.name, [align](Marshaler& m) {
            Mem g(m);
            auto& gpr = m.cpu()->gpr;
            const u32 esp = static_cast<u32>(gpr.rsp);
            const u32 ret = g.r32(esp);
            const u32 caller = esp + 4;
            u32 target = caller - static_cast<u32>(gpr.rax);
            if (align > 1) target &= ~(align - 1);
            // Touch every page between the old and new stack tops, top down.
            for (u32 p = caller & ~0xFFFu; p > target; p -= 0x1000) {
                (void)g.r8(p - 0x1000 > target ? p - 0x1000 : target);
            }
            g.w32(target - 4, ret);
            gpr.rsp = target - 4;
        });
    }
}

}  // namespace vitreo::winapi::ntdll_crt::detail
