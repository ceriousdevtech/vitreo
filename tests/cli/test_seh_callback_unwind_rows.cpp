/// @file test_seh_callback_unwind_rows.cpp
/// @brief An exception RaiseException raises in a guest callback that host
/// code entered, replayed row by row against
/// tests/oracle_data/seh_callback_unhandled_probe{,.x64}.expected: every
/// call of the callback's own frame handler (+inner), of the caller's
/// (+outer, +catch) and of the top-level filter (+filter), in order, with the
/// record's code and flags, and the exit code. RaiseException and RtlUnwind
/// are kernel32's own handlers.

#include <gtest/gtest.h>
#include "runtime/execution/guest_run_loop.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/seh/seh32.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "vitreo/guest_callback_entry.hpp"
#include "winapi/common/c_specific_handler.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/kernel32/process/vectored_exception.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include <array>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace vitreo::cli;
using vitreo::CallbackExceptionPolicy;
using vitreo::GuestAddr;
using vitreo::u32;
using vitreo::u64;
using vitreo::u8;

namespace {

constexpr GuestAddr kImage = 0x20000;
constexpr GuestAddr kTeb = 0x20000;
constexpr GuestAddr kMain = 0x21000;
constexpr GuestAddr kCatch64 = kMain + 0x30;
constexpr GuestAddr kHandler = 0x21100;
constexpr GuestAddr kCallback = 0x21200;
constexpr GuestAddr kInnerCallback64 = 0x21280;
constexpr GuestAddr kFilter = 0x21300;
constexpr GuestAddr kUnwindInfo = 0x22000;
constexpr GuestAddr kFunctionTable = 0x22100;
constexpr GuestAddr kLogCursor = 0x23000;
constexpr GuestAddr kLogStart = 0x23010;
constexpr GuestAddr kCatchMode = 0x23400;
constexpr GuestAddr kRaisePtr = 0x23408;
constexpr GuestAddr kRtlUnwindPtr = 0x23410;
constexpr GuestAddr kThunkBase = 0x70000000;
constexpr GuestAddr kStackBase = 0x30000;
constexpr GuestAddr kStackLimit = 0x28000;
constexpr u32 kStartOuter = kStackBase - 0x10;
constexpr u32 kCallerRegistration = 0x2ff80;
constexpr u32 kCallerEsp = 0x2ff00;
constexpr u64 kCallerRsp = 0x2fef8;

// Handler ids in the log: the filter, the callback's frame, the caller's.
constexpr u32 kFilterId = 0;
constexpr u32 kInnerId = 1;
constexpr u32 kOuterId = 2;

std::array<u8, 4> le32(u64 v) {
    return {static_cast<u8>(v), static_cast<u8>(v >> 8),
            static_cast<u8>(v >> 16), static_cast<u8>(v >> 24)};
}

std::array<u8, 8> le64(u64 v) {
    std::array<u8, 8> out{};
    for (int i = 0; i < 8; ++i) out[i] = static_cast<u8>(v >> (8 * i));
    return out;
}

std::vector<u8> bytes(std::initializer_list<u8> head) { return head; }

void append(std::vector<u8>& out, std::initializer_list<u8> tail) {
    out.insert(out.end(), tail);
}

template <std::size_t N>
void append(std::vector<u8>& out, const std::array<u8, N>& tail) {
    out.insert(out.end(), tail.begin(), tail.end());
}

// mov eax,<dispatch thunk> ; call eax ; mov eax,7 ; ret
std::vector<u8> main32(u64 thunk) {
    std::vector<u8> code = bytes({0xb8});
    append(code, le32(thunk));
    append(code, {0xff, 0xd0, 0xb8, 0x07, 0x00, 0x00, 0x00, 0xc3});
    return code;
}

// [kInnerPrologue32:] push 1 ; push kHandler ; push fs:[0] ; mov fs:[0],esp
// RaiseException(0xe0000004, 0, 0, NULL) through [kRaisePtr] ; ret
constexpr std::size_t kInnerPrologue32 = 21;
std::vector<u8> callback32() {
    std::vector<u8> code = bytes({0x6a, 0x01, 0x68});
    append(code, le32(kHandler));
    append(code, {0x64, 0xff, 0x35, 0x00, 0x00, 0x00, 0x00,
                  0x64, 0x89, 0x25, 0x00, 0x00, 0x00, 0x00,
                  0x6a, 0x00, 0x6a, 0x00, 0x6a, 0x00,
                  0x68, 0x04, 0x00, 0x00, 0xe0, 0xff, 0x15});
    append(code, le32(kRaisePtr));
    append(code, {0xc3});
    return code;
}

// The frame handler both registrations name; the registration's third
// dword is the id it logs {id, code, flags} under. The caller's, with
// [kCatchMode] set and outside an unwind, acts as __except does:
// RtlUnwind(frame, 0, record, 0), then ESP back to the caller's and the
// guarded block's continuation (eax = 42, return). Otherwise ContinueSearch.
std::vector<u8> handler32() {
    std::vector<u8> code = bytes({
        0x53,                         // push ebx
        0x8b, 0x44, 0x24, 0x08,       // mov eax,[esp+8]   record
        0x8b, 0x54, 0x24, 0x0c,       // mov edx,[esp+12]  registration
        0x8b, 0x0d});                 // mov ecx,[kLogCursor]
    append(code, le32(kLogCursor));
    append(code, {
        0x8b, 0x5a, 0x08,             // mov ebx,[edx+8]
        0x89, 0x19,                   // mov [ecx],ebx
        0x8b, 0x18,                   // mov ebx,[eax]
        0x89, 0x59, 0x04,             // mov [ecx+4],ebx
        0x8b, 0x58, 0x04,             // mov ebx,[eax+4]
        0x89, 0x59, 0x08,             // mov [ecx+8],ebx
        0x83, 0x05});                 // add dword [kLogCursor],12
    append(code, le32(kLogCursor));
    append(code, {
        0x0c,
        0xf6, 0xc3, 0x06,             // test bl,6
        0x75, 0x26,                   // jnz search
        0x83, 0x7a, 0x08, 0x02,       // cmp dword [edx+8],kOuterId
        0x75, 0x20,                   // jne search
        0x83, 0x3d});                 // cmp dword [kCatchMode],0
    append(code, le32(kCatchMode));
    append(code, {
        0x00,
        0x74, 0x17,                   // je search
        0x6a, 0x00, 0x50, 0x6a, 0x00, 0x52, // RtlUnwind(edx, 0, eax, 0)
        0xff, 0x15});                 // call [kRtlUnwindPtr]
    append(code, le32(kRtlUnwindPtr));
    append(code, {0xbc});             // mov esp,kCallerEsp
    append(code, le32(kCallerEsp));
    append(code, {
        0xb8, 0x2a, 0x00, 0x00, 0x00, // mov eax,42
        0xc3,                         // ret
        0xb8, 0x01, 0x00, 0x00, 0x00, // search: mov eax,1
        0x5b,                         // pop ebx
        0xc3});                       // ret
    return code;
}

// LONG WINAPI filter(EXCEPTION_POINTERS*): logs {kFilterId, code, flags} ;
// mov eax,1 (EXCEPTION_EXECUTE_HANDLER) ; ret 4
std::vector<u8> filter32() {
    std::vector<u8> code = bytes({
        0x8b, 0x44, 0x24, 0x04,       // mov eax,[esp+4]
        0x8b, 0x00,                   // mov eax,[eax]     record
        0x8b, 0x0d});                 // mov ecx,[kLogCursor]
    append(code, le32(kLogCursor));
    append(code, {
        0xc7, 0x01, 0x00, 0x00, 0x00, 0x00, // mov dword [ecx],kFilterId
        0x8b, 0x10,                   // mov edx,[eax]
        0x89, 0x51, 0x04,             // mov [ecx+4],edx
        0x8b, 0x50, 0x04,             // mov edx,[eax+4]
        0x89, 0x51, 0x08,             // mov [ecx+8],edx
        0x83, 0x05});                 // add dword [kLogCursor],12
    append(code, le32(kLogCursor));
    append(code, {0x0c, 0xb8, 0x01, 0x00, 0x00, 0x00, 0xc2, 0x04, 0x00});
    return code;
}

// sub rsp,0x28 ; mov rax,<dispatch thunk> ; call rax ; mov eax,7 ;
// add rsp,0x28 ; ret
std::vector<u8> main64(u64 thunk) {
    std::vector<u8> code = bytes({0x48, 0x83, 0xec, 0x28, 0x48, 0xb8});
    append(code, le64(thunk));
    append(code, {0xff, 0xd0, 0xb8, 0x07, 0x00, 0x00, 0x00,
                  0x48, 0x83, 0xc4, 0x28, 0xc3});
    code.resize(kCatch64 - kMain, 0x90);
    append(code, {0x90, 0x48, 0x83, 0xc4, 0x28, 0xc3});
    return code;
}

// sub rsp,0x28 ; RaiseException(0xe0000004, 0, 0, NULL) through
// [kRaisePtr] ; nop ; add rsp,0x28 ; ret
// The nop keeps the return address out of the epilog: a ControlPc at an
// epilog is unwound without calling the frame's handler (Learn, "x64
// exception handling", unwind procedure).
std::vector<u8> callback64() {
    std::vector<u8> code = bytes({
        0x48, 0x83, 0xec, 0x28,
        0xb9, 0x04, 0x00, 0x00, 0xe0, // mov ecx,0xe0000004
        0x31, 0xd2,                   // xor edx,edx
        0x45, 0x31, 0xc0,             // xor r8d,r8d
        0x45, 0x31, 0xc9,             // xor r9d,r9d
        0x48, 0xb8});                 // mov rax,kRaisePtr
    append(code, le64(kRaisePtr));
    append(code, {0xff, 0x10, 0x90, 0x48, 0x83, 0xc4, 0x28, 0xc3});
    return code;
}

// EXCEPTION_DISPOSITION handler(record, frame, context, dispatcher_context):
// Logs {[HandlerData], code, flags}. In catch mode the outer search handler
// calls RtlUnwind(frame, kCatch64, record, 42).
std::vector<u8> handler64() {
    std::vector<u8> code = bytes({0x49, 0xbb}); // mov r11,kLogCursor
    append(code, le64(kLogCursor));
    append(code, {
        0x4d, 0x8b, 0x13,             // mov r10,[r11]
        0x49, 0x8b, 0x41, 0x38,       // mov rax,[r9+0x38]  HandlerData
        0x8b, 0x00,                   // mov eax,[rax]
        0x41, 0x89, 0x02,             // mov [r10],eax
        0x8b, 0x01,                   // mov eax,[rcx]
        0x41, 0x89, 0x42, 0x04,       // mov [r10+4],eax
        0x8b, 0x41, 0x04,             // mov eax,[rcx+4]
        0x41, 0x89, 0x42, 0x08,       // mov [r10+8],eax
        0x49, 0x83, 0x03, 0x0c,       // add qword [r11],12
        0xa8, 0x06,                   // test al,6
        0x75, 0x38,                   // jnz search
        0x41, 0x83, 0x3a, 0x02,       // cmp dword [r10],kOuterId
        0x75, 0x32,                   // jne search
        0x49, 0xbb});                 // mov r11,kCatchMode
    append(code, le64(kCatchMode));
    append(code, {
        0x41, 0x83, 0x3b, 0x00,       // cmp dword [r11],0
        0x74, 0x22,                   // je search
        0x49, 0x89, 0xc8,             // mov r8,rcx
        0x48, 0x89, 0xd1,             // mov rcx,rdx
        0x48, 0xba});                 // mov rdx,kCatch64
    append(code, le64(kCatch64));
    append(code, {
        0x41, 0xb9, 0x2a, 0, 0, 0,   // mov r9d,42
        0x48, 0xb8});                 // mov rax,kRtlUnwindPtr
    append(code, le64(kRtlUnwindPtr));
    append(code, {
        0xff, 0x20,                   // jmp [rax]
        0xb8, 0x01, 0x00, 0x00, 0x00, // mov eax,1
        0xc3});
    return code;
}

// LONG filter(EXCEPTION_POINTERS*): logs {kFilterId, code, flags} ;
// EXCEPTION_EXECUTE_HANDLER
std::vector<u8> filter64() {
    std::vector<u8> code = bytes({0x49, 0xbb}); // mov r11,kLogCursor
    append(code, le64(kLogCursor));
    append(code, {
        0x4d, 0x8b, 0x13,             // mov r10,[r11]
        0x48, 0x8b, 0x01,             // mov rax,[rcx]      record
        0x41, 0xc7, 0x02, 0x00, 0x00, 0x00, 0x00,
        0x8b, 0x10,                   // mov edx,[rax]
        0x41, 0x89, 0x52, 0x04,       // mov [r10+4],edx
        0x8b, 0x50, 0x04,             // mov edx,[rax+4]
        0x41, 0x89, 0x52, 0x08,       // mov [r10+8],edx
        0x49, 0x83, 0x03, 0x0c,       // add qword [r11],12
        0xb8, 0x01, 0x00, 0x00, 0x00, // mov eax,1
        0xc3});
    return code;
}

// UNWIND_INFO for a 4-byte `sub rsp,0x28` prologue (Learn, "x64 exception
// handling": version 1, UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER, one
// UWOP_ALLOC_SMALL code padded to an even count, then the handler's RVA and
// its data, here the id).
std::vector<u8> unwind_info64(bool with_handler, u32 id) {
    std::vector<u8> info = bytes({
        static_cast<u8>(with_handler ? 0x19 : 0x01), 0x04, 0x01, 0x00,
        0x04, 0x42, 0x00, 0x00});
    if (with_handler) {
        append(info, le32(kHandler - kImage));
        append(info, le32(id));
    }
    return info;
}

/// What Windows did in one [kind+variant] section of the probe.
struct WindowsSection {
    bool found = false;
    std::vector<std::string> rows;
    u32 exit_code = 0;
    bool recovered = false;
    bool host_returned = false;
};

WindowsSection windows_section(bool x64, const std::string& section) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) +
                     (x64 ? "/seh_callback_unhandled_probe.x64.expected"
                          : "/seh_callback_unhandled_probe.expected"));
    EXPECT_TRUE(in.is_open());
    WindowsSection out;
    std::string line;
    bool in_section = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '[') {
            if (in_section) break;
            in_section = line == "[" + section + "]";
            out.found = out.found || in_section;
            continue;
        }
        if (!in_section) continue;
        u32 code = 0;
        if (line.rfind("  inner frame ", 0) == 0 ||
            line.rfind("  outer frame ", 0) == 0 ||
            line.rfind("  top filter ", 0) == 0) {
            out.rows.push_back(line);
        } else if (line == "  outer recovered") {
            out.recovered = true;
        } else if (line.rfind("  host call returned", 0) == 0) {
            out.host_returned = true;
        } else if (std::sscanf(line.c_str(), "  exit=%x", &code) == 1) {
            out.exit_code = code;
        }
    }
    return out;
}

