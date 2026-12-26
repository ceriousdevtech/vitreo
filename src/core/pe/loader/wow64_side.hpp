// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file wow64_side.hpp
/// @brief The 64-bit side of a 32-bit (WoW64) process: its 64-bit PEB, its
/// 64-bit loader list and each thread's 64-bit TEB.
///
/// A 32-bit process on 64-bit Windows is a 64-bit process running 32-bit
/// code. 64-bit code in it (the WoW64 layer, or the program's own after a
/// far transfer to selector 0x33) addresses the 64-bit TEB through GS and
/// finds the 64-bit PEB and loader list from there. Layout and relations are
/// measured from outside by tools/oracle_probe/wow64_side_probe.c
/// (wow64_side_probe.expected, Windows 11 10.0.26200).

#include <vitreo/types.hpp>

#include "core/pe/loader/teb_setup.hpp"

#include <string_view>
#include <vector>

namespace vitreo {
class GuestMemory;
namespace cpu { struct CpuState; }
}  // namespace vitreo

namespace vitreo::pe {

/// Build the process' 64-bit PEB and 64-bit loader list.
///
/// "peb64 ...": BeingDebugged and NtGlobalFlag are those of the 32-bit PEB,
/// ImageBaseAddress, the processor count and the OS version are the same
/// values, and the loader list ("ldr64 #n") starts with the image, then the
/// 64-bit ntdll. @p modules is that list, image first.
/// @return the PEB64 address, or 0 when it cannot be mapped.
[[nodiscard]] u64 create_wow64_peb(GuestMemory& memory, u64 peb32,
                                   u64 image_base, std::string_view image_path,
                                   const std::vector<TebModuleInfo>& modules);

/// The PEB64 of this process, or 0 when it has none (a 64-bit process, or a
/// 32-bit one before create_wow64_peb).
[[nodiscard]] u64 wow64_peb_address() noexcept;

/// Build a thread's 64-bit TEB and link it with its 32-bit one.
///
/// "teb64 ...": the first field holds the TEB32 address, Self and Peb name
/// the 64-bit structures, ClientId repeats the 32-bit one, and the thread has
/// a 64-bit stack of its own; TEB32+0xF70 holds the TEB64 address.
/// @return the TEB64 address, or 0 when it cannot be mapped.
[[nodiscard]] u64 create_wow64_teb(GuestMemory& memory, u64 teb32, u32 process_id,
                                   u32 thread_id);

/// Release what create_wow64_teb mapped for @p teb64.
void release_wow64_teb(GuestMemory& memory, u64 teb64);

/// The TEB64 linked from @p teb32 (TEB32+0xF70), or 0.
[[nodiscard]] u64 wow64_teb_of(const GuestMemory& memory, u64 teb32);

/// Point a 32-bit thread's CPU at its 64-bit TEB: the GS base, and R12,
/// which the WoW64 layer keeps there ("ctx64 r12==teb64").
void apply_wow64_thread_state(cpu::CpuState& cpu, u64 teb64);

}  // namespace vitreo::pe
