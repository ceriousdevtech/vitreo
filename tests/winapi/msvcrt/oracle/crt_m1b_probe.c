// The C99 <math.h> family Vitreo slice B adds (rint/nearbyint/lrint/llrint,
// remainder/remquo, lround/llround, scalbn/scalbln, fma, fdim, logb/ilogb,
// erf/erfc, tgamma, the long-double aliases, nanl, _hypotf, frexpf) on real
// Windows msvcrt.dll AND ucrtbase.dll, x86 and x64.
//
// Every call goes through an assembly stub that (1) clears the x87 and SSE
// exception flags, (2) passes the arguments exactly as the ABI does (x86
// cdecl stack slots; x64 RCX/RDX/R8/R9 and XMM0-3 loaded from the same slot),
// (3) reads FSW and MXCSR immediately after the call, before the caller does
// any FP work, and (4) on x86 stores ST(0) as the full 80-bit value, so extra
// precision would be visible. The rounding mode is installed straight into the
// hardware (FLDCW / LDMXCSR): the CRT reads the hardware (crt_fpctrl_probe).
//
// Modes: 0-3 both units RC = 0 near, 1 down, 2 up, 3 chop; 4 x87 down + SSE
// near; 5 x87 chop + SSE near; 6 SSE down + x87 near; 7 SSE chop + x87 near.
// FCW = 0x027F | RC << 10, MXCSR = 0x1F80 | RC << 13.
//
// A user _matherr is installed through each DLL's __setusermatherr; it
// records the exception type and name and returns 0 (errno then set as usual).
//
//   i686-w64-mingw32-gcc   -O0 -o crt_m1b_32.exe crt_m1b_probe.c
//   x86_64-w64-mingw32-gcc -O0 -o crt_m1b_64.exe crt_m1b_probe.c
//   scp -4 crt_m1b_32.exe crt_m1b_64.exe winoracle:C:/vprobe/
//   ssh -4 winoracle 'C:\vprobe\crt_m1b_32.exe' > crt_m1b_probe32.expected
//   ssh -4 winoracle 'C:\vprobe\crt_m1b_64.exe' > crt_m1b_probe64.expected
//   python3 gen_crt_m1b_oracle.py   (writes ../crt_m1b_oracle.inc)
//
// Rows (tab-separated, hex; dll 0 = msvcrt.dll, 1 = ucrtbase.dll):
//   b <sizeof(void*)>
//   e <dll> <name> <1 exported | 0 not>
//   s <index> <nanl argument bytes as one hex string, NUL excluded>
//   r <dll> <name> <mode> <a0> <a1> <a2> <result> <aux> <errno> <fsw> <mxcsr> <matherr type> <matherr name|->
//     result: x64 = RAX (integer kinds) / XMM0 low 64 bits (double) / low 32 (float);
//             x86 = EDX:EAX (integer kinds) / ST(0) as 20 hex digits: exponent+sign, mantissa.
//     aux: the int remquo/frexpf stores (5e5e5e5e if untouched), else 0.
//     errno: preset to 1234. fsw: FSW & 0x3f. mxcsr: MXCSR & 0x3f.
#include <windows.h>
#include <stdint.h>
#include <string.h>