/// The host side of the dispatch export, as the guest's call reaches it.
struct HostDispatch {
    vitreo::GuestMemory* memory = nullptr;
    vitreo::winapi::ThunkRegistry* registry = nullptr;
    vitreo::winapi::ProcessManager* process_mgr = nullptr;
    CallbackExceptionPolicy policy = CallbackExceptionPolicy::PassToCaller;
    GuestAddr callback = 0;
    bool x64 = false;
    u64 callback_result = ~0ull;
    bool callback_completed = true;
};
HostDispatch g_host;

void dispatch_export(vitreo::winapi::Marshaler& m) {
    vitreo::cpu::CpuState& cpu = *m.cpu();
    {
        const vitreo::CallbackExceptionPolicyScope entry(g_host.policy);
        g_host.callback_result = run_guest_callback(
            cpu, *g_host.memory, *g_host.registry, *g_host.process_mgr,
            g_host.callback, nullptr, 0, g_host.x64,
            &g_host.callback_completed);
    }
    m.set_return(0);
}

struct Variant {
    bool inner = false;
    bool outer = false;
    bool catches = false;
    bool filter = false;
};

Variant parse_variant(const std::string& variant) {
    Variant v;
    v.inner = variant.find("+inner") != std::string::npos;
    v.catches = variant.find("+catch") != std::string::npos;
    v.outer = v.catches || variant.find("+outer") != std::string::npos;
    v.filter = variant.find("+filter") != std::string::npos;
    return v;
}

