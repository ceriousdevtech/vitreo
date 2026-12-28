// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// Guest memory model selection (identity, 32-bit linear, x64 linear window)

#include "run_internal.hpp"
#include "core/cpu/jit/direct_access.hpp"
#include "core/cpu/jit/jit_compiler.hpp"
#include "core/cpu/jit/linear_fault.hpp"
#include "core/memory/early_low_reservation.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/memory/x64_high_arena.hpp"
#include "core/pe/mapper/image_placement.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "app/cli/app_cli_switches.hpp"
#include "core/base/runtime_shared_switches.hpp"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include "core/base/status_log.hpp"

namespace vitreo::cli {

namespace {

/// The file that says the JIT view suited this program badly when it ran
/// before (cpu/jit/direct_access.hpp), or nothing outside a capsule. Named by
/// what the header says of the build: an updated program is tried again. The
/// directory's number goes up when the view's rules change.
std::string jit_view_refusal_memo(const pe::ParsedPe& pe) {
    const char* scope = std::getenv("VITREO_IPC_SCOPE");
    if (scope == nullptr || scope[0] == '\0') return {};
    u64 hash = 0xcbf29ce484222325ull;  // FNV-1a
    const auto mix = [&hash](u64 value) {
        for (u32 shift = 0; shift < 64; shift += 8) {
            hash ^= (value >> shift) & 0xFFu;
            hash *= 0x100000001b3ull;
        }
    };
    for (const u64 value : {pe.image_base, u64{pe.entry_point_rva}, u64{pe.size_of_image},
                            u64{pe.size_of_headers}, u64{pe.section_alignment}}) {
        mix(value);
    }
    for (const auto& directory : pe.data_directories) {
        mix(directory.VirtualAddress);
        mix(directory.Size);
    }
    std::error_code error;
    const std::filesystem::path dir =
        std::filesystem::path(scope) / "cache" / "jit-view-refused-1";
    std::filesystem::create_directories(dir, error);
    if (error) return {};
    char name[17];
    std::snprintf(name, sizeof(name), "%016llx", static_cast<unsigned long long>(hash));
    return (dir / name).string();
}

}  // namespace

void configure_guest_memory_model(
    GuestMemory& memory,
    cpu::jit::LinearReservationRegistration& linear_fault_registration,
    const pe::ParsedPe& pe) {
#if defined(VITREO_ARCH_X86_64)
    // Identity mapping (host address == guest address) for the native x86_64
    // backend: natively executed guest code emits absolute addresses that the
    // CPU consumes directly, so the guest must be mapped where it believes it
    // is. Translated backends can add a base; this one cannot.
    // VITREO_NO_NATIVE32=1 falls back to the translated linear model.
    if (!switches::runtime_shared::no_native32.read_now()) {
        if (memory.enable_identity_mapping()) {
            // Record what the host process already owns before any guest
            // mapping. The scan cannot distinguish a host occupant from a
            // region Vitreo mapped itself, so it is only truthful against a
            // pristine address space -- and the guest heap/stack/image all get
            // placed out of these ranges from here on.
            // Prefer the early reservation's holes when we have them: they
            // were measured before the host could allocate anything low, so
            // they are the true host footprint. Re-scanning here would instead
            // see our own reservation and the guest's own committed memory.
            usize occupied = 0;
            if (vitreo::memory::low_reservation_active()) {
                for (const auto& [lo, hi] :
                         vitreo::memory::low_reservation_holes()) {
                    memory.add_reserved_hole(lo, hi);
                    ++occupied;
                }
            } else {
                occupied = memory.capture_host_occupancy_below_4gb();
            }
            // Then claim everything that is left, before any host allocation
            // (a lazily-loaded dylib, a new pthread stack) can land in the
            // guest's address space.
            // Only reserve here if the early claim did not already happen.
            // Running both makes the second pass fail on every range the first
            // already owns, and mark the guest's own space as host-owned.
            const usize claimed =
                vitreo::memory::low_reservation_active()
                    ? vitreo::memory::reserve_low_guest_space()  // idempotent
                    : memory.reserve_identity_space_below_4gb();
            std::fprintf(stderr,
                         "[native32] identity mapping ENABLED "
                         "(%zu host ranges below 4GB reserved, "
                         "%llu MiB claimed for the guest)\n",
                         occupied,
                         static_cast<unsigned long long>(claimed >> 20));
            for (const auto& [lo, hi] : memory.reserved_holes()) {
                std::fprintf(stderr,
                             "[native32] reserved 0x%llx-0x%llx (%llu KiB)\n",
                             static_cast<unsigned long long>(lo),
                             static_cast<unsigned long long>(hi),
                             static_cast<unsigned long long>(hi - lo) / 1024);
            }
        } else {
            std::fprintf(stderr,
                         "[native32] identity mapping unavailable; "
                         "using the translated memory model\n");
        }
    }
#endif

    // Production guest-base (linear) memory model for 32-bit guests. It must be
    // enabled before any region is mapped. VITREO_JIT_LINEAR=0 selects the
    // scattered region model for compatibility bisection. Identity mapping is
    // a linear model with a base of zero and excludes this one.
    if (!memory.is_identity() && !pe.is_64bit &&
        switches::runtime_shared::jit_linear.read_now()) {
        constexpr usize k4GiB = usize{4} * 1024 * 1024 * 1024;
        if (memory.enable_linear_reservation(k4GiB)) {
            // Apply real host protections to guest pages, as the x64 model
            // already does. Without it every committed page is mapped RW and
            // the JIT's inline linear store -- which tests only the check byte,
            // and the check byte carries no protection -- writes straight
            // through a read-only guest page that the interpreter refuses.
            //
            // Off by default. Known problem with it on: a host address
            // (linear_base plus a guest offset) can end up in guest memory, and
            // the guest then faults on it. It does not come from the ESP-frame
            // cache (X15): the fault stays with that cache disabled.
            // VITREO_JIT_LINEAR32_HWPROT=1 turns it on.
            if (switches::app_cli::jit_linear32_hwprot.read_now()) {
                if (memory.enable_linear_hardware_protection()) {
                    VITREO_LOG(
                                 "[linear] guest protection is HARDWARE "
                                 "enforced inside the reservation\n");
                } else {
                    std::fprintf(stderr,
                                 "[linear] WARNING: hardware protection could "
                                 "not be enabled; guest page protection is "
                                 "NOT enforced on the JIT store fast path\n");
                }
            }
            // Before any mapping, like the reservation. When the view refused
            // many accesses in an earlier run of a program, that program keeps
            // the checked stores (jit_view_refusal_memo).
            if (switches::runtime_shared::jit_view.read_now() &&
                !memory.linear_hardware_protection()) {
                const std::string memo = jit_view_refusal_memo(pe);
                if (!memo.empty() && ::access(memo.c_str(), F_OK) == 0) {
                    VITREO_LOG("[linear] the JIT view refused much of this "
                               "program's memory before; checked stores stay\n");
                } else if (memory.enable_linear32_jit_view()) {
                    cpu::jit::remember_direct_refusals_in(memo);
                } else {
                    std::fprintf(stderr,
                                 "[linear] JIT view unavailable; "
                                 "checked stores stay\n");
                }
            }
            if (linear_fault_registration.acquire(memory.linear_base(), k4GiB)) {
                VITREO_LOG("[linear] guest-base memory ENABLED "
                             "(base=%p, 4 GiB)\n",
                             static_cast<void*>(memory.linear_base()));
                if (const usize view = memory.linear_jit_view_base(); view != 0) {
                    if (linear_fault_registration.acquire_jit_view32(view)) {
                        VITREO_LOG("[linear] JIT view at 0x%llx\n",
                                   static_cast<unsigned long long>(view));
                    } else {
                        // Unregistered, the JIT cannot use it.
                        std::fprintf(stderr,
                                     "[linear] JIT view registration failed; "
                                     "checked stores stay\n");
                    }
                }
            } else {
                std::fprintf(stderr,
                             "[linear] recoverable fault registration failed; "
                             "using checked JIT memory paths\n");
            }
        } else {
            std::fprintf(stderr, "[linear] reservation failed; using scattered model\n");
        }
    }

    // Production scalar guest-base model for x64. A power-of-two reservation
    // lets the JIT reject an out-of-window EA with a shift+branch and perform
    // an in-window scalar load or guarded store directly from X14+EA; guest
    // protection is carried by the reservation in hardware.
    // Unset selects the hardware-enforced fast path when the host supports it.
    // VITREO_JIT_LINEAR64=0 selects the scattered region model for
    // compatibility bisection; explicit =1 also permits the slower software-
    // guarded linear model when hardware protection is unavailable.
    if (!memory.is_identity() && pe.is_64bit &&
        cpu::jit::linear64_reservation_requested()) {
        usize reserved = 0;
        // The JIT view maps the window a second time, at the guest addresses,
        // and two 2^46 windows do not fit in the host's user address space, so
        // the window starts at 2^45. What GetSystemInfo reports is unchanged
        // either way (see below).
        const bool want_jit_view = pe::wants_linear_jit_view(pe);
        for (const usize candidate : {
                 usize{1} << 46, usize{1} << 45, usize{1} << 44,
                 usize{1} << 42, usize{1} << 40, usize{1} << 39}) {
            if (want_jit_view && candidate > kLinearJitViewMaxWindow) continue;
            if (!want_jit_view && candidate == (usize{1} << 45)) continue;
            // The JIT view mirrors the window, so it leaves no host VA for
            // the extension above the core.
            if (memory.enable_linear_reservation(candidate,
                                                 /*extend_to_va_limit=*/!want_jit_view)) {
                reserved = candidate;
                break;
            }
        }
        if (reserved != 0) {
            // Deliberately NOT set_maximum_user_address(reserved - 1): the
            // guest-visible Windows x64 user space stays 128 TiB
            // (lpMaximumApplicationAddress 0x7FFF'FFFEFFFF). The reservation
            // is `reserved` (the power-of-two core) plus the extension up to
            // the check map at the VA limit, memory.linear_size() in all.
            // Allocations above that fall back to the scattered model per
            // GuestMemory::linear_backs(), and the JIT bounds check sends
            // every access to them through the checked helper.
            //
            // Vitreo's OWN high arenas -- where it relocates DLLs, its thunk
            // gateways and its synthetic system modules -- are placed inside the
            // window instead. Windows assigns no contract to where a relocated DLL
            // loads, and outside the window every access to a DLL's globals, vtables
            // and constants takes the checked helper: ~11% of the busy time of a
            // 64-bit program's main thread. VITREO_X64_HIGH_ARENA_IN_WINDOW=0
            // restores the host-probed 0x7FFA placement.
            if (switches::app_cli::x64_high_arena_in_window.read_now()) {
                ::vitreo::memory::set_x64_high_arena_window(reserved);
            }
            // Make the reservation carry the guest's protections in hardware.
            // Without this the reservation only proves an address is mapped,
            // and every direct access has to re-check permission in software.
            // VITREO_JIT_LINEAR64_HWPROT=0 keeps the software-only model for
            // bisection.
            if (switches::app_cli::jit_linear64_hwprot.read_now()) {
                if (memory.enable_linear_hardware_protection()) {
                    VITREO_LOG(
                                 "[linear64] guest protection is HARDWARE "
                                 "enforced inside the reservation\n");
                    // Before any mapping, like the two calls above. Without
                    // the view the process keeps the layout made for it, which
                    // other processes derive from the file.
                    const pe::UnmovableImageRange image = pe::unmovable_image_range(pe);
                    const std::string memo =
                        want_jit_view ? jit_view_refusal_memo(pe) : std::string();
                    if (!memo.empty() && ::access(memo.c_str(), F_OK) == 0) {
                        VITREO_LOG("[linear64] the JIT view refused much of this "
                                   "program's memory before; check-map probes stay\n");
                        memory.confine_to_linear_window();
                    } else if (want_jit_view &&
                               memory.enable_linear_jit_view(image.low, image.high)) {
                        cpu::jit::remember_direct_refusals_in(memo);
                    } else if (want_jit_view) {
                        std::fprintf(stderr,
                                     "[linear64] JIT view unavailable; "
                                     "check-map probes stay\n");
                        memory.confine_to_linear_window();
                    }
                } else {
                    if (cpu::jit::linear64_fast_path_requested(false)) {
                        std::fprintf(stderr,
                                     "[linear64] hardware protection unavailable; "
                                     "explicit software permission guard enabled\n");
                    } else {
                        std::fprintf(stderr,
                                     "[linear64] hardware protection unavailable; "
                                     "using region JIT\n");
                    }
                }
            } else if (cpu::jit::linear64_fast_path_requested(false)) {
                VITREO_LOG(
                             "[linear64] hardware protection explicitly disabled; "
                             "software permission guard enabled\n");
            } else {
                VITREO_LOG(
                             "[linear64] hardware protection explicitly disabled; "
                             "using region JIT\n");
            }
            if (linear_fault_registration.acquire(memory.linear_base(),
                                                  memory.linear_size())) {
                if (memory.linear_jit_view_enabled()) {
                    if (linear_fault_registration.acquire_jit_view(
                            memory.linear_jit_view_low(), memory.linear_size(),
                            memory.linear_jit_view_image_low(),
                            memory.linear_jit_view_image_high())) {
                        VITREO_LOG(
                                     "[linear64] JIT view at the guest addresses "
                                     "(2^%d to 2^%d)\n",
                                     __builtin_ctzll(memory.linear_jit_view_low()),
                                     __builtin_ctzll(memory.linear_size()));
                    } else {
                        // Unregistered, the JIT cannot use it
                        // (linear_jit_view_registered): checked paths stay.
                        std::fprintf(stderr,
                                     "[linear64] JIT view registration failed; "
                                     "check-map probes stay\n");
                    }
                }
                if (cpu::jit::linear64_fast_path_requested(
                        memory.linear_hardware_protection())) {
                    VITREO_LOG(
                                 "[linear64] scalar memory fast path ENABLED "
                                 "(base=%p, window=%llu GiB, core=%llu GiB)\n",
                                 static_cast<void*>(memory.linear_base()),
                                 static_cast<unsigned long long>(
                                     memory.linear_size() >> 30),
                                 static_cast<unsigned long long>(reserved >> 30));
                } else {
                    VITREO_LOG(
                                 "[linear64] reservation registered; "
                                 "region JIT active\n");
                }
            } else {
                std::fprintf(stderr,
                             "[linear64] recoverable fault registration failed; "
                             "using checked JIT memory paths\n");
            }
        } else {
            std::fprintf(stderr,
                         "[linear64] reservation failed; using region cache\n");
        }
    }
}

} // namespace vitreo::cli
