// SPDX-License-Identifier: LGPL-2.1-only
//
// dump_slots: every thunk slab slot of the registry a guest gets, in address
// order, one line per slot:
//
//   slot <TAB> dll <TAB> debug name <TAB> internal <TAB> stdcall bytes <TAB>
//   ordinal <TAB> in-chain class <TAB> direct
//
// A thunk's address is its slot index times the thunk spacing, and the slot
// index is the position of its ExportEntry in the order the DLLs and their
// entries were registered. So two builds whose dumps are byte-identical hand
// every export (internal entries and shadowed duplicate names included) the
// same address, name, ordinal and x86 stack cleanup. That is the gate for
// converting a registration function to a table:
//
//   dump_slots > before.x86 ; dump_slots --64 > before.x64     (before the change)
//   dump_slots | cmp - before.x86 ; dump_slots --64 | cmp - before.x64
//
// The dump holds no address of a host object and nothing read from the
// environment, and says nothing about WHICH handler a slot runs: a row wired
// to the wrong implementation is for the file's own tests to catch.
//
// The registry is built the way `vitreo run` builds it: a RuntimeContext over
// a GuestMemory, then cli::register_all_dlls for the requested bitness. No
// guest is loaded and nothing runs.

#include "app/cli/commands/dll_registry.hpp"
#include "core/memory/guest_memory.hpp"
#include "runtime/process/runtime_context.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <vitreo/common.hpp>

#include <cstdio>
#include <string>
#include <string_view>

namespace {

using vitreo::GuestAddr;
using vitreo::u32;

// The regions a registration may touch while it builds its tables (the same
// layout the oracle diff harness maps before register_all_dlls).
constexpr GuestAddr kStackBase = 0x00080000;
constexpr u32 kStackSize = 0x00010000;
constexpr GuestAddr kScratchBase = 0x00200000;
constexpr u32 kScratchSize = 0x00100000;
constexpr GuestAddr kHeapBase = 0x00400000;
constexpr u32 kHeapSize = 0x00400000;

const char* in_chain_name(vitreo::winapi::InChainClass cls) {
    using vitreo::winapi::InChainClass;
    switch (cls) {
        case InChainClass::None: return "-";
        case InChainClass::A: return "A";
        case InChainClass::AGuestComRef: return "AGuestComRef";
        case InChainClass::AGuestCallback: return "AGuestCallback";
    }
    return "?";
}

}  // namespace

int main(int argc, char** argv) {
    bool wide = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--64") {
            wide = true;
        } else {
            std::fprintf(stderr, "usage: dump_slots [--64]\n");
            return 2;
        }
    }

    vitreo::GuestMemory memory;
    vitreo::cli::RuntimeContext ctx{memory,  "dump_slots.exe", "default",
                                    false,   false,            false,
                                    nullptr, false,            std::string{},
                                    {},      nullptr};
    (void)memory.map_region(kStackBase, kStackSize,
                            vitreo::MemoryProtection::ReadWrite);
    (void)memory.map_region(kScratchBase, kScratchSize,
                            vitreo::MemoryProtection::ReadWrite);
    (void)memory.map_region(kHeapBase, kHeapSize,
                            vitreo::MemoryProtection::ReadWrite);
    vitreo::cli::register_all_dlls(ctx, memory, wide);

    const auto slots = ctx.thunk_registry.enumerate_slots();
    std::printf("# slot\tdll\tname\tinternal\tstdcall_bytes\tordinal\tin_chain\tdirect\n");
    for (std::size_t i = 0; i < slots.size(); ++i) {
        const auto& s = slots[i];
        std::printf("%zu\t%s\t%s\t%d\t%u\t%u\t%s\t%d\n", i, s.dll_name.c_str(),
                    s.debug_name.c_str(), s.internal ? 1 : 0,
                    static_cast<unsigned>(s.stdcall_bytes),
                    static_cast<unsigned>(s.ordinal), in_chain_name(s.in_chain),
                    s.direct ? 1 : 0);
    }
    std::fflush(stdout);
    std::fprintf(stderr, "# %zu slots across %zu dlls (%s)\n", slots.size(),
                 ctx.thunk_registry.dll_count(), wide ? "x64" : "x86");
    return 0;
}