struct Guest {
    bool x64;
    vitreo::GuestMemory memory;
    vitreo::cpu::CpuState cpu;
    vitreo::winapi::ProcessManager process_mgr;
    vitreo::winapi::ThunkRegistry registry{kThunkBase};
    vitreo::capsule::Vfs vfs;
    vitreo::winapi::Kernel32ExtManager kernel32{memory, vfs};
    std::unique_ptr<vitreo::winapi::ModuleManager> modules;
    RunResult last{};

    Guest(bool is_x64, CallbackExceptionPolicy policy, const Variant& v)
        : x64(is_x64) {
        EXPECT_TRUE(memory.map_region(0x20000, 0x10000,
                    vitreo::MemoryProtection::ReadWriteExecute).is_ok());
        register_exports();
        const u64 dispatch =
            registry.get_thunk_address("probe.dll", "DispatchProbe").value();
        EXPECT_TRUE(memory.write_u32(kLogCursor, kLogStart).is_ok());
        EXPECT_TRUE(memory.write_u32(kCatchMode, v.catches ? 1u : 0u).is_ok());
        if (x64) {
            write_guest64(dispatch, v);
        } else {
            write_guest32(dispatch, v);
        }

        g_host = HostDispatch{};
        g_host.memory = &memory;
        g_host.registry = &registry;
        g_host.process_mgr = &process_mgr;
        g_host.policy = policy;
        g_host.x64 = x64;
        g_host.callback = x64 ? (v.inner ? kInnerCallback64 : kCallback)
                              : kCallback + (v.inner ? 0 : kInnerPrologue32);
    }