enum Kind { D_D, F_F, D_DD, F_FF, D_DDP, F_FFP, L_D, L_F, LL_D, LL_F, I_D, I_F, D_DI, F_FI, D_DDD, F_FFF, D_S, F_FP };
#define ALL4 0x0f
#define SPLIT 0xff
#define M03 0x09
#define M02 0x05
#define M0 0x01
struct Fn { const char* name; int kind; int modes; };
static const struct Fn fns[] = {
    {"rint", D_D, SPLIT}, {"rintl", D_D, SPLIT}, {"nearbyint", D_D, SPLIT}, {"nearbyintl", D_D, SPLIT},
    {"rintf", F_F, SPLIT}, {"nearbyintf", F_F, SPLIT},
    {"lrint", L_D, SPLIT}, {"lrintl", L_D, SPLIT}, {"lrintf", L_F, SPLIT},
    {"llrint", LL_D, SPLIT}, {"llrintl", LL_D, SPLIT}, {"llrintf", LL_F, SPLIT},
    {"lround", L_D, M03}, {"lroundl", L_D, M03}, {"lroundf", L_F, M03},
    {"llround", LL_D, M03}, {"llroundl", LL_D, M03}, {"llroundf", LL_F, M03},
    {"roundl", D_D, M03}, {"truncl", D_D, M03}, {"logb", D_D, M03}, {"logbl", D_D, M03},
    {"ilogb", I_D, M03}, {"ilogbl", I_D, M03}, {"ilogbf", I_F, M03},
    {"remainderf", F_FF, M03}, {"remainderl", D_DD, M03}, {"copysignl", D_DD, M03},
    {"remquo", D_DDP, M03}, {"remquol", D_DDP, M03}, {"remquof", F_FFP, M03},
    {"fdim", D_DD, ALL4}, {"fdiml", D_DD, ALL4}, {"_hypotf", F_FF, M02},
    {"scalbn", D_DI, ALL4}, {"scalbnl", D_DI, ALL4}, {"scalbln", D_DI, ALL4}, {"scalblnl", D_DI, ALL4},
    {"scalbnf", F_FI, ALL4}, {"scalblnf", F_FI, ALL4},
    {"fma", D_DDD, ALL4}, {"fmal", D_DDD, ALL4}, {"fmaf", F_FFF, ALL4},
    {"erf", D_D, M02}, {"erfl", D_D, M02}, {"erff", F_F, M02},
    {"erfc", D_D, M02}, {"erfcl", D_D, M02}, {"erfcf", F_F, M02},
    {"tgamma", D_D, M02}, {"tgammal", D_D, M02}, {"tgammaf", F_F, M02},
    {"acoshl", D_D, M02}, {"asinhl", D_D, M02}, {"atanhl", D_D, M02}, {"cbrtl", D_D, M02},
    {"exp2l", D_D, M02}, {"expm1l", D_D, M02}, {"log1pl", D_D, M02}, {"log2l", D_D, M02},
    {"nanl", D_S, M0}, {"frexpf", F_FP, M03},
};
static const int32_t scal_n[] = {0, 1, -1, 1023, 1024, -1022, -1074, -1075, -1076, 2098, -2098, 0x7fffffff, (int32_t)0x80000000};
static const char* const nanl_args[] = {"", "1", "0x123", "abc", "-1", "ffffffffffffffffffff", "0x7ffffffffffff", "  12", "nan(1)", "0X8000000000000", "08"};
static const uint64_t dlist[] = {0x0000000000000000ull, 0x8000000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull, 0x3fe0000000000000ull, 0xbfe0000000000000ull, 0x3ff8000000000000ull, 0xbff8000000000000ull, 0x4004000000000000ull, 0xc004000000000000ull, 0x400d99999999999aull, 0xc00d99999999999aull, 0x3fdfffffffffffffull, 0x432fffffffffffffull, 0xc32fffffffffffffull, 0x4330000000000000ull, 0x4330000000000001ull, 0x7e37e43c8800759cull, 0xfe37e43c8800759cull, 0x41dfffffffe00000ull, 0x41e0000000000000ull, 0xc1e0000000100000ull, 0xc1e0000000200000ull, 0xc1e0000000000000ull, 0x41dfffffffc00000ull, 0x43e0000000000000ull, 0xc3e0000000000000ull, 0x43dfffffffffffffull, 0xc3e0000000000001ull, 0x0000000000000001ull, 0x8000143fcc95c9fcull, 0x0010000000000000ull, 0x7fefffffffffffffull, 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x3fb999999999999aull, 0x4000000000000000ull, 0x4008000000000000ull, 0x4020000000000000ull, 0xc03b000000000000ull, 0x4018000000000000ull, 0x403b000000000000ull, 0x403e000000000000ull, 0xc03e000000000000ull, 0x4065700000000000ull, 0x4065800000000000ull, 0xc065500000000000ull, 0xc067d00000000000ull, 0x3ddb7cdfd9d7bdbbull, 0x3fefae147ae147aeull, 0x4086300000000000ull, 0x4090000000000000ull, 0xc090ca0000000000ull, 0xc090cc0000000000ull, 0xbfe8000000000000ull, 0xc085e00000000000ull, 0xc086240000000000ull, 0xc08749999999999aull, 0xc087500000000000ull, 0x01a56e1fc2f8f359ull, 0xc066900000000000ull, 0x403a99999999999aull, 0x403b400000000000ull, 0x7ff8000000000000ull, 0xfff8000000000000ull, 0x7ff8000000012345ull, 0x7ff0000000000001ull};
static const uint32_t flist[] = {0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x3f000000u, 0xbf000000u, 0x3fc00000u, 0xbfc00000u, 0x40200000u, 0xc0200000u, 0x406ccccdu, 0xc06ccccdu, 0x3effffffu, 0x4affffffu, 0xcaffffffu, 0x4b000000u, 0x7149f2cau, 0xf149f2cau, 0x4effffffu, 0x4f000000u, 0xcf000000u, 0xcf000001u, 0x5f000000u, 0xdf000000u, 0x5effffffu, 0x00000001u, 0x800bfa5au, 0x00800000u, 0x7f7fffffu, 0x7f800000u, 0xff800000u, 0x3dcccccdu, 0x40000000u, 0x40400000u, 0xc1d80000u, 0x40c00000u, 0x41200000u, 0x420e0000u, 0x42100000u, 0xbf000000u, 0xc22a0000u, 0x3f7d70a4u, 0x3727c5acu, 0x7fc00000u, 0xffc00000u, 0x7fc01234u, 0x7f800001u};
static const uint64_t ddlist[][2] = {{0x4014000000000000ull, 0x4008000000000000ull}, {0xc014000000000000ull, 0x4008000000000000ull}, {0x4014000000000000ull, 0xc008000000000000ull}, {0x4014000000000000ull, 0x4000000000000000ull}, {0x4008000000000000ull, 0x4000000000000000ull}, {0xc01c000000000000ull, 0x4000000000000000ull}, {0x401c000000000000ull, 0xc000000000000000ull}, {0x3ff0000000000000ull, 0x0000000000000000ull}, {0x7ff0000000000000ull, 0x3ff0000000000000ull}, {0x3ff0000000000000ull, 0x7ff0000000000000ull}, {0x0000000000000000ull, 0x3ff0000000000000ull}, {0x8000000000000000ull, 0x3ff0000000000000ull}, {0x7e37e43c8800759cull, 0x01a56e1fc2f8f359ull}, {0xfe37e43c8800759cull, 0x4008000000000000ull}, {0x4018000000000000ull, 0xc010000000000000ull}, {0x0000000000000001ull, 0x0000000000000002ull}, {0x3ff8000000000000ull, 0x3fe0000000000000ull}, {0x4008000000000000ull, 0x3ff0000000000000ull}, {0x3ff0000000000000ull, 0x4008000000000000ull}, {0x7ff0000000000000ull, 0x7ff0000000000000ull}, {0x7fefffffffffffffull, 0xffefffffffffffffull}, {0x3ff0000000000000ull, 0x8000000000000000ull}, {0x8000000000000000ull, 0x8000000000000000ull}, {0x3fb999999999999aull, 0x3fd3333333333333ull}, {0x7ff8000000000000ull, 0x3ff0000000000000ull}, {0x3ff0000000000000ull, 0xfff8000000012345ull}, {0x7ff0000000000001ull, 0x4000000000000000ull}, {0xfff8000000000000ull, 0x3ff0000000000000ull}, {0xbff0000000000000ull, 0x7ff8000000000000ull}, {0x7ff0000000000000ull, 0x7ff8000000000000ull}, {0x7ff8000000000000ull, 0x7ff0000000000000ull}, {0x7ff0000000000001ull, 0x7ff0000000000000ull}, {0x7ff0000000000001ull, 0x7ff0000000000002ull}, {0xfff8000000000000ull, 0x7ff8000000000aaaull}};
static const uint32_t fflist[][2] = {{0x40a00000u, 0x40400000u}, {0xc0a00000u, 0x40400000u}, {0x40a00000u, 0xc0400000u}, {0x40a00000u, 0x40000000u}, {0x40400000u, 0x40000000u}, {0xc0e00000u, 0x40000000u}, {0x40e00000u, 0xc0000000u}, {0x3f800000u, 0x00000000u}, {0x7f800000u, 0x3f800000u}, {0x3f800000u, 0x7f800000u}, {0x00000000u, 0x3f800000u}, {0x80000000u, 0x3f800000u}, {0x7149f2cau, 0x0da24260u}, {0xf149f2cau, 0x40400000u}, {0x40c00000u, 0xc0800000u}, {0x00000001u, 0x00000002u}, {0x3fc00000u, 0x3f000000u}, {0x40400000u, 0x3f800000u}, {0x3f800000u, 0x40400000u}, {0x7f800000u, 0x7f800000u}, {0x7f7fffffu, 0xff7fffffu}, {0x3f800000u, 0x80000000u}, {0x80000000u, 0x80000000u}, {0x3dcccccdu, 0x3e99999au}, {0x7fc00000u, 0x3f800000u}, {0x3f800000u, 0xffc01234u}, {0x7f800001u, 0x40000000u}, {0xffc00000u, 0x3f800000u}, {0xbf800000u, 0x7fc00000u}, {0x7f7fc99eu, 0x7f7fc99eu}, {0x00000001u, 0x00000001u}, {0x40400000u, 0x40800000u}, {0x7f800000u, 0x7fc00000u}, {0x7fc00000u, 0x7f800000u}, {0x7f800001u, 0x7f800000u}, {0x7f800001u, 0x7f800002u}, {0xffc00000u, 0x7fc00aaau}};
static const uint64_t dddlist[][3] = {{0x3ff0000000000000ull, 0x3ff0000000000000ull, 0x3ff0000000000000ull}, {0x3ff0000000000001ull, 0x3ff0000000000001ull, 0xbff0000000000000ull}, {0x3fb999999999999aull, 0x4024000000000000ull, 0xbff0000000000000ull}, {0x7fefffffffffffffull, 0x4000000000000000ull, 0xffefffffffffffffull}, {0x7ff0000000000000ull, 0x0000000000000000ull, 0x3ff0000000000000ull}, {0x0000000000000000ull, 0x7ff0000000000000ull, 0x7ff8000000000000ull}, {0x3ff0000000000000ull, 0x3ff0000000000000ull, 0x7ff8000000000000ull}, {0x7ff8000000000000ull, 0x0000000000000000ull, 0x7ff0000000000000ull}, {0x8000000000000000ull, 0x0000000000000000ull, 0x0000000000000000ull}, {0x3ff0000000000000ull, 0xbff0000000000000ull, 0x3ff0000000000000ull}, {0x0010000000000000ull, 0x3cb0000000000000ull, 0x0000000000000000ull}, {0x0010000000000000ull, 0x3ca8000000000000ull, 0x0000000000000000ull}, {0x7fefffffffffffffull, 0x7fefffffffffffffull, 0x0000000000000000ull}, {0x7fe1ccf385ebc8a0ull, 0x4024000000000000ull, 0xfff0000000000000ull}, {0x7ff0000000000000ull, 0x3ff0000000000000ull, 0xfff0000000000000ull}, {0x8000000000000000ull, 0x8000000000000000ull, 0x8000000000000000ull}, {0x4008000000000000ull, 0x3fd5555555555555ull, 0xbff0000000000000ull}, {0x3ff8000000000000ull, 0x0000000000000001ull, 0x0000000000000000ull}, {0x7ff8000000000aaaull, 0xfff8000000000bbbull, 0x3ff0000000000000ull}, {0x3ff0000000000000ull, 0x7ff8000000000aaaull, 0xfff8000000000bbbull}, {0x7ff8000000000aaaull, 0x3ff0000000000000ull, 0xfff8000000000bbbull}, {0x7ff0000000000001ull, 0xfff8000000000bbbull, 0x3ff0000000000000ull}, {0x7ff8000000000aaaull, 0x7ff0000000000001ull, 0x3ff0000000000000ull}, {0x3ff0000000000000ull, 0x3ff0000000000000ull, 0x7ff0000000000001ull}, {0x7ff0000000000000ull, 0x0000000000000000ull, 0x7ff0000000000001ull}, {0x7ff0000000000001ull, 0x0000000000000000ull, 0x0000000000000000ull}, {0xfff8000000000bbbull, 0x7ff0000000000000ull, 0x0000000000000000ull}};
static const uint32_t ffflist[][3] = {{0x3f800000u, 0x3f800000u, 0x3f800000u}, {0x3f800001u, 0x3f800001u, 0xbf800000u}, {0x3dcccccdu, 0x41200000u, 0xbf800000u}, {0x7f7fffffu, 0x40000000u, 0xff7fffffu}, {0x7f800000u, 0x00000000u, 0x3f800000u}, {0x00000000u, 0x7f800000u, 0x7fc00000u}, {0x3f800000u, 0x3f800000u, 0x7fc00000u}, {0x7fc00000u, 0x00000000u, 0x7f800000u}, {0x80000000u, 0x00000000u, 0x00000000u}, {0x3f800000u, 0xbf800000u, 0x3f800000u}, {0x00800000u, 0x34000000u, 0x00000000u}, {0x00800000u, 0x33c00000u, 0x00000000u}, {0x7f7fffffu, 0x7f7fffffu, 0x00000000u}, {0x7e967699u, 0x41200000u, 0xff800000u}, {0x7f800000u, 0x3f800000u, 0xff800000u}, {0x80000000u, 0x80000000u, 0x80000000u}, {0x40400000u, 0x3eaaaaabu, 0xbf800000u}, {0x3fc00000u, 0x00000001u, 0x00000000u}, {0x7fc00aaau, 0xffc00bbbu, 0x3f800000u}, {0x3f800000u, 0x7fc00aaau, 0xffc00bbbu}, {0x7fc00aaau, 0x3f800000u, 0xffc00bbbu}, {0x7f800001u, 0xffc00bbbu, 0x3f800000u}, {0x7fc00aaau, 0x7f800001u, 0x3f800000u}, {0x3f800000u, 0x3f800000u, 0x7f800001u}, {0x7f800000u, 0x00000000u, 0x7f800001u}, {0x7f800001u, 0x00000000u, 0x00000000u}, {0xffc00bbbu, 0x7f800000u, 0x00000000u}};
static const uint64_t sdx[] = {0x3ff0000000000000ull, 0xbff0000000000000ull, 0x0000000000000000ull, 0x8000000000000000ull, 0x7ff0000000000000ull, 0x3ff8000000000000ull, 0x7fefffffffffffffull, 0x0000000000000001ull, 0x0010000000000000ull, 0x3ff0000000000001ull, 0x4008000000000000ull, 0x7FF8000000012345ull, 0x7FF0000000000001ull, 0xFFF0000000000003ull};
static const uint32_t sfx[] = {0x3f800000u, 0xbf800000u, 0x00000000u, 0x80000000u, 0x7f800000u, 0x3fc00000u, 0x7f7fffffu, 0x00000001u, 0x00800000u, 0x3f800001u, 0x40400000u, 0x7FC01234u, 0x7F800001u, 0xFF800003u};
#if defined(__x86_64__)
void vcall64(void* fn, const uint64_t* slots, uint64_t* out);
__asm__(
    ".text\n.globl vcall64\nvcall64:\n"
    "pushq %rbx\npushq %rsi\npushq %rdi\nsubq $48, %rsp\n"
    "movq %rcx, %rbx\nmovq %rdx, %rsi\nmovq %r8, %rdi\n"
    "fnclex\nstmxcsr 32(%rsp)\nandl $0xFFFFFFC0, 32(%rsp)\nldmxcsr 32(%rsp)\n"
    "movq 0(%rsi), %rcx\nmovq 8(%rsi), %rdx\nmovq 16(%rsi), %r8\nmovq 24(%rsi), %r9\n"
    "movq 0(%rsi), %xmm0\nmovq 8(%rsi), %xmm1\nmovq 16(%rsi), %xmm2\nmovq 24(%rsi), %xmm3\n"
    "call *%rbx\n"
    "movq %rax, 0(%rdi)\nmovq %xmm0, 8(%rdi)\nstmxcsr 16(%rdi)\nfnstsw 24(%rdi)\n"
    "addq $48, %rsp\npopq %rdi\npopq %rsi\npopq %rbx\nret\n");
