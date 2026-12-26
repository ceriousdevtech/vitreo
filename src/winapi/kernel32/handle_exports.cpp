// SPDX-License-Identifier: LGPL-2.1-only

/// @file handle_exports.cpp
/// @brief kernel32 CloseHandle / SetHandleCount exports

#include "winapi/kernel32/handle_exports.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/object/synthetic_handle_registry.hpp"
#include "winapi/system/ntdll/ntdll_switches.hpp"
#include "core/base/diag_switches.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/core/export_table.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "ipc/process_handle.hpp"

#include <algorithm>
#include <cstdlib>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// CloseHandle Implementation
// =============================================================================

void impl_CloseHandle(Marshaler& m, HandleTable& table) {
    // BOOL WINAPI CloseHandle(HANDLE hObject);
    auto handle = static_cast<Handle>(m.arg(0));
    static const bool input_diag=[] {const char* p=std::getenv("VITREO_INPUT_DIAG");return p && *p && *p!='0';}();
    const bool hid=input_diag && table.get_type(handle)==HandleType::HidDevice;
    const auto caller=hid ? m.guest_return_address():0;
    auto log_close=[&](const char* phase) {
        if(!hid) return;static std::atomic<unsigned> logged{0};if(logged.fetch_add(1)>=128) return;
        std::fprintf(stderr,"[input-delivery] HID CloseHandle phase=%s caller=0x%llx handle=0x%x result=%llu gle=%u\n",phase,
            static_cast<unsigned long long>(caller),handle,static_cast<unsigned long long>(m.return_value()),get_last_error());
    };
    struct ReturnTrace {decltype(log_close)& log;~ReturnTrace(){log("return");}} trace{log_close};
    log_close("enter");
    VITREO_TRACE("[handle] CloseHandle(0x%x)\n", static_cast<unsigned>(handle));

    if (handle == NULL_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }

    // NT pseudo handles: -1 GetCurrentProcess, -2 GetCurrentThread,
    // -3 GetCurrentSession, -4/-5/-6 token pseudo handles. On Windows,
    // CloseHandle on a pseudo handle is a successful no-op (returns TRUE).
    // Note INVALID_HANDLE_VALUE == -1 == the process pseudo handle.
    if (handle >= 0xFFFFFFFAu) {
        m.set_return(1);
        return;
    }

    // Synthetic handle namespaces issued outside the HandleTable
    // (CreateToolhelp32Snapshot 0xFACE*, legacy semaphore 0xCE*, legacy IOCP
    // 0xCC*). Only a handle that was actually issued may close successfully;
    // a never-issued value fails ERROR_INVALID_HANDLE (Windows
    // synthetic_handle_probe).
    if (synthetic_handles::is_synthetic_range(handle)) {
        u32 flags = 0;
        if (synthetic_handles::get_flags(handle, flags) &&
            (flags & HandleFlags::ProtectFromClose)) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        if (!synthetic_handles::close(handle)) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        m.set_return(1);
        return;
    }

    // A process-handle close is observable to peers that still hold a
    // duplicate. Log it under pipe diag so bring-up captures stay one env var.
    static const bool pipe_diag_on = switches::diag::pipe_diag.enabled();
    if (table.get_type(handle) == HandleType::Process &&
        pipe_diag_on) {
        auto* process = static_cast<ipc::ProcessObject*>(
            table.get(handle, HandleType::Process));
        std::fprintf(
            stderr,
            "[handle pid=%d] CloseHandle Process h=0x%x pid=%d access=0x%x\n",
            static_cast<int>(::getpid()), static_cast<unsigned>(handle),
            process ? static_cast<int>(process->pid) : -1,
            static_cast<unsigned>(table.get_access(handle)));
        std::fflush(stderr);
    }

    // Pipe CloseHandle sites matter when one end closes while the peer still
    // holds the other. Log the guest return address and EBP walk under
    // VITREO_PIPE_DIAG (Microsoft Learn: CloseHandle destroys the object only
    // after the last handle closes).
    if (table.get_type(handle) == HandleType::Pipe &&
        pipe_diag_on) {
        u64 caller_ret = 0;
        u64 ebp_rets[5]{};
        if (auto* cpu = m.cpu()) {
            const bool is64 = cpu->is_64bit();
            const u64 sp = cpu->sp();
            if (is64) {
                caller_ret = m.memory().read_u64(sp).value_or(0);
                u64 frame = cpu->gpr.rbp;
                for (usize i = 0; i < 5 && frame >= 0x10000; ++i) {
                    ebp_rets[i] =
                        m.memory().read_u64(frame + 8).value_or(0);
                    const u64 next = m.memory().read_u64(frame).value_or(0);
                    if (next <= frame || next - frame > 16 * 1024 * 1024) {
                        break;
                    }
                    frame = next;
                }
            } else {
                caller_ret = m.memory().read_u32(static_cast<u32>(sp)).value_or(0);
                u32 frame = static_cast<u32>(cpu->gpr.rbp);
                for (usize i = 0; i < 5 && frame >= 0x10000u; ++i) {
                    ebp_rets[i] =
                        m.memory().read_u32(frame + 4).value_or(0);
                    const u32 next = m.memory().read_u32(frame).value_or(0);
                    if (next <= frame || next - frame > 16 * 1024 * 1024) {
                        break;
                    }
                    frame = next;
                }
            }
        }
        std::fprintf(
            stderr,
            "[handle pid=%d] CloseHandle pipe h=0x%x "
            "caller_ret=0x%llx ebp_ret=[0x%llx,0x%llx,0x%llx,0x%llx,0x%llx]\n",
            static_cast<int>(::getpid()), static_cast<unsigned>(handle),
            static_cast<unsigned long long>(caller_ret),
            static_cast<unsigned long long>(ebp_rets[0]),
            static_cast<unsigned long long>(ebp_rets[1]),
            static_cast<unsigned long long>(ebp_rets[2]),
            static_cast<unsigned long long>(ebp_rets[3]),
            static_cast<unsigned long long>(ebp_rets[4]));
        std::fflush(stderr);
    }

    // Attempt to close the handle
    bool success = table.close(handle);
    if (!success) {
        // Failed closes are rare and usually a handle-lifetime bug. Callers
        // treat CloseHandle FALSE as fatal. Always log the value so the
        // owning subsystem is identifiable.
        const cpu::CpuState* cpu = m.cpu();
        const u64 caller_ret = cpu == nullptr
            ? 0
            : (cpu->is_64bit()
                ? m.memory().read_u64(cpu->sp()).value_or(0)
                : m.memory().read_u32(cpu->sp()).value_or(0));
        std::fprintf(stderr,
                     "[handle] CloseHandle(0x%x) -> FALSE (not in table) "
                     "rip=0x%llx caller_ret=0x%llx\n",
                     handle,
                     static_cast<unsigned long long>(cpu != nullptr
                         ? cpu->rip : 0),
                     static_cast<unsigned long long>(caller_ret));
        // Diagnostic: the immediate caller is often a CRT wrapper, so scan
        // the guest stack for plausible return addresses to name the
        // subsystem that owns the handle value.
        if (cpu != nullptr && cpu->is_64bit()) {
            auto& memory = m.memory();
            const u64 rsp = cpu->sp();
            int found = 0;
            for (u64 off = 0; off < 0x400 && found < 12; off += 8) {
                auto v = memory.read_u64(rsp + off);
                if (!v.is_ok()) break;
                const u64 a = v.value();
                if (a < 0x10000 || a >= 0x0000800000000000ull) continue;
                auto b5 = memory.read_u8(a - 5);
                auto b6 = memory.read_u8(a - 6);
                auto b2 = memory.read_u8(a - 2);
                const bool is_ret = (b5.is_ok() && b5.value() == 0xE8) ||
                                    (b6.is_ok() && b6.value() == 0xFF) ||
                                    (b2.is_ok() && b2.value() == 0xFF);
                if (is_ret) {
                    std::fprintf(stderr,
                                 "[handle-bt] rsp+0x%03llx ret=0x%llx\n",
                                 static_cast<unsigned long long>(off),
                                 static_cast<unsigned long long>(a));
                    ++found;
                }
            }
        }
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }

    // Success leaves the last error untouched (measured on Windows 11, for
    // file and pseudo handles alike: last_error_on_success_probe.expected).
    m.set_return(1);
}

// =============================================================================
// Export Registration
// =============================================================================

namespace {

void kernel32_SetHandleCount(Marshaler& m) {
            // UINT SetHandleCount(UINT uNumber)
            // This is a legacy function from Win16. On Win32 it just returns uNumber.
            u32 count = static_cast<u32>(m.arg(0));
            m.set_return(count);
}

constexpr ExportRow<HandleTable> kHandleExports[] = {
    // CloseHandle (1 arg, stdcall_bytes=4)
    row<HandleTable, impl_CloseHandle>("CloseHandle", 0, 4),
    // SetHandleCount (1 arg, stdcall_bytes=4) - legacy function, just returns the input
    row<HandleTable, kernel32_SetHandleCount>("SetHandleCount", 0, 4),
};

}  // namespace

DllExports make_handle_exports(HandleTable& ht) {
    DllExports exports;
    append_rows(exports, kHandleExports, ht);
    return exports;
}

} // namespace vitreo::winapi::kernel32