    ~Guest() {
        vitreo::winapi::set_seh_guest_call({});
        set_module_manager(nullptr);
    }

    void register_exports() {
        vitreo::winapi::DllExports probe;
        probe.entries.push_back(
            vitreo::winapi::ExportEntry{"DispatchProbe", 1, &dispatch_export});
        EXPECT_TRUE(registry.register_dll("probe.dll", std::move(probe))
                        .is_ok());
        vitreo::winapi::DllExports k32;
        k32.entries.push_back(vitreo::winapi::ExportEntry{
            "RaiseException", 1,
            [this](vitreo::winapi::Marshaler& m) {
                kernel32.impl_RaiseException(m);
            }, 16});
        k32.entries.push_back(vitreo::winapi::ExportEntry{
            "RtlUnwind", 2,
            [this](vitreo::winapi::Marshaler& m) {
                kernel32.impl_RtlUnwind(m);
            }, 16});
        EXPECT_TRUE(registry.register_dll("kernel32.dll", std::move(k32))
                        .is_ok());
        map_thunk_slab();

        modules = std::make_unique<vitreo::winapi::ModuleManager>(registry);
        modules->attach_dynamic_loader(memory, vfs, x64);
        modules->register_module("kernel32.dll",
                                 vitreo::winapi::ModuleManager::KERNEL32_BASE,
                                 "C:\\Windows\\System32\\kernel32.dll");
        set_module_manager(modules.get());
        kernel32.set_module_manager(modules.get());
        kernel32.set_process_manager(&process_mgr);
        kernel32.set_guest_call(
            [this](GuestAddr fn, const u64* args, vitreo::usize count,
                   bool is_64bit) {
                return run_guest_callback(cpu, memory, registry, process_mgr,
                                          fn, args, count, is_64bit);
            });
        vitreo::winapi::set_seh_guest_call(
            [this](vitreo::cpu::CpuState& handler_cpu, GuestAddr fn,
                   const u64* args, vitreo::usize count, bool* completed) {
                return run_guest_callback(handler_cpu, memory, registry,
                                          process_mgr, fn, args, count,
                                          true, completed);
            });
        const u64 raise =
            registry.get_thunk_address("kernel32.dll", "RaiseException")
                .value();
        const u64 unwind =
            registry.get_thunk_address("kernel32.dll", "RtlUnwind").value();
        EXPECT_TRUE(memory.write_u64(kRaisePtr, raise).is_ok());
        EXPECT_TRUE(memory.write_u64(kRtlUnwindPtr, unwind).is_ok());
    }