#else
void vcall32(void* fn, const uint32_t* args, int n, uint32_t* out, int fpret);
__asm__(
    ".text\n.globl _vcall32\n_vcall32:\n"
    "pushl %ebp\nmovl %esp, %ebp\npushl %ebx\npushl %esi\npushl %edi\nsubl $4, %esp\n"
    "movl 16(%ebp), %ecx\nmovl 12(%ebp), %esi\n"
    "1:\ntestl %ecx, %ecx\njz 2f\npushl -4(%esi,%ecx,4)\ndecl %ecx\njmp 1b\n"
    "2:\nfnclex\nstmxcsr -16(%ebp)\nandl $0xFFFFFFC0, -16(%ebp)\nldmxcsr -16(%ebp)\n"
    "call *8(%ebp)\n"
    "movl 20(%ebp), %edi\nmovl %eax, 0(%edi)\nmovl %edx, 4(%edi)\n"
    "fnstsw 20(%edi)\nstmxcsr 24(%edi)\n"
    "cmpl $0, 24(%ebp)\nje 3f\nfstpt 8(%edi)\n3:\n"
    "leal -12(%ebp), %esp\npopl %edi\npopl %esi\npopl %ebx\npopl %ebp\nret\n");
#endif

static HANDLE out;
static HMODULE dll;
static unsigned dll_index;
static int* (__cdecl *err)(void);
static void put(const char* s) { DWORD n; WriteFile(out, s, lstrlenA(s), &n, 0); }
static void hexw(uint64_t n, int width) { char b[17]; int i = 16; b[i] = 0; do { b[--i] = "0123456789abcdef"[n & 15]; n >>= 4; --width; } while (n || width > 0); put(b + i); }
static void hex(uint64_t n) { hexw(n, 1); }
static void tab(uint64_t n) { put("\t"); hex(n); }

