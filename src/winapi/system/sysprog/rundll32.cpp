// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/system/sysprog/rundll32.hpp"

#include "core/pe/parser/pe_structures.hpp"
#include "winapi/system/sysprog/regsvr32.hpp"

namespace vitreo::winapi::sysprog {

namespace {

constexpr i32 SW_SHOWDEFAULT = 10;

[[nodiscard]] bool blank(char16_t c) { return c == u' ' || c == u'\t'; }

}  // namespace

// The measured boxes carry an icon (an SS_ICON static); which stock icon was
// not read back, MB_ICONERROR is assumed (open point).
const u32 kRundll32ErrorIcon = 0x10;

std::optional<Rundll32Command> parse_rundll32_command_line(const std::u16string& command_line) {
    const std::u16string rest = command_line_arguments(command_line);
    usize i = 0;
    const usize n = rest.size();
    while (i < n && blank(rest[i])) ++i;
    Rundll32Command cmd;
    if (i < n && rest[i] == u'"') {
        const usize close = rest.find(u'"', i + 1);
        cmd.dll = rest.substr(i + 1, (close == std::u16string::npos ? n : close) - i - 1);
        i = close == std::u16string::npos ? n : close + 1;
    } else {
        const usize start = i;
        while (i < n && rest[i] != u',' && !blank(rest[i])) ++i;
        cmd.dll = rest.substr(start, i - start);
    }
    while (i < n && (rest[i] == u',' || blank(rest[i]))) ++i;
    const usize entry_start = i;
    while (i < n && !blank(rest[i])) ++i;
    cmd.entry = rest.substr(entry_start, i - entry_start);
    while (i < n && blank(rest[i])) ++i;
    cmd.args = rest.substr(i);
    if (cmd.dll.empty() || cmd.entry.empty()) return std::nullopt;
    return cmd;
}

u32 run_rundll32(const std::u16string& command_line, Rundll32Host& host) {
    const auto cmd = parse_rundll32_command_line(command_line);
    if (!cmd) return 0;
    const std::u16string caption = u"RunDLL";

    u32 error = 0;
    const u64 module = host.load_library(cmd->dll, error);
    if (module == 0) {
        const auto other = static_cast<u16>(host.is_64bit() ? pe::MachineType::I386 : pe::MachineType::AMD64);
        if (host.image_machine(cmd->dll) == other) {
            // The child's own exit code is not passed on (measured: a child
            // ending with ExitProcess(41) leaves this one at 0).
            if (host.run_other_rundll32(command_line)) return 0;
        }
        host.message_box(u"There was a problem starting " + cmd->dll + u"\n\n" + host.system_message(error, cmd->dll),
                         caption, kRundll32ErrorIcon);
        return 0;
    }

    u64 entry = 0;
    bool wide = false;
    if (cmd->entry[0] == u'#') {
        u32 ordinal = 0;
        for (usize k = 1; k < cmd->entry.size() && cmd->entry[k] >= u'0' && cmd->entry[k] <= u'9'; ++k)
            ordinal = ordinal * 10 + static_cast<u32>(cmd->entry[k] - u'0');
        if (ordinal != 0 && ordinal <= 0xFFFF) entry = host.get_proc_ordinal(module, static_cast<u16>(ordinal));
    } else {
        entry = host.get_proc_address(module, cmd->entry + u"W");
        wide = entry != 0;
        if (entry == 0) entry = host.get_proc_address(module, cmd->entry + u"A");
        if (entry == 0) entry = host.get_proc_address(module, cmd->entry);
    }
    if (entry == 0) {
        host.message_box(u"Error in " + cmd->dll + u"\nMissing entry: " + cmd->entry, caption, kRundll32ErrorIcon);
        host.free_library(module);
        return 0;
    }

    const u64 instance = host.own_instance();
    const u64 hwnd = host.create_window(instance);
    host.call_entry(entry, hwnd, instance, cmd->args, wide, SW_SHOWDEFAULT);
    if (hwnd != 0) host.destroy_window(hwnd);
    host.free_library(module);
    return 0;
}

}  // namespace vitreo::winapi::sysprog