    void write(GuestAddr addr, const std::vector<u8>& code) {
        EXPECT_TRUE(memory.write_bytes(addr, code.data(), code.size()).is_ok());
    }

    void write_guest32(u64 dispatch, const Variant& v) {
        write(kMain, main32(dispatch));
        write(kHandler, handler32());
        write(kCallback, callback32());
        write(kFilter, filter32());

        const auto start = vitreo::cpu::write_seh32_thread_start_frames(
            memory, kStartOuter);
        EXPECT_TRUE(start.is_ok());
        u32 head = start.value_or(0xFFFFFFFFu);
        if (v.outer) {
            EXPECT_TRUE(memory.write_u32(kCallerRegistration, head).is_ok());
            EXPECT_TRUE(memory.write_u32(kCallerRegistration + 4, kHandler)
                            .is_ok());
            EXPECT_TRUE(memory.write_u32(kCallerRegistration + 8, kOuterId)
                            .is_ok());
            head = kCallerRegistration;
        }
        EXPECT_TRUE(memory.write_u32(kTeb + 0x0, head).is_ok());
        EXPECT_TRUE(memory.write_u32(kTeb + 0x4, kStackBase).is_ok());
        EXPECT_TRUE(memory.write_u32(kTeb + 0x8, kStackLimit).is_ok());
        cpu.init_protected_mode();
        cpu.seg.fs_desc.base = kTeb;
        cpu.set_sp(kCallerEsp);
        EXPECT_TRUE(memory.write_u32(cpu.sp(),
            static_cast<u32>(PROCESS_RETURN_SENTINEL)).is_ok());
    }

