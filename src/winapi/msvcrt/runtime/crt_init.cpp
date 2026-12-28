/// @file crt_init.cpp
/// @brief msvcrt CRT initialization (WIN32-067)

#include "winapi/common/c_specific_handler.hpp"
#include "crt_init.hpp"
#include "crt_data.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <algorithm>
#include <codecvt>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <cstdlib>
#include <ctime>
#include <locale>
#include <memory>
#include <string>

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
#include <stdlib.h>  // arc4random_buf
#endif

namespace vitreo::winapi::inline msvcrt {

namespace {

// Shared CRT signal table (signal / raise / abort / _seh_filter_exe).
std::mutex g_signal_lock;
std::unordered_map<i32, GuestAddr> g_signal_handlers;
// _WRITE_ABORT_MSG (1) | _CALL_REPORTFAULT (2); both default on.
u32 g_abort_behavior = 0x3;

constexpr i32 kSigDfl = 0;
constexpr i32 kSigIgn = 1;
constexpr u32 kEinval = 22;
constexpr u32 kCallReportFault = 0x2;
constexpr u32 kStatusStackBufferOverrun = 0xC0000409u;

[[nodiscard]] bool crt_signal_number_ok(i32 sig) noexcept {
    // SIGINT/ILL/FPE/SEGV/TERM/BREAK/ABRT -- signal.h
    static constexpr i32 kValid[] = {2, 4, 8, 11, 15, 21, 22};
    return std::find(std::begin(kValid), std::end(kValid), sig) !=
           std::end(kValid);
}

/// SIG_GET(2)/SIG_SGE(3)/SIG_ACK(4) are not installable handlers.
[[nodiscard]] bool crt_signal_handler_ok(GuestAddr handler) noexcept {
    return handler == kSigDfl || handler == kSigIgn || handler > 4;
}

GuestAddr crt_signal_exchange(i32 sig, GuestAddr handler) {
    std::lock_guard<std::mutex> guard(g_signal_lock);
    auto it = g_signal_handlers.find(sig);
    const GuestAddr previous =
        it != g_signal_handlers.end() ? it->second : GuestAddr{0};
    g_signal_handlers[sig] = handler;
    return previous;
}

/// Map NTSTATUS → CRT signal number, or 0 if unmapped (Learn _seh_filter_*).
[[nodiscard]] i32 crt_exception_to_signal(u32 code) noexcept {
    switch (code) {
        case 0xC0000005u: return 11; // STATUS_ACCESS_VIOLATION → SIGSEGV
        case 0xC000001Du: return 4;  // STATUS_ILLEGAL_INSTRUCTION → SIGILL
        case 0xC0000096u: return 4;  // STATUS_PRIVILEGED_INSTRUCTION → SIGILL
        case 0xC000008Du: // STATUS_FLOAT_DENORMAL_OPERAND
        case 0xC000008Eu: // STATUS_FLOAT_DIVIDE_BY_ZERO
        case 0xC000008Fu: // STATUS_FLOAT_INEXACT_RESULT
        case 0xC0000090u: // STATUS_FLOAT_INVALID_OPERATION
        case 0xC0000091u: // STATUS_FLOAT_OVERFLOW
        case 0xC0000092u: // STATUS_FLOAT_STACK_CHECK
        case 0xC0000093u: // STATUS_FLOAT_UNDERFLOW
            return 8; // SIGFPE
        default:
            return 0;
    }
}

} // namespace




namespace {

/// MSVC keeps rand()'s seed per thread and starts it at 1.
inline u32& crt_rand_seed() noexcept {
    static thread_local u32 seed = 1u;
    return seed;
}



/// MSVC's 32-bit _JUMP_BUFFER field offsets.
struct JmpBuf32 {
    static constexpr u64 EBP = 0;
    static constexpr u64 EBX = 4;
    static constexpr u64 EDI = 8;
    static constexpr u64 ESI = 12;
    static constexpr u64 ESP = 16;
    static constexpr u64 EIP = 20;
    static constexpr u64 REGISTRATION = 24;  ///< SEH chain head at setjmp time
    static constexpr u64 TRY_LEVEL = 28;
};

/// The integer slots of MSVC's x64 _JUMP_BUFFER. The XMM save area that
/// follows is not restored: Vitreo's longjmp resumes at a call boundary,
/// where the Windows x64 ABI already treats XMM6-XMM15 as caller-preserved
/// through the setjmp site.
struct JmpBuf64 {
    static constexpr u64 FRAME = 0;
    static constexpr u64 RBX = 8;
    static constexpr u64 RSP = 16;
    static constexpr u64 RBP = 24;
    static constexpr u64 RSI = 32;
    static constexpr u64 RDI = 40;
    static constexpr u64 R12 = 48;
    static constexpr u64 R13 = 56;
    static constexpr u64 R14 = 64;
    static constexpr u64 R15 = 72;
    static constexpr u64 RIP = 80;
};

} // namespace

CrtInitManager::CrtInitManager() {
    m_argv.push_back("vitreo_guest.exe");
}

void CrtInitManager::initterm(const std::vector<VoidFunc>& funcs) {
    for (const auto& f : funcs) {
        if (f) f();
    }
}

int CrtInitManager::initterm_e(const std::vector<IntFunc>& funcs) {
    for (const auto& f : funcs) {
        if (f) {
            int result = f();
            if (result != 0) return result;
        }
    }
    return 0;
}

void CrtInitManager::set_command_line(const std::string& program, const std::vector<std::string>& args) {
    m_argv.clear();
    m_argv.push_back(program);
    for (const auto& a : args) {
        m_argv.push_back(a);
    }
    m_wargv_dirty = true;
}

int CrtInitManager::get_argc() const noexcept {
    return static_cast<int>(m_argv.size());
}

const std::vector<std::string>& CrtInitManager::get_argv() const noexcept {
    return m_argv;
}

const std::vector<std::wstring>& CrtInitManager::get_wargv() const {
    if (m_wargv_dirty) {
        auto* self = const_cast<CrtInitManager*>(this);
        self->m_wargv.clear();
        for (const auto& s : m_argv) {
            self->m_wargv.emplace_back(s.begin(), s.end());
        }
        self->m_wargv_dirty = false;
    }
    return m_wargv;
}

void CrtInitManager::amsg_exit(int rterrnum) {
    m_last_error_num = rterrnum;
    m_exit_requested = true;
}

bool CrtInitManager::exit_requested() const noexcept { return m_exit_requested; }
int CrtInitManager::last_error_num() const noexcept { return m_last_error_num; }

void CrtInitManager::set_app_type(int app_type) { m_app_type = app_type; }
int CrtInitManager::get_app_type() const noexcept { return m_app_type; }

void CrtInitManager::cexit() { /* no-op: no atexit registry */ }
void CrtInitManager::c_exit() { /* no-op: quick exit */ }

int CrtInitManager::config_thread_locale(int type) {
    int prev = m_thread_locale;
    if (type != 0) {
        m_thread_locale = type;
    }
    return prev;
}

int CrtInitManager::set_new_mode(int mode) {
    int prev = m_new_mode;
    m_new_mode = mode;
    return prev;
}


// The errno message table behind strerror and its relatives (moved to
// namespace scope so the stdio exports can share it: crt_errno_message).
static const char* const ERRNO_MESSAGES[] = {
    "No error",
    "Operation not permitted",
    "No such file or directory",
    "No such process",
    "Interrupted function call",
    "Input/output error",
    "No such device or address",
    "Arg list too long",
    "Exec format error",
    "Bad file descriptor",
    "No child processes",
    "Resource temporarily unavailable",
    "Not enough space",
    "Permission denied",
    "Bad address",
    "Unknown error",
    "Resource device",
    "File exists",
    "Improper link",
    "No such device",
    "Not a directory",
    "Is a directory",
    "Invalid argument",
    "Too many open files in system",
    "Too many open files",
    "Inappropriate I/O control operation",
    "Unknown error",
    "File too large",
    "No space left on device",
    "Invalid seek",
    "Read-only file system",
    "Too many links",
    "Broken pipe",
    "Domain error",
    "Result too large",
    "Unknown error",
    "Resource deadlock avoided",
    "Unknown error",
    "Filename too long",
    "No locks available",
    "Function not implemented",
    "Directory not empty",
    "Illegal byte sequence",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "address in use",
    "address not available",
    "address family not supported",
    "connection already in progress",
    "bad message",
    "operation canceled",
    "connection aborted",
    "connection refused",
    "connection reset",
    "destination address required",
    "host unreachable",
    "identifier removed",
    "operation in progress",
    "already connected",
    "too many symbolic link levels",
    "message size",
    "network down",
    "network reset",
    "network unreachable",
    "no buffer space",
    "no message available",
    "no link",
    "no message",
    "no protocol option",
    "no stream resources",
    "not a stream",
    "not connected",
    "state not recoverable",
    "not a socket",
    "not supported",
    "operation not supported",
    "Unknown error",
    "value too large",
    "owner dead",
    "protocol error",
    "protocol not supported",
    "wrong protocol type",
    "stream timeout",
    "timed out",
    "text file busy",
    "operation would block",
    "Unknown error",
    "Unknown error",
    "Unknown error",
    "Unknown error",
};

const char* crt_errno_message(i32 code, bool msvcrt) {
    // msvcrt.dll's table stops at 42 (crt_m1a/m1c probes): every other code,
    // negative included, reads "Unknown error" there.
    constexpr i32 kMsvcrtCount = 43;
    constexpr i32 kCount = static_cast<i32>(sizeof(ERRNO_MESSAGES) / sizeof(ERRNO_MESSAGES[0]));
    if (code < 0 || code >= (msvcrt ? kMsvcrtCount : kCount)) return "Unknown error";
    return ERRNO_MESSAGES[code];
}

namespace {

/// What the create_crt_process_thunks exports reach: managers of the
/// RuntimeContext, which outlive the registry (the lambdas captured them
/// by reference). The tables own the struct through the shared_ptr
/// overload of append_rows.
struct CrtProcessCtx {
    ProcessManager& pm;
    CrtDataBlock& crt_data;
    ThreadManager& tm;
    CrtMemoryManager& memory_manager;
};

// The handler set_terminate installs and terminate reports.
GuestAddr s_terminate_handler = 0;

// ---- errno message tables ----------------------------------------------
//
// `strerror` returns a pointer into a *per-thread* TLS buffer (Learn).
// Message text for 0..144 matches UCRT (crt_ucrt_rt_probe.expected);
// codes outside that range print "Unknown error". `__sys_errlist` /
// `__sys_nerr` still expose the classic 0..42 POSIX subset (see LOW).
constexpr i32 STRERROR_MSG_COUNT =
    static_cast<i32>(sizeof(ERRNO_MESSAGES) / sizeof(ERRNO_MESSAGES[0]));
// Classic `_sys_nerr` / `_sys_errlist` size (indices 0..42).
constexpr i32 SYS_NERR_VALUE = 43;

const char* errno_text(i32 code) {
    if (code >= 0 && code < STRERROR_MSG_COUNT) return ERRNO_MESSAGES[code];
    return "Unknown error";
}

// ---- _strerror / __wcserror / _wcserror / _wcserror_s / __wcserror_s ---
//
// Measured (tests/winapi/msvcrt/oracle/crt_m1c_probe "r" rows, identical
// for x86 and x64; msvcrt.dll's table stops at 42 as above):
//   * _strerror(prefix) / __wcserror(prefix) format into a 134-unit
//     per-thread buffer: a non-empty prefix (cut to 130 units) and ": ",
//     then the message for the current errno cut to what is left of
//     134 - 2 units, then "\n". errno is not changed.
//   * _wcserror(errnum) returns the bare message (no newline) in a
//     per-thread buffer.
//   * _wcserror_s(buf, size, errnum): NULL buffer or size 0 -> EINVAL
//     through the handler, nothing written; otherwise the message cut to
//     size - 1 units, return 0, errno untouched (truncation is success).
//   * __wcserror_s(buf, size, prefix): the _strerror_s algorithm above on
//     wide units ("prefix: message", no newline).
std::u16string message_for(i32 code) {
    constexpr i32 MSVCRT_MESSAGE_COUNT = 43;
    const bool msvcrt = CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt;
    const char* text = (msvcrt && (code < 0 || code >= MSVCRT_MESSAGE_COUNT))
        ? "Unknown error" : errno_text(code);
    return std::u16string(text, text + std::strlen(text));
}

std::u16string read_units(Marshaler& m, GuestAddr at, bool wide) {
    std::u16string units;
    if (at == 0) return units;
    if (wide) return guest_text::read_u16z(m.memory(), at, 0x10000, guest_text::OnFault::Truncate, guest_text::OnCap::Truncate).value_or(u"");
    for (u64 i = 0; i < 0x10000; ++i) {
        const u16 unit = m.read_u8(at + i).value_or(0);
        if (unit == 0) break;
        units.push_back(unit);
    }
    return units;
}

void write_units(Marshaler& m, GuestAddr at, const std::u16string& units,
                 bool wide) {
    for (usize i = 0; i <= units.size(); ++i) {
        const u16 unit = i < units.size() ? units[i] : 0;
        if (wide) (void)m.write_u16(at + 2 * i, unit);
        else (void)m.write_u8(at + i, static_cast<u8>(unit));
    }
}

// One 134-unit buffer per guest thread and width.
GuestAddr thread_buffer(CrtMemoryManager& memory_manager, bool wide) {
    static std::mutex s_lock;
    static std::unordered_map<u64, GuestAddr> s_bufs;
    const u64 key = (static_cast<u64>(ThreadManager::get_current_thread_id_static()) << 1) |
                    (wide ? 1u : 0u);
    std::lock_guard<std::mutex> guard(s_lock);
    auto& slot = s_bufs[key];
    if (slot == 0) slot = memory_manager.crt_malloc(wide ? 268 : 134);
    return slot;
}

void prefixed(CrtMemoryManager& memory_manager, Marshaler& m, bool wide) {
    constexpr usize kUnits = 134;
    const std::u16string prefix = read_units(m, m.arg_ptr(0), wide);
    std::u16string text;
    if (!prefix.empty()) {
        text = prefix.substr(0, kUnits - 4);
        text += u": ";
    }
    const std::u16string message =
        message_for(static_cast<i32>(memory_manager.get_errno()));
    const usize room = kUnits - 2 > text.size() ? kUnits - 2 - text.size() : 0;
    text += message.substr(0, room);
    text += u"\n";
    const GuestAddr buffer = thread_buffer(memory_manager, wide);
    if (buffer == 0) { m.set_return(0); return; }
    write_units(m, buffer, text, wide);
    m.set_return(buffer);
}

// void exit(int status)
// Learn exit: calls, in LIFO order, the functions registered by atexit /
// _onexit (_crt_atexit for a UCRT EXE), flushes all file buffers, then
// terminates. crt_ucrt_rt_probe: "exit: crt_atexit_c atexit_b atexit_a
// -> exit=0x5", exit_flushed "buffered". Vitreo's streams are unbuffered,
// so every fwrite has already reached the file.
void msvcrt_exit(Marshaler& m, CrtProcessCtx& c) {
    const auto status = static_cast<u32>(m.arg(0));
    c.memory_manager.run_atexit_handlers();
    c.pm.exit_process(status);
}

// __declspec(noreturn) void quick_exit(int status)
// Learn quick_exit: calls, LIFO, the functions registered by
// at_quick_exit (_crt_at_quick_exit), none registered by atexit/_onexit,
// then _Exit(status). crt_ucrt_s6_probe "q" rows: lifo "CBA" exit 7 with
// an atexit function not run; "flush": buffered stream output still
// reaches the file (Vitreo's streams are unbuffered, so it already has).
void msvcrt_quick_exit(Marshaler& m, CrtProcessCtx& c) {
    const auto status = static_cast<u32>(m.arg(0));
    c.memory_manager.run_quick_exit_handlers();
    c.pm.exit_process(status);
}

// void _cexit(void): same cleanup as exit() -- atexit list LIFO, flush --
// then RETURNS to the caller (crt_ucrt_rt_probe: "cexit: atexit_b
// atexit_a after_cexit"). _c_exit returns without running them.
void msvcrt__cexit(Marshaler& m, CrtProcessCtx& c) {
    (void)m;
    c.memory_manager.run_atexit_handlers();
}

void msvcrt__c_exit(Marshaler& m) {
    (void)m;
}

// _exit -- terminate via ProcessManager
void msvcrt__exit(Marshaler& m, CrtProcessCtx& c) {
    c.pm.exit_process(static_cast<u32>(m.arg(0)));
}

// void __crtTerminateProcess(UINT uExitCode) -- VC CRT wrapper around
// TerminateProcess(GetCurrentProcess(), uExitCode).
void msvcrt___crtTerminateProcess(Marshaler& m, CrtProcessCtx& c) {
    c.pm.exit_process(static_cast<u32>(m.arg(0)));
}

// ?terminate@@YAXXZ -- C++ std::terminate
void msvcrt_terminate_YAXXZ(Marshaler& m, CrtProcessCtx& c) {
    (void)m;
    c.pm.exit_process(3);
}

// unsigned _set_abort_behavior(unsigned flags, unsigned mask) -> old flags
// _WRITE_ABORT_MSG (1) | _CALL_REPORTFAULT (2); both default on.
void msvcrt__set_abort_behavior(Marshaler& m) {
    const auto flags = static_cast<u32>(m.arg(0));
    const auto mask  = static_cast<u32>(m.arg(1));
    const u32 previous = g_abort_behavior;
    g_abort_behavior = (g_abort_behavior & ~mask) | (flags & mask);
    m.set_return(previous);
}

// int _set_error_mode(int mode) -> previous mode, or -1 for an invalid mode
void msvcrt__set_error_mode(Marshaler& m) {
    static i32 s_error_mode = 0;  // _OUT_TO_DEFAULT
    const auto mode = static_cast<i32>(m.arg(0));
    constexpr i32 REPORT_ERRMODE = 3;  // query without changing
    if (mode == REPORT_ERRMODE) {
        m.set_return(static_cast<u32>(s_error_mode));
        return;
    }
    if (mode < 0 || mode > 2) {
        m.set_return(0xFFFFFFFFu);
        return;
    }
    const i32 previous = s_error_mode;
    s_error_mode = mode;
    m.set_return(static_cast<u32>(previous));
}

// void (*signal(int sig, void (*handler)(int)))(int) -> previous handler
//
// Learn signal: invalid sig or SIG_ACK/GET/SGE → SIG_ERR and errno EINVAL.
// Handlers are delivered by raise / abort / _seh_filter_exe.
void msvcrt_signal(Marshaler& m, CrtProcessCtx& c) {
    const auto sig = static_cast<i32>(m.arg(0));
    const GuestAddr handler = m.arg_ptr(1);
    if (!crt_signal_number_ok(sig) || !crt_signal_handler_ok(handler)) {
        c.memory_manager.set_errno(kEinval);
        // SIG_ERR is (void(*)(int))-1 -- full pointer width on x64.
        m.set_return(~u64{0});
        return;
    }
    m.set_return(crt_signal_exchange(sig, handler));
}

// int raise(int sig)
//
// Oracle (crt_ucrt_rt_probe): custom handler → reset to SIG_DFL, call it,
// return 0; SIG_IGN → return 0; SIG_DFL → terminate(3); invalid →
// invalid-parameter + errno EINVAL + return -1.
void msvcrt_raise(Marshaler& m, CrtProcessCtx& c) {
    const auto sig = static_cast<i32>(m.arg(0));
    if (!crt_signal_number_ok(sig)) {
        c.memory_manager.set_errno(kEinval);
        (void)c.memory_manager.invalid_parameter();
        m.set_return(static_cast<u64>(static_cast<i32>(-1)));
        return;
    }
    GuestAddr handler = 0;
    {
        std::lock_guard<std::mutex> guard(g_signal_lock);
        auto it = g_signal_handlers.find(sig);
        if (it != g_signal_handlers.end()) handler = it->second;
        // Reset before invoking (UCRT / ISO C).
        if (handler > 4) g_signal_handlers[sig] = kSigDfl;
    }
    if (handler == kSigIgn) {
        m.set_return(0);
        return;
    }
    if (handler > 4) {
        if (c.memory_manager.has_guest_caller()) {
            const u64 args[1] = {static_cast<u64>(static_cast<u32>(sig))};
            (void)c.memory_manager.call_guest(handler, args, 1);
        }
        m.set_return(0);
        return;
    }
    // SIG_DFL -- terminate (oracle: SIGTERM default also exits 3).
    c.pm.exit_process(3);
}

// int _seh_filter_exe(unsigned long, EXCEPTION_POINTERS*)
// Overrides the CONTINUE_SEARCH stub in create_crt_init_thunks (last wins).
// DLL filter stays CONTINUE_SEARCH always (oracle seh_filter_dll_*).
void msvcrt__seh_filter_exe(Marshaler& m, CrtProcessCtx& c) {
    constexpr i32 kContinueSearch = 0;
    constexpr i32 kContinueExecution = -1;
    const auto code = static_cast<u32>(m.arg(0));
    (void)m.arg(1);
    const i32 sig = crt_exception_to_signal(code);
    if (sig == 0) {
        m.set_return(static_cast<u64>(kContinueSearch));
        return;
    }
    GuestAddr handler = 0;
    {
        std::lock_guard<std::mutex> guard(g_signal_lock);
        auto it = g_signal_handlers.find(sig);
        if (it != g_signal_handlers.end()) handler = it->second;
        if (handler > 4) g_signal_handlers[sig] = kSigDfl;
    }
    if (handler == kSigDfl) {
        m.set_return(static_cast<u64>(kContinueSearch));
        return;
    }
    if (handler == kSigIgn) {
        m.set_return(static_cast<u64>(static_cast<i32>(kContinueExecution)));
        return;
    }
    if (handler > 4 && c.memory_manager.has_guest_caller()) {
        const u64 args[1] = {static_cast<u64>(static_cast<u32>(sig))};
        (void)c.memory_manager.call_guest(handler, args, 1);
    }
    m.set_return(static_cast<u64>(static_cast<i32>(kContinueExecution)));
}

// terminate_handler set_terminate(terminate_handler) -> previous
void msvcrt_set_terminate(Marshaler& m) {
    const GuestAddr previous = s_terminate_handler;
    s_terminate_handler = m.arg_ptr(0);
    m.set_return(previous);
}

void msvcrt__get_terminate(Marshaler& m) {
    m.set_return(s_terminate_handler);
}

// void terminate(void) -- the C++ terminate entry point
void msvcrt_terminate(Marshaler& m, CrtProcessCtx& c) {
    (void)m;
    std::fprintf(stderr, "[crt] terminate() called — terminating guest "
                         "(handler=0x%llx, not invoked)\n",
                 static_cast<unsigned long long>(s_terminate_handler));
    c.pm.exit_process(3);
}

// void __std_terminate(void) -- vcruntime's noreturn terminate entry.
// MSVC emits an `int 3` right after the call, so returning here leaves the
// guest spinning on a breakpoint forever.
void msvcrt___std_terminate(Marshaler& m, CrtProcessCtx& c) {
    (void)m;
    std::fprintf(stderr, "[crt] __std_terminate() called — terminating "
                         "guest (handler=0x%llx, not invoked)\n",
                 static_cast<unsigned long long>(s_terminate_handler));
    c.pm.exit_process(3);
}

// void _invalid_parameter_noinfo(void) / _noreturn / _invalid_parameter
//
// Learn: call the thread-local then process-wide invalid-parameter handler
// (empty args). The `_noinfo` form may RETURN when a user handler is set;
// `_noreturn` always follows with `_invoke_watson` (fast-fail 0xC0000409).
void msvcrt__invalid_parameter_noinfo(Marshaler& /*m*/, CrtProcessCtx& c) {
    (void)c.memory_manager.invalid_parameter();
}

void msvcrt__invalid_parameter_noinfo_noreturn(Marshaler& /*m*/, CrtProcessCtx& c) {
    if (c.memory_manager.invalid_parameter()) {
        // Handler returned -- still watson (oracle ipn_noreturn_handler).
        c.memory_manager.invoke_watson();
    }
}

void msvcrt__invalid_parameter(Marshaler& /*m*/, CrtProcessCtx& c) {
    // msvcrt.dll's export returns after the handler, or at once
    // without one (crt_msvcrt_stdio_probe); the UCRT's fast-fails.
    if (c.memory_manager.invalid_parameter() &&
        CrtDllFlavorScope::current() != CrtDllFlavor::Msvcrt) {
        c.memory_manager.invoke_watson();
    }
}

// int _initialize_narrow_environment(void) -- the environment block is set
// up by the environment manager before any guest code runs.
void msvcrt__initialize_narrow_environment(Marshaler& m) {
    m.set_return(0);
}

void msvcrt__initialize_wide_environment(Marshaler& m) {
    m.set_return(0);
}

// int _seh_filter_dll(unsigned code, EXCEPTION_POINTERS*) -- the DLL variant
// never handles the exception itself; it lets the search continue.
void msvcrt__seh_filter_dll(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg(1);
    m.set_return(0);  // EXCEPTION_CONTINUE_SEARCH
}

// _beginthread(ex): the UCRT holds a reference on the module of the thread
// procedure until the procedure returns or _endthread(ex) ends it, so a DLL
// stays loaded while a thread of it runs (Windows SDK ucrt/startup/thread.cpp;
// crt_thread_module_ref_probe). msvcrt.dll holds none.
GuestAddr hold_procedure_module(ThreadManager& tm, GuestAddr start) {
    const auto& references = tm.module_references();
    return references.acquire && CrtDllFlavorScope::current() == CrtDllFlavor::Ucrt
        ? references.acquire(start) : 0;
}

void release_procedure_module(ThreadManager& tm, GuestAddr module) {
    if (module != 0) tm.module_references().release(module);
}

// uintptr_t _beginthread(void (__cdecl* start)(void*), unsigned stack,
//                        void* arglist) -> handle, or (uintptr_t)-1L
// Learn: on error returns -1L (all bits on x64) with errno set; a NULL
// start runs the invalid-parameter handler, errno EINVAL
// (crt_ucrt_rt_probe: bt_null_start h=0xffffffffffffffff errno=22 ip=1).
void msvcrt__beginthread(Marshaler& m, CrtProcessCtx& c) {
    constexpr u32 EINVAL_VALUE = 22;
    constexpr u32 EAGAIN_VALUE = 11;
    const u64 failure = m.cpu_is_64bit() ? ~u64{0} : u64{0xFFFFFFFFu};
    const GuestAddr start = m.arg_ptr(0);
    const auto stack_size = static_cast<u32>(m.arg(1));
    const GuestAddr param = m.arg_ptr(2);
    if (start == 0) {
        c.memory_manager.set_errno(EINVAL_VALUE);
        (void)c.memory_manager.invalid_parameter();
        m.set_return(failure);
        return;
    }
    const GuestAddr module = hold_procedure_module(c.tm, start);
    u32 tid_val = 0;
    const Handle h = c.tm.create_thread(stack_size, start, param, 0,
                                      &tid_val);
    if (h == INVALID_HANDLE || h == 0) {
        release_procedure_module(c.tm, module);
        c.memory_manager.set_errno(EAGAIN_VALUE);
        m.set_return(failure);
        return;
    }
    // Learn: _endthread closes the thread's handle, _endthreadex does not.
    c.tm.set_procedure_end(tid_val, [&tm = c.tm, h, module] {
        tm.close_thread_handle(h);
        release_procedure_module(tm, module);
    });
    if (auto* gt = c.tm.get_thread(tid_val)) gt->launched = true;
    c.tm.run_async(tid_val, start, param);
    m.set_return(static_cast<u64>(h));
}

// char* strerror(int errnum) -- per-thread TLS buffer (94 bytes, UCRT).
void msvcrt_strerror(Marshaler& m, CrtProcessCtx& c) {
    static std::mutex s_lock;
    static std::unordered_map<u32, GuestAddr> s_bufs;
    const auto code = static_cast<i32>(m.arg(0));
    const char* text = errno_text(code);
    const u32 tid = ThreadManager::get_current_thread_id_static();
    GuestAddr buffer = 0;
    {
        std::lock_guard<std::mutex> guard(s_lock);
        auto& slot = s_bufs[tid];
        if (slot == 0) slot = c.memory_manager.crt_malloc(94);
        buffer = slot;
    }
    if (buffer == 0 ||
        m.write_ansi_string(buffer, text).is_err()) {
        m.set_return(0);
        return;
    }
    m.set_return(buffer);
}

// errno_t strerror_s(char* buffer, size_t size, int errnum)
// Learn: truncation is success (return 0); NULL/size0 → EINVAL + errno +
// invalid-parameter handler.
void msvcrt_strerror_s(Marshaler& m, CrtProcessCtx& c) {
    constexpr u32 EINVAL_VALUE = 22;
    const GuestAddr buffer = m.arg_ptr(0);
    const auto size = static_cast<usize>(m.arg(1));
    const auto code = static_cast<i32>(m.arg(2));
    if (buffer == 0 || size == 0) {
        c.memory_manager.set_errno(EINVAL_VALUE);
        (void)c.memory_manager.invalid_parameter();
        m.set_return(EINVAL_VALUE);
        return;
    }
    const char* text = errno_text(code);
    const usize length = std::strlen(text);
    if (length + 1 > size) {
        for (usize i = 0; i + 1 < size; ++i) {
            (void)m.write_u8(buffer + static_cast<GuestAddr>(i),
                             static_cast<u8>(text[i]));
        }
        (void)m.write_u8(buffer + static_cast<GuestAddr>(size - 1), 0);
        m.set_return(0u); // truncation is not an error
        return;
    }
    m.set_return(m.write_ansi_string(buffer, text).is_ok()
        ? 0u : EINVAL_VALUE);
}

// errno_t _strerror_s(char* buffer, size_t size, const char* strErrMsg)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/strerror-s-strerror-s-wcserror-s-wcserror-s
// Builds "strErrMsg: <message for the current errno>" (or just the
// message for a NULL or empty strErrMsg). Measured, not as Learn reads:
// tests/winapi/msvcrt/oracle/crt_m1a_probe "e"/"E"/"h" rows (x86 = x64):
//   * no trailing newline (unlike _strerror);
//   * NULL buffer or size 0 -> EINVAL, errno set before the handler;
//   * the prefix is used only when strlen(strErrMsg) < size - 7 (size_t
//     arithmetic, so any size below 7 also tries it); otherwise the
//     message alone is written;
//   * strErrMsg then ": " are appended in turn; one that does not fit is
//     an ERANGE failure of that append (errno ERANGE, the handler, the
//     buffer reset to ""). The UCRT then fast-fails (0xC0000409, after
//     the handler ran once); msvcrt carries on, so the message appended
//     next is the one for ERANGE ("Result too large");
//   * the message is appended truncated to the space left; truncation
//     is not an error. Returns 0 and leaves errno alone;
//   * msvcrt.dll's table stops at 42: errno 43 and above (and negative)
//     read "Unknown error", where the UCRT names 100..140.
void msvcrt__strerror_s(Marshaler& m, CrtProcessCtx& c) {
    constexpr u32 EINVAL_VALUE = 22;
    constexpr u32 ERANGE_VALUE = 34;
    constexpr i32 MSVCRT_MESSAGE_COUNT = 43;
    const GuestAddr buffer = m.arg_ptr(0);
    const u64 size = m.arg(1);
    const GuestAddr prefix_ptr = m.arg_ptr(2);
    if (buffer == 0 || size == 0) {
        c.memory_manager.set_errno(EINVAL_VALUE);
        (void)c.memory_manager.invalid_parameter();
        m.set_return(EINVAL_VALUE);
        return;
    }
    const bool msvcrt =
        CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt;
    std::string prefix;
    if (prefix_ptr != 0) {
        auto read = m.read_ansi_string(prefix_ptr);
        if (read.is_ok()) prefix = read.value();
    }
    std::string text;
    if (!prefix.empty() &&
        (size < 7 || static_cast<u64>(prefix.size()) < size - 7)) {
        for (const std::string& piece : {prefix, std::string(": ")}) {
            if (text.size() + piece.size() >= size) {
                c.memory_manager.set_errno(ERANGE_VALUE);
                if (!msvcrt) {
                    if (c.memory_manager.invalid_parameter())
                        c.memory_manager.invoke_watson();
                    return;
                }
                (void)c.memory_manager.invalid_parameter();
                text.clear();
                continue;
            }
            text += piece;
        }
    }
    const i32 code = static_cast<i32>(c.memory_manager.get_errno());
    const char* message =
        (msvcrt && (code < 0 || code >= MSVCRT_MESSAGE_COUNT))
            ? "Unknown error" : errno_text(code);
    text.append(message, std::min<usize>(std::strlen(message),
                                         static_cast<usize>(size - 1 - text.size())));
    if (m.write_ansi_string(buffer, text).is_err()) {
        m.set_return(EINVAL_VALUE);
        return;
    }
    m.set_return(0u);
}

void msvcrt__strerror(Marshaler& m, CrtProcessCtx& c) {
    prefixed(c.memory_manager, m, false);
}

void msvcrt___wcserror(Marshaler& m, CrtProcessCtx& c) {
    prefixed(c.memory_manager, m, true);
}

void msvcrt__wcserror(Marshaler& m, CrtProcessCtx& c) {
    const GuestAddr buffer = thread_buffer(c.memory_manager, true);
    if (buffer == 0) { m.set_return(0); return; }
    write_units(m, buffer, message_for(static_cast<i32>(m.arg(0))), true);
    m.set_return(buffer);
}

void msvcrt__wcserror_s(Marshaler& m, CrtProcessCtx& c) {
    constexpr u32 EINVAL_VALUE = 22;
    const GuestAddr buffer = m.arg_ptr(0);
    const u64 size = m.cpu_is_64bit() ? m.arg(1) : static_cast<u32>(m.arg(1));
    if (buffer == 0 || size == 0) {
        c.memory_manager.set_errno(EINVAL_VALUE);
        if (!c.memory_manager.invalid_parameter()) return;
        m.set_return(EINVAL_VALUE);
        return;
    }
    const std::u16string message = message_for(static_cast<i32>(m.arg(2)));
    write_units(m, buffer, message.substr(0, static_cast<usize>(
        std::min<u64>(message.size(), size - 1))), true);
    m.set_return(0u);
}

void msvcrt___wcserror_s(Marshaler& m, CrtProcessCtx& c) {
    constexpr u32 EINVAL_VALUE = 22;
    constexpr u32 ERANGE_VALUE = 34;
    const GuestAddr buffer = m.arg_ptr(0);
    const u64 size = m.cpu_is_64bit() ? m.arg(1) : static_cast<u32>(m.arg(1));
    if (buffer == 0 || size == 0) {
        c.memory_manager.set_errno(EINVAL_VALUE);
        if (!c.memory_manager.invalid_parameter()) return;
        m.set_return(EINVAL_VALUE);
        return;
    }
    const bool msvcrt = CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt;
    const std::u16string prefix = read_units(m, m.arg_ptr(2), true);
    std::u16string text;
    if (!prefix.empty() &&
        (size < 7 || static_cast<u64>(prefix.size()) < size - 7)) {
        for (const std::u16string& piece : {prefix, std::u16string(u": ")}) {
            if (text.size() + piece.size() >= size) {
                c.memory_manager.set_errno(ERANGE_VALUE);
                if (!msvcrt) {
                    if (c.memory_manager.invalid_parameter())
                        c.memory_manager.invoke_watson();
                    return;
                }
                (void)c.memory_manager.invalid_parameter();
                text.clear();
                continue;
            }
            text += piece;
        }
    }
    const std::u16string message =
        message_for(static_cast<i32>(c.memory_manager.get_errno()));
    text += message.substr(0, static_cast<usize>(size - 1 - text.size()));
    write_units(m, buffer, text, true);
    m.set_return(0u);
}

// int* __sys_nerr(void) -- pointer to the table's entry count
void msvcrt___sys_nerr(Marshaler& m, CrtProcessCtx& c) {
    static GuestAddr s_count = 0;
    if (s_count == 0) {
        s_count = c.memory_manager.crt_malloc(4);
        if (s_count != 0) {
            (void)m.write_u32(s_count,
                              static_cast<u32>(SYS_NERR_VALUE));
        }
    }
    m.set_return(s_count);
}

// char*** __sys_errlist(void) -- pointer to the array of message pointers
void msvcrt___sys_errlist(Marshaler& m, CrtProcessCtx& c) {
    static GuestAddr s_table = 0;
    if (s_table != 0) {
        m.set_return(s_table);
        return;
    }
    const usize ptr_size = m.cpu_is_64bit() ? 8 : 4;
    // _sys_errlist[_sys_nerr] is the documented "Unknown error"
    // slot (crt_ucrt_rt_probe: sys_errlist42/43), so the table has
    // _sys_nerr + 1 entries.
    constexpr i32 kEntries = SYS_NERR_VALUE + 1;
    const GuestAddr table = c.memory_manager.crt_malloc(
        static_cast<usize>(kEntries) * ptr_size);
    if (table == 0) {
        m.set_return(0);
        return;
    }
    for (i32 i = 0; i < kEntries; ++i) {
        const char* text = ERRNO_MESSAGES[i];
        const GuestAddr string =
            c.memory_manager.crt_malloc(std::strlen(text) + 1);
        if (string != 0) {
            (void)m.write_ansi_string(string, text);
        }
        (void)m.write_ptr(
            table + static_cast<GuestAddr>(static_cast<usize>(i) * ptr_size),
            string);
    }
    s_table = table;
    m.set_return(s_table);
}

void msvcrt_set_new_handler(Marshaler& m) {
    static GuestAddr s_cpp_new_handler = 0;
    const GuestAddr previous = s_cpp_new_handler;
    s_cpp_new_handler = m.arg_ptr(0);
    m.set_return(previous);
}

// _XcptFilter -- exception filter (EXCEPTION_EXECUTE_HANDLER)
void msvcrt__XcptFilter(Marshaler& m) {
    (void)m.arg(0); m.set_return(1);
}

// _commode -- global variable (return 0)
void msvcrt__commode(Marshaler& m) {
    m.set_return(0);
}

// _fmode -- global variable (return 0)
void msvcrt__fmode(Marshaler& m) {
    m.set_return(0);
}

// __p__commode -- return pointer to _commode variable
void msvcrt___p__commode(Marshaler& m, CrtProcessCtx& c) {
    m.set_return(c.crt_data.commode_addr());
}

// __p__fmode -- return pointer to _fmode variable
void msvcrt___p__fmode(Marshaler& m, CrtProcessCtx& c) {
    m.set_return(c.crt_data.fmode_addr());
}

// _except_handler4_common -- x86 SEH handler (return ExceptionContinueSearch)
void msvcrt__except_handler4_common(Marshaler& m) {
    (void)m; m.set_return(1);
}

// VC2005+ CRT pointer obfuscation. When kernel32 EncodePointer is unavailable
// the CRT returns the pointer unchanged; Vitreo mirrors that identity so
// atexit / SEH function pointers survive encode→decode round-trips.
void msvcrt__encode_pointer(Marshaler& m) {
    m.set_return(m.arg(0));
}

void msvcrt__decode_pointer(Marshaler& m) {
    m.set_return(m.arg(0));
}

void msvcrt__encoded_null(Marshaler& m) {
    m.set_return(0);
}

// void _invoke_watson(...); MSVC invalid-parameter / assert path.
void msvcrt__invoke_watson(Marshaler& /*m*/, CrtProcessCtx& c) {
    // Learn: __fastfail(FAST_FAIL_INVALID_ARG) where available; the
    // process exit status is 0xC0000409 (crt_ucrt_rt_probe:
    // "watson: -> exit=0xc0000409").
    c.memory_manager.invoke_watson();
}

// abort -- Learn: if a SIGABRT handler is installed, raise it first; then
// with _CALL_REPORTFAULT (default) terminate via fast-fail 0xC0000409,
// else _exit(3). Measured: crt_ucrt_rt_probe abort / abort_handler /
// abort_noreport.
void msvcrt_abort(Marshaler& /*m*/, CrtProcessCtx& c) {
    constexpr i32 kSigAbrt = 22;
    GuestAddr handler = 0;
    {
        std::lock_guard<std::mutex> guard(g_signal_lock);
        auto it = g_signal_handlers.find(kSigAbrt);
        if (it != g_signal_handlers.end()) handler = it->second;
        if (handler > 4) g_signal_handlers[kSigAbrt] = kSigDfl;
    }
    if (handler > 4 && c.memory_manager.has_guest_caller()) {
        const u64 args[1] = {static_cast<u64>(kSigAbrt)};
        (void)c.memory_manager.call_guest(handler, args, 1);
    }
    if ((g_abort_behavior & kCallReportFault) != 0) {
        c.pm.exit_process(kStatusStackBufferOverrun);
    } else {
        c.pm.exit_process(3);
    }
}

// rand / srand
void msvcrt_srand(Marshaler& m) {
    crt_rand_seed() = static_cast<u32>(m.arg(0));
}

void msvcrt_rand(Marshaler& m) {
    // MSVC's rand() is a specified LCG, not an implementation detail:
    //   seed = seed * 214013 + 2531011;  return (seed >> 16) & 0x7fff;
    // with a per-thread seed that starts at 1. Delegating to the host
    // std::rand() produced a DIFFERENT SEQUENCE for the same srand()
    // value -- 24 of 24 probed values differed from Windows -- so any
    // guest that seeds deterministically and expects Microsoft's
    // sequence (procedural generation, shuffles, replays) diverged.
    u32& seed = crt_rand_seed();
    seed = seed * 214013u + 2531011u;
    m.set_return(static_cast<u64>((seed >> 16) & 0x7FFFu));
}

// errno_t rand_s(unsigned int* randomValue) -- cryptographically stronger
// than rand(); MSVC backs this with RtlGenRandom. Null out → EINVAL.
void msvcrt_rand_s(Marshaler& m) {
    GuestAddr out = m.arg_ptr(0);
    if (out == 0) {
        m.set_return(22u);  // EINVAL
        return;
    }
    u32 value = 0;
    arc4random_buf(&value, sizeof(value));
    if (m.write_u32(out, value).is_err()) {
        m.set_return(22u);
        return;
    }
    m.set_return(0u);
}

// time(time_t* t)
void msvcrt_time(Marshaler& m) {
    GuestAddr out_ptr = m.arg_ptr(0);
    std::time_t now = std::time(nullptr);
    if (out_ptr != 0) {
        (void)m.write_u32(out_ptr, static_cast<u32>(now));
    }
    m.set_return(static_cast<u64>(static_cast<u32>(now)));
}

// uintptr_t _beginthreadex(void* security, unsigned stack_size,
//     unsigned (__stdcall* start)(void*), void* arglist,
//     unsigned initflag, unsigned* thrdaddr)
//
// Learn (beginthread-beginthreadex): returns a handle usable with the
// synchronization APIs (so SuspendThread/ResumeThread must treat it like
// a CreateThread handle), or 0 on error with errno set; a NULL start
// address runs the invalid-parameter handler and sets errno EINVAL.
// crt_ucrt_rt_probe.expected: bte_suspended / bte_running_suspend /
// bte_null_start h=0x0 errno=22 ip=1.
void msvcrt__beginthreadex(Marshaler& m, CrtProcessCtx& c) {
    constexpr u32 EINVAL_VALUE = 22;
    constexpr u32 EAGAIN_VALUE = 11;
    (void)m.arg(0); // security
    const u32 stack_size = static_cast<u32>(m.arg(1));
    const GuestAddr start = m.arg_ptr(2);
    const GuestAddr param = m.arg_ptr(3);
    const u32 flags = static_cast<u32>(m.arg(4));
    const GuestAddr tid_ptr = m.arg_ptr(5);
    if (start == 0) {
        c.memory_manager.set_errno(EINVAL_VALUE);
        (void)c.memory_manager.invalid_parameter();
        m.set_return(0);
        return;
    }

    const GuestAddr module = hold_procedure_module(c.tm, start);
    u32 tid_val = 0;
    const Handle h = c.tm.create_thread(stack_size, start, param, flags, &tid_val);
    if (h == INVALID_HANDLE || h == 0) {
        release_procedure_module(c.tm, module);
        c.memory_manager.set_errno(EAGAIN_VALUE);
        m.set_return(0);
        return;
    }
    if (module != 0) {
        c.tm.set_procedure_end(tid_val, [&tm = c.tm, module] { release_procedure_module(tm, module); });
    }
    if (tid_ptr != 0) {
        (void)m.write_u32(tid_ptr, tid_val);
    }
    if (!(flags & CREATE_SUSPENDED)) {
        // Same as CreateThread: mark launched so ResumeThread never
        // starts the routine a second time and SuspendThread parks it.
        if (auto* gt = c.tm.get_thread(tid_val)) gt->launched = true;
        c.tm.run_async(tid_val, start, param);
    }
    m.set_return(static_cast<u64>(h));
}

// void _endthreadex(unsigned retcode) -- __declspec(noreturn). Learn:
// reclaims the thread's CRT resources and calls ExitThread; control never
// returns to the caller (crt_ucrt_rt_probe: endthreadex exit=7
// after_end_ran=0).
void msvcrt__endthreadex(Marshaler& m, CrtProcessCtx& c) {
    ThreadManager::run_procedure_end();
    c.tm.exit_current_thread_noreturn(m, static_cast<u32>(m.arg(0)));
}

// void _endthread(void) -- same, exit code 0.
void msvcrt__endthread(Marshaler& m, CrtProcessCtx& c) {
    ThreadManager::run_procedure_end();
    c.tm.exit_current_thread_noreturn(m, 0);
}

// int atexit(void (*func)(void))
//
// Same registration list as _onexit; the two differ only in their return
// convention -- atexit reports 0 for success where _onexit hands back the
// function pointer.
void msvcrt_atexit(Marshaler& m, CrtProcessCtx& c) {
    const GuestAddr func = m.arg_ptr(0);
    const GuestAddr registered = c.memory_manager.register_onexit(func);
    m.set_return(registered != 0 ? 0u : 0xFFFFFFFFu);
}

// void _assert(const char* message, const char* file, unsigned line)
//
// Windows reports the failed assertion and then aborts the process. The
// report is the whole point of the API, so it must reach the user before
// the process dies -- a silent return would let a guest continue past a
// condition its own code declared impossible.
void msvcrt__assert(Marshaler& m, CrtProcessCtx& c) {
    auto message = m.read_ansi_string(m.arg_ptr(0));
    auto file = m.read_ansi_string(m.arg_ptr(1));
    const auto line = static_cast<u32>(m.arg(2));
    std::fprintf(stderr,
                 "[crt] Assertion failed: %s, file %s, line %u\n",
                 message.is_ok() ? message.value().c_str() : "<unreadable>",
                 file.is_ok() ? file.value().c_str() : "<unreadable>",
                 line);
    std::fflush(stderr);
    c.pm.exit_process(3);  // abort()'s exit code
}

// void _wassert(const wchar_t* expr, const wchar_t* file, unsigned line)
//
// Wide sibling of _assert; same abort-after-report contract.
void msvcrt__wassert(Marshaler& m, CrtProcessCtx& c) {
    auto message = m.read_wide_string(m.arg_ptr(0));
    auto file = m.read_wide_string(m.arg_ptr(1));
    const auto line = static_cast<u32>(m.arg(2));
    std::fprintf(stderr,
                 "[crt] Assertion failed: %s, file %s, line %u\n",
                 message.is_ok() ? message.value().c_str() : "<unreadable>",
                 file.is_ok() ? file.value().c_str() : "<unreadable>",
                 line);
    std::fflush(stderr);
    c.pm.exit_process(3);
}

// ---- setjmp / longjmp ---------------------------------------------------
//
// MSVC's 32-bit _JUMP_BUFFER, in the order the CRT writes it:
//   +0 Ebp, +4 Ebx, +8 Edi, +12 Esi, +16 Esp, +20 Eip,
//   +24 Registration (SEH chain head), +28 TryLevel, ...
// The x64 buffer is _SETJMP_FLOAT128-based and much larger; only the
// integer slots Vitreo restores are written here.
//
// These cannot be expressed as ordinary thunks that return normally:
// longjmp resumes at the setjmp call site with a different stack. It sets
// cpu.thunk_control_transfer so the dispatcher skips its simulated RET.
void do_setjmp(Marshaler& m) {
    const GuestAddr buf = m.arg_ptr(0);
    if (buf == 0 || !m.has_cpu()) {
        m.set_return(0);
        return;
    }
    auto* cpu = m.cpu();

    if (m.cpu_is_64bit()) {
        // The return address sits at [rsp]; the guest's rsp after the
        // call returns is rsp+8.
        auto ret = m.read_u64(cpu->gpr.rsp);
        if (ret.is_err()) {
            m.set_return(0);
            return;
        }
        (void)m.write_u64(buf + JmpBuf64::FRAME, cpu->gpr.rbp);
        (void)m.write_u64(buf + JmpBuf64::RBX, cpu->gpr.rbx);
        (void)m.write_u64(buf + JmpBuf64::RSP, cpu->gpr.rsp + 8);
        (void)m.write_u64(buf + JmpBuf64::RBP, cpu->gpr.rbp);
        (void)m.write_u64(buf + JmpBuf64::RSI, cpu->gpr.rsi);
        (void)m.write_u64(buf + JmpBuf64::RDI, cpu->gpr.rdi);
        (void)m.write_u64(buf + JmpBuf64::R12, cpu->gpr.r12);
        (void)m.write_u64(buf + JmpBuf64::R13, cpu->gpr.r13);
        (void)m.write_u64(buf + JmpBuf64::R14, cpu->gpr.r14);
        (void)m.write_u64(buf + JmpBuf64::R15, cpu->gpr.r15);
        (void)m.write_u64(buf + JmpBuf64::RIP, ret.value());
        m.set_return(0);
        return;
    }

    auto ret = m.read_u32(static_cast<GuestAddr>(cpu->gpr.rsp));
    if (ret.is_err()) {
        m.set_return(0);
        return;
    }
    // cdecl: the caller pops the argument, so the resumed esp is the
    // value just past the return address.
    (void)m.write_u32(buf + JmpBuf32::EBP, static_cast<u32>(cpu->gpr.rbp));
    (void)m.write_u32(buf + JmpBuf32::EBX, static_cast<u32>(cpu->gpr.rbx));
    (void)m.write_u32(buf + JmpBuf32::EDI, static_cast<u32>(cpu->gpr.rdi));
    (void)m.write_u32(buf + JmpBuf32::ESI, static_cast<u32>(cpu->gpr.rsi));
    (void)m.write_u32(buf + JmpBuf32::ESP,
                      static_cast<u32>(cpu->gpr.rsp + 4));
    (void)m.write_u32(buf + JmpBuf32::EIP, ret.value());

    // Capture the SEH chain head so longjmp can restore it; without this
    // a jump out of a __try leaves fs:[0] pointing at a dead frame.
    u32 registration = 0xFFFFFFFFu;
    auto head = m.read_u32(
        static_cast<GuestAddr>(cpu->seg.fs_desc.base + 0));
    if (head.is_ok()) registration = head.value();
    (void)m.write_u32(buf + JmpBuf32::REGISTRATION, registration);
    (void)m.write_u32(buf + JmpBuf32::TRY_LEVEL, 0xFFFFFFFFu);
    m.set_return(0);
}

void do_longjmp(Marshaler& m) {
    const GuestAddr buf = m.arg_ptr(0);
    auto value = static_cast<u32>(m.arg(1));
    // longjmp(env, 0) must still make setjmp return non-zero.
    if (value == 0) value = 1;
    if (buf == 0 || !m.has_cpu()) {
        m.set_return(value);
        return;
    }
    auto* cpu = m.cpu();

    if (m.cpu_is_64bit()) {
        auto rip = m.read_u64(buf + JmpBuf64::RIP);
        auto rsp = m.read_u64(buf + JmpBuf64::RSP);
        if (rip.is_err() || rsp.is_err() || rip.value() == 0) {
            std::fprintf(stderr,
                         "[crt] longjmp: unreadable jmp_buf at 0x%llx\n",
                         static_cast<unsigned long long>(buf));
            m.set_return(value);
            return;
        }
        const auto load = [&](u64 offset, u64& reg) {
            auto v = m.read_u64(buf + offset);
            if (v.is_ok()) reg = v.value();
        };
        load(JmpBuf64::RBX, cpu->gpr.rbx);
        load(JmpBuf64::RBP, cpu->gpr.rbp);
        load(JmpBuf64::RSI, cpu->gpr.rsi);
        load(JmpBuf64::RDI, cpu->gpr.rdi);
        load(JmpBuf64::R12, cpu->gpr.r12);
        load(JmpBuf64::R13, cpu->gpr.r13);
        load(JmpBuf64::R14, cpu->gpr.r14);
        load(JmpBuf64::R15, cpu->gpr.r15);
        cpu->gpr.rsp = rsp.value();
        cpu->rip = rip.value();
        cpu->gpr.rax = value;
        cpu->thunk_control_transfer = true;
        return;
    }

    auto eip = m.read_u32(buf + JmpBuf32::EIP);
    auto esp = m.read_u32(buf + JmpBuf32::ESP);
    if (eip.is_err() || esp.is_err() || eip.value() == 0) {
        std::fprintf(stderr,
                     "[crt] longjmp: unreadable jmp_buf at 0x%llx\n",
                     static_cast<unsigned long long>(buf));
        m.set_return(value);
        return;
    }
    const auto load = [&](u64 offset, u64& reg) {
        auto v = m.read_u32(buf + offset);
        if (v.is_ok()) reg = v.value();
    };
    load(JmpBuf32::EBP, cpu->gpr.rbp);
    load(JmpBuf32::EBX, cpu->gpr.rbx);
    load(JmpBuf32::EDI, cpu->gpr.rdi);
    load(JmpBuf32::ESI, cpu->gpr.rsi);

    // Unwind the SEH chain back to what was current at setjmp time.
    auto registration = m.read_u32(buf + JmpBuf32::REGISTRATION);
    if (registration.is_ok() && registration.value() != 0) {
        (void)m.write_u32(
            static_cast<GuestAddr>(cpu->seg.fs_desc.base + 0),
            registration.value());
    }

    cpu->gpr.rsp = esp.value();
    cpu->rip = eip.value();
    cpu->gpr.rax = value;
    cpu->thunk_control_transfer = true;
}

constexpr ExportRow<CrtProcessCtx> kCrtProcessExports[] = {
    row<CrtProcessCtx, msvcrt_exit>("exit", 0, 0),
    row<CrtProcessCtx, msvcrt_quick_exit>("quick_exit", 0, 0),
    row<CrtProcessCtx, msvcrt__cexit>("_cexit", 7, 0),
    row<CrtProcessCtx, msvcrt__c_exit>("_c_exit", 8, 0),
    row<CrtProcessCtx, msvcrt__exit>("_exit", 0, 0),
    row<CrtProcessCtx, msvcrt___crtTerminateProcess>("__crtTerminateProcess", 0, 0),
    row<CrtProcessCtx, msvcrt_terminate_YAXXZ>("?terminate@@YAXXZ", 0, 0),
    // ---- CRT termination policy --------------------------------------------
    //
    // These carry real state: apps read the value each returns to decide
    // whether their configuration took effect, and a failure-shaped return
    // (the generic missing-export stub's 0xFFFFFFFF) is a meaningful error for
    // every one of them.
    row<CrtProcessCtx, msvcrt__set_abort_behavior>("_set_abort_behavior", 0, 0),
    row<CrtProcessCtx, msvcrt__set_error_mode>("_set_error_mode", 0, 0),
    row<CrtProcessCtx, msvcrt_signal>("signal", 0, 0),
    row<CrtProcessCtx, msvcrt_raise>("raise", 0, 0),
    row<CrtProcessCtx, msvcrt__seh_filter_exe>("_seh_filter_exe", 0, 0),
    row<CrtProcessCtx, msvcrt_set_terminate>("set_terminate", 0, 0),
    row<CrtProcessCtx, msvcrt__get_terminate>("_get_terminate", 0, 0),
    row<CrtProcessCtx, msvcrt_terminate>("terminate", 0, 0),
    row<CrtProcessCtx, msvcrt___std_terminate>("__std_terminate", 0, 0),
    row<CrtProcessCtx, msvcrt__invalid_parameter_noinfo>("_invalid_parameter_noinfo", 0, 0),
    row<CrtProcessCtx, msvcrt__invalid_parameter_noinfo_noreturn>("_invalid_parameter_noinfo_noreturn", 0, 0),
    row<CrtProcessCtx, msvcrt__invalid_parameter>("_invalid_parameter", 0, 0),
    // ---- CRT startup helpers ------------------------------------------------

    // _configure_narrow_argv / _configure_wide_argv are registered with the
    // other argv accessors in crt_init_registration.cpp.
    row<CrtProcessCtx, msvcrt__initialize_narrow_environment>("_initialize_narrow_environment", 0, 0),
    row<CrtProcessCtx, msvcrt__initialize_wide_environment>("_initialize_wide_environment", 0, 0),
    row<CrtProcessCtx, msvcrt__seh_filter_dll>("_seh_filter_dll", 0, 0),
    row<CrtProcessCtx, msvcrt__beginthread>("_beginthread", 0, 0),
    row<CrtProcessCtx, msvcrt_strerror>("strerror", 0, 0),
    row<CrtProcessCtx, msvcrt_strerror_s>("strerror_s", 0, 0),
    row<CrtProcessCtx, msvcrt__strerror_s>("_strerror_s", 0, 0),
    row<CrtProcessCtx, msvcrt__strerror>("_strerror", 0, 0),
    row<CrtProcessCtx, msvcrt___wcserror>("__wcserror", 0, 0),
    row<CrtProcessCtx, msvcrt__wcserror>("_wcserror", 0, 0),
    row<CrtProcessCtx, msvcrt__wcserror_s>("_wcserror_s", 0, 0),
    row<CrtProcessCtx, msvcrt___wcserror_s>("__wcserror_s", 0, 0),
    row<CrtProcessCtx, msvcrt___sys_nerr>("__sys_nerr", 0, 0),
    row<CrtProcessCtx, msvcrt___sys_errlist>("__sys_errlist", 0, 0),
    row<CrtProcessCtx, msvcrt_set_new_handler>("set_new_handler", 0, 0),
};

constexpr ExportRow<CrtProcessCtx> kCrtProcessExceptionExports[] = {
    row<CrtProcessCtx, msvcrt__XcptFilter>("_XcptFilter", 0, 0),
    row<CrtProcessCtx, msvcrt__commode>("_commode", 0, 0),
    row<CrtProcessCtx, msvcrt__fmode>("_fmode", 0, 0),
    row<CrtProcessCtx, msvcrt___p__commode>("__p__commode", 0, 0),
    row<CrtProcessCtx, msvcrt___p__fmode>("__p__fmode", 0, 0),
    row<CrtProcessCtx, msvcrt__except_handler4_common>("_except_handler4_common", 0, 0),
};

constexpr ExportRow<CrtProcessCtx> kCrtProcessRuntimeExports[] = {
    row<CrtProcessCtx, msvcrt__encode_pointer>("_encode_pointer", 0, 0),
    row<CrtProcessCtx, msvcrt__decode_pointer>("_decode_pointer", 0, 0),
    row<CrtProcessCtx, msvcrt__encoded_null>("_encoded_null", 0, 0),
    row<CrtProcessCtx, msvcrt__invoke_watson>("_invoke_watson", 0, 0),
    row<CrtProcessCtx, msvcrt_abort>("abort", 0, 0),
    row<CrtProcessCtx, msvcrt_srand>("srand", 0, 0),
    row<CrtProcessCtx, msvcrt_rand>("rand", 0, 0),
    row<CrtProcessCtx, msvcrt_rand_s>("rand_s", 0, 0),
    row<CrtProcessCtx, msvcrt_time>("time", 0, 0),
    row<CrtProcessCtx, msvcrt__beginthreadex>("_beginthreadex", 0, 0),
    row<CrtProcessCtx, msvcrt__endthreadex>("_endthreadex", 0, 0),
    row<CrtProcessCtx, msvcrt__endthread>("_endthread", 0, 0),
    row<CrtProcessCtx, msvcrt_atexit>("atexit", 0, 0),
    row<CrtProcessCtx, msvcrt__assert>("_assert", 0, 0),
    row<CrtProcessCtx, msvcrt__wassert>("_wassert", 0, 0),
    // Every spelling the CRT exports for the same operation. <setjmp.h> maps
    // `setjmp` to `_setjmp` (or `_setjmpex`, which additionally records the
    // unwind context), and MSVC's compiler intrinsics reach vcruntime's
    // `__intrinsic_setjmp` / `__intrinsic_setjmpex` instead. They all save the
    // same jmp_buf, so they all take this implementation.
    //
    // Leaving one of them to the missing-export stub is silently catastrophic
    // rather than merely absent: the stub returns 0xFFFFFFFF, and a non-zero
    // return from setjmp means "control arrived here via longjmp". Every
    // caller then takes its error path on the *first* pass. libpng is built
    // this way, so an unimplemented `__intrinsic_setjmp` made every single PNG
    // decode report a corrupt header without reading a byte.
    row<CrtProcessCtx, do_setjmp>("_setjmp", 0, 0),
    row<CrtProcessCtx, do_setjmp>("setjmp", 0, 0),
    row<CrtProcessCtx, do_setjmp>("_setjmp3", 0, 0),
    row<CrtProcessCtx, do_setjmp>("_setjmpex", 0, 0),
    row<CrtProcessCtx, do_setjmp>("__intrinsic_setjmp", 0, 0),
    row<CrtProcessCtx, do_setjmp>("__intrinsic_setjmpex", 0, 0),
    row<CrtProcessCtx, do_longjmp>("longjmp", 0, 0),
    row<CrtProcessCtx, do_longjmp>("_longjmpex", 0, 0),
};

}  // namespace

DllExports create_crt_process_thunks(ProcessManager& pm, CrtDataBlock& crt_data, ThreadManager& tm,
                                    CrtMemoryManager& memory_manager) {
    DllExports exports;
    const auto ctx = std::make_shared<CrtProcessCtx>(
        CrtProcessCtx{pm, crt_data, tm, memory_manager});

    append_rows(exports, kCrtProcessExports, ctx);

    // __C_specific_handler: the x64 SEH scope-table handler, shared with
    // ntdll (winapi/common/c_specific_handler.cpp). The 32-bit CRT tables do
    // not list it, so apply_*_windows_ordinals drops it for x86 guests.
    exports.entries.push_back(make_c_specific_handler_export());

    append_rows(exports, kCrtProcessExceptionExports, ctx);

    // errno_t _get_pgmptr(char**) / _get_wpgmptr(wchar_t**)
    // (crt_pgmptr_probe, x86 = x64): a NULL out pointer or a variable still
    // NULL is EINVAL, returned and stored in errno, the out value untouched;
    // the UCRT reports both through the invalid-parameter handler first,
    // msvcrt.dll does not.
    auto get_pgm = [ctx](bool wide) {
        return [ctx, wide](Marshaler& m) {
            CrtMemoryManager& mm = ctx->memory_manager;
            const GuestAddr out = m.arg_ptr(0);
            const GuestAddr cell = wide ? ctx->crt_data.wpgmptr_addr()
                                        : ctx->crt_data.pgmptr_addr();
            const u64 value = m.cpu_is_64bit() ? m.read_u64(cell).value_or(0)
                                               : m.read_u32(cell).value_or(0);
            if (out == 0 || value == 0) {
                if (CrtDllFlavorScope::current() == CrtDllFlavor::Ucrt && !mm.invalid_parameter()) {
                    return;
                }
                mm.set_errno(22u);   // EINVAL
                m.set_return(22u);
                return;
            }
            (void)m.write_ptr(out, static_cast<GuestAddr>(value));
            m.set_return(0u);
        };
    };
    exports.entries.push_back(ExportEntry{"_get_pgmptr", 0, get_pgm(false), 0});
    exports.entries.push_back(ExportEntry{"_get_wpgmptr", 0, get_pgm(true), 0});

    // The floating-point environment (_controlfp, _control87, _controlfp_s,
    // __control87_2, _statusfp, _statusfp2, _clearfp, _fpreset,
    // __fpe_flt_rounds) lives in crt_fpenv.cpp.
    add_crt_fpenv_exports(exports);

    append_rows(exports, kCrtProcessRuntimeExports, ctx);

    return exports;
}

} // namespace vitreo::winapi::msvcrt