struct Exc { int type; const char* name; double a1, a2, retval; };
static int m_type;
static const char* m_name;
static int __cdecl user_matherr(struct Exc* e) { m_type = e->type; m_name = e->name; return 0; }

static void set_modes(unsigned x87rc, unsigned sserc) {
    unsigned short cw = (unsigned short)(0x027F | (x87rc << 10));
    unsigned mx = 0x1F80u | (sserc << 13);
    __asm__ volatile("fldcw %0" :: "m"(cw));
    __asm__ volatile("ldmxcsr %0" :: "m"(mx));
}
static void mode(int m) {
    if (m < 4) set_modes((unsigned)m, (unsigned)m);
    else if (m == 4) set_modes(1, 0);
    else if (m == 5) set_modes(3, 0);
    else if (m == 6) set_modes(0, 1);
    else set_modes(0, 3);
}

static int fp_result(int k) { return !(k == L_D || k == L_F || k == LL_D || k == LL_F || k == I_D || k == I_F); }
static int __attribute__((unused)) is_float_result(int k) { return k == F_F || k == F_FF || k == F_FFP || k == F_FI || k == F_FFF || k == F_FP; }

// a: up to three input slots as raw bits (doubles 64, floats 32, ints 32).
static void call(const struct Fn* f, FARPROC p, int m, uint64_t a0, uint64_t a1, uint64_t a2) {
    volatile uint32_t aux = 0x5e5e5e5eu;
    uint64_t result = 0;
    unsigned fsw = 0, mx = 0;
    int k = f->kind;
    int has_ptr = (k == D_DDP || k == F_FFP || k == F_FP);
    uintptr_t ptr = (uintptr_t)&aux;
    if (k == D_S) ptr = (uintptr_t)nanl_args[a0];
#if defined(__x86_64__)
    uint64_t slots[4] = {a0, a1, a2, 0}, o[4] = {0, 0, 0, 0};
    if (k == D_DDP || k == F_FFP) slots[2] = ptr;
    if (k == F_FP) slots[1] = ptr;
    if (k == D_S) slots[0] = ptr;
    if (k == D_DI || k == F_FI) slots[1] = (uint64_t)(int64_t)(int32_t)a1;
    m_type = 0; m_name = 0; *err() = 0x1234;
    mode(m);
    vcall64((void*)p, slots, o);
    mode(0);
    if (!fp_result(k)) result = (k == LL_D || k == LL_F) ? o[0] : (uint32_t)o[0];
    else result = is_float_result(k) ? (uint32_t)o[1] : o[1];
    mx = (unsigned)o[2] & 0x3f; fsw = (unsigned)o[3] & 0x3f;
#else
    uint32_t args[8]; int n = 0; uint32_t o[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    int dbl = (k == D_D || k == D_DD || k == D_DDP || k == L_D || k == LL_D || k == I_D || k == D_DI || k == D_DDD);
    int nin = (k == D_DD || k == F_FF || k == D_DDP || k == F_FFP) ? 2 : (k == D_DDD || k == F_FFF) ? 3 : 1;
    uint64_t in[3] = {a0, a1, a2};
    int i;
    if (k == D_S) { args[n++] = (uint32_t)ptr; }
    else {
        for (i = 0; i < nin; ++i) {
            if (dbl) { args[n++] = (uint32_t)in[i]; args[n++] = (uint32_t)(in[i] >> 32); }
            else args[n++] = (uint32_t)in[i];
        }
        if (k == D_DI || k == F_FI) args[n++] = (uint32_t)a1;
        if (has_ptr) args[n++] = (uint32_t)ptr;
    }
    m_type = 0; m_name = 0; *err() = 0x1234;
    mode(m);
    vcall32((void*)p, args, n, o, fp_result(k));
    mode(0);
    if (!fp_result(k)) result = (k == LL_D || k == LL_F) ? ((uint64_t)o[1] << 32 | o[0]) : o[0];
    fsw = o[5] & 0x3f; mx = o[6] & 0x3f;
#endif
    put("r"); tab(dll_index); put("\t"); put(f->name); tab((unsigned)m);
    tab(a0); tab(a1); tab(a2); put("\t");
#if defined(__x86_64__)
    hex(result);
#else
    if (fp_result(k)) { uint64_t mant; uint16_t ex; memcpy(&mant, (const char*)o + 8, 8); memcpy(&ex, (const char*)o + 16, 2); hexw(ex, 4); hexw(mant, 16); }
    else hex(result);
#endif
    tab(has_ptr ? aux : 0); tab((unsigned)*err()); tab(fsw); tab(mx); tab((unsigned)m_type);
    put("\t"); put(m_name ? m_name : "-"); put("\n");
}

static void run_fn(const struct Fn* f) {
    FARPROC p = GetProcAddress(dll, f->name);
    int m; size_t i, j;
    put("e"); tab(dll_index); put("\t"); put(f->name); tab(p != 0); put("\n");
    if (!p) return;
    for (m = 0; m < 8; ++m) {
        if (!(f->modes & (1 << m))) continue;
        switch (f->kind) {
        case D_D: case L_D: case LL_D: case I_D:
            for (i = 0; i < sizeof dlist / sizeof dlist[0]; ++i) call(f, p, m, dlist[i], 0, 0);
            break;
        case F_F: case L_F: case LL_F: case I_F: case F_FP:
            for (i = 0; i < sizeof flist / sizeof flist[0]; ++i) call(f, p, m, flist[i], 0, 0);
            break;
        case D_DD: case D_DDP:
            for (i = 0; i < sizeof ddlist / sizeof ddlist[0]; ++i) call(f, p, m, ddlist[i][0], ddlist[i][1], 0);
            break;
        case F_FF: case F_FFP:
            for (i = 0; i < sizeof fflist / sizeof fflist[0]; ++i) call(f, p, m, fflist[i][0], fflist[i][1], 0);
            break;
        case D_DI:
            for (i = 0; i < sizeof sdx / sizeof sdx[0]; ++i)
                for (j = 0; j < sizeof scal_n / sizeof scal_n[0]; ++j) call(f, p, m, sdx[i], (uint32_t)scal_n[j], 0);
            break;
        case F_FI:
            for (i = 0; i < sizeof sfx / sizeof sfx[0]; ++i)
                for (j = 0; j < sizeof scal_n / sizeof scal_n[0]; ++j) call(f, p, m, sfx[i], (uint32_t)scal_n[j], 0);
            break;
        case D_DDD:
            for (i = 0; i < sizeof dddlist / sizeof dddlist[0]; ++i) call(f, p, m, dddlist[i][0], dddlist[i][1], dddlist[i][2]);
            break;
        case F_FFF:
            for (i = 0; i < sizeof ffflist / sizeof ffflist[0]; ++i) call(f, p, m, ffflist[i][0], ffflist[i][1], ffflist[i][2]);
            break;
        case D_S:
            for (i = 0; i < sizeof nanl_args / sizeof nanl_args[0]; ++i) call(f, p, m, i, 0, 0);
            break;
        }
    }
}

int main(void) {
    static const char* const dlls[] = {"msvcrt.dll", "ucrtbase.dll"};
    size_t i;
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    put("b"); tab(sizeof(void*)); put("\n");
    for (i = 0; i < sizeof nanl_args / sizeof nanl_args[0]; ++i) {
        const char* s = nanl_args[i];
        put("s"); tab(i); put("\t");
        if (!*s) put("-");
        for (; *s; ++s) hexw((unsigned char)*s, 2);
        put("\n");
    }
    for (dll_index = 0; dll_index < 2; ++dll_index) {
        void (__cdecl *setm)(void*);
        dll = LoadLibraryA(dlls[dll_index]);
        err = (int* (__cdecl *)(void))GetProcAddress(dll, "_errno");
        setm = (void (__cdecl *)(void*))GetProcAddress(dll, "__setusermatherr");
        if (setm) setm((void*)user_matherr);
        for (i = 0; i < sizeof fns / sizeof fns[0]; ++i) run_fn(&fns[i]);
    }
    return 0;
}