    void write_guest64(u64 dispatch, const Variant& v) {
        const std::vector<u8> main = main64(dispatch);
        const std::vector<u8> callback = callback64();
        write(kMain, main);
        write(kHandler, handler64());
        write(kCallback, callback);
        write(kInnerCallback64, callback);
        write(kFilter, filter64());

        const GuestAddr plain_info = kUnwindInfo;
        const GuestAddr outer_info = kUnwindInfo + 0x20;
        const GuestAddr inner_info = kUnwindInfo + 0x40;
        write(plain_info, unwind_info64(false, 0));
        write(outer_info, unwind_info64(true, kOuterId));
        write(inner_info, unwind_info64(true, kInnerId));
        const u32 table[] = {
            static_cast<u32>(kMain - kImage),
            static_cast<u32>(kMain - kImage + main.size()),
            static_cast<u32>((v.outer ? outer_info : plain_info) - kImage),
            static_cast<u32>(kCallback - kImage),
            static_cast<u32>(kCallback - kImage + callback.size()),
            static_cast<u32>(plain_info - kImage),
            static_cast<u32>(kInnerCallback64 - kImage),
            static_cast<u32>(kInnerCallback64 - kImage + callback.size()),
            static_cast<u32>(inner_info - kImage),
        };
        for (std::size_t i = 0; i < std::size(table); ++i) {
            EXPECT_TRUE(memory.write_u32(kFunctionTable + 4 * i, table[i])
                            .is_ok());
        }
        EXPECT_TRUE(modules->add_dynamic_function_table(kFunctionTable, 3,
                                                        kImage));

        // NT_TIB64: StackBase at +0x08, StackLimit at +0x10, Self at +0x30.
        EXPECT_TRUE(memory.write_u64(kTeb + 0x08, kStackBase).is_ok());
        EXPECT_TRUE(memory.write_u64(kTeb + 0x10, kStackLimit).is_ok());
        EXPECT_TRUE(memory.write_u64(kTeb + 0x30, kTeb).is_ok());
        cpu.init_long_mode();
        cpu.seg.gs_desc.base = kTeb;
        cpu.set_sp(kCallerRsp);
        EXPECT_TRUE(memory.write_u64(cpu.sp(), PROCESS_RETURN_SENTINEL)
                        .is_ok());
    }

    void map_thunk_slab() {
        constexpr vitreo::usize size = 0x1000;
        ASSERT_TRUE(memory.map_region(kThunkBase, size,
                                      vitreo::MemoryProtection::ReadWrite)
                        .is_ok());
        std::vector<u8> slab(size, 0x90);
        ASSERT_TRUE(memory.write_bytes(kThunkBase, slab.data(), slab.size())
                        .is_ok());
    }

    void run() {
        cpu.rip = kMain;
        RunConfig config;
        config.max_instructions = 200000;
        last = run_execution_loop(cpu, memory, registry, process_mgr, config);
    }

    std::vector<std::string> rows() {
        std::vector<std::string> out;
        const u32 end = memory.read_u32(kLogCursor).value_or(kLogStart);
        for (u32 at = kLogStart; at + 12 <= end; at += 12) {
            const u32 id = memory.read_u32(at).value_or(~0u);
            const u32 code = memory.read_u32(at + 4).value_or(0);
            const u32 flags = memory.read_u32(at + 8).value_or(0);
            char line[64];
            if (id == kFilterId) {
                std::snprintf(line, sizeof line, "  top filter code=%08x",
                              code);
            } else {
                std::snprintf(line, sizeof line, "  %s frame code=%08x "
                              "flags=%02x", id == kInnerId ? "inner" : "outer",
                              code, flags);
            }
            out.emplace_back(line);
        }
        return out;
    }
};

struct Entry {
    const char* kind;
    CallbackExceptionPolicy policy;
};

constexpr const char* kVariants[] = {
    "", "+filter", "+outer", "+outer+filter", "+catch",
    "+inner", "+inner+filter", "+inner+outer", "+inner+catch",
};

void replay(bool x64, const Entry& entry, const std::string& variant) {
    const std::string section = entry.kind + variant;
    SCOPED_TRACE(std::string(x64 ? "x64 " : "x86 ") + section);
    const WindowsSection windows = windows_section(x64, section);
    ASSERT_TRUE(windows.found);
    const Variant v = parse_variant(variant);
    Guest guest(x64, entry.policy, v);
    const u64 previous_filter =
        vitreo::winapi::set_unhandled_exception_filter_guest(
            v.filter ? kFilter : 0);
    guest.run();
    (void)vitreo::winapi::set_unhandled_exception_filter_guest(
        previous_filter);

    EXPECT_EQ(guest.rows(), windows.rows);
    const u32 exit_code = guest.process_mgr.has_exited()
        ? guest.process_mgr.exit_code() : 0u;
    EXPECT_EQ(exit_code, windows.exit_code);
    EXPECT_FALSE(g_host.callback_completed);
    if (windows.exit_code == 0) {
        EXPECT_TRUE(guest.last.success) << guest.last.error_message;
        // The caller's continuation returns 42; past a host call that
        // returned, the caller returns 7.
        EXPECT_EQ(guest.last.exit_code, windows.recovered ? 42 : 7);
    }
    if (windows.host_returned) {
        EXPECT_EQ(g_host.callback_result, 0u);
    }
}

} // namespace

TEST(SehCallbackUnwindRowsTest, X86RowsMatchWindows) {
    vitreo::winapi::clear_vectored_exception_handlers_for_test();
    constexpr Entry kEntries[] = {
        {"wndproc-dispatch", CallbackExceptionPolicy::PassToCaller},
        {"timerproc", CallbackExceptionPolicy::Swallow},
        {"wndproc-create", CallbackExceptionPolicy::FatalUserCallback},
    };
    for (const Entry& entry : kEntries) {
        for (const char* variant : kVariants) replay(false, entry, variant);
    }
}

TEST(SehCallbackUnwindRowsTest, X64RowsMatchWindows) {
    vitreo::winapi::clear_vectored_exception_handlers_for_test();
    constexpr Entry kEntries[] = {
        {"wndproc-dispatch", CallbackExceptionPolicy::PassToCaller},
        {"timerproc", CallbackExceptionPolicy::Swallow},
        {"wndproc-create", CallbackExceptionPolicy::FatalUserCallback},
    };
    for (const Entry& entry : kEntries) {
        for (const char* variant : kVariants) replay(true, entry, variant);
    }
}
