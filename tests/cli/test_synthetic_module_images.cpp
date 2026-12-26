// SPDX-License-Identifier: LGPL-2.1-only

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "app/cli/commands/dll_registry.hpp"
#include "core/memory/guest_memory.hpp"
#include "runtime/process/runtime_context.hpp"
#include "winapi/core/thunk_registry.hpp"

using namespace vitreo;

namespace {

std::string read_ascii(const vitreo::GuestMemory& memory, GuestAddr at) {
    std::string s;
    for (;;) {
        const auto c = memory.read_u8(at + s.size());
        if (c.is_err() || c.value() == 0 || s.size() > 512) return s;
        s.push_back(static_cast<char>(c.value()));
    }
}

}  // namespace

// PE format, "The .edata Section": a module's export directory names every
// export. A guest that resolves imports by walking that table itself (a
// protector's import check, GetProcAddress over the mapped image) finds only
// what the image holds. A synthetic image sized below its export table used to
// be published with no export directory at all ("synthetic export image
// overflow": ole32.dll's 879 exports in one 64 KiB slot), so a protected game
// reported "CoInitialize could not be located in ole32.dll". Every built-in
// DLL's image must hold its whole table, and no two images may overlap.
TEST(SyntheticModuleImages, EveryBuiltinDllPublishesItsWholeExportDirectory) {
    for (const bool is64 : {false, true}) {
        SCOPED_TRACE(is64 ? "x64" : "x86");
        vitreo::GuestMemory memory;
        cli::RuntimeContext ctx{memory, "synthetic_images.exe", "default", is64,
                                false, false, nullptr, false, std::string{},
                                {}, nullptr};
        cli::register_all_dlls(ctx, memory, is64);
        // As run.cpp does once every DLL is registered.
        ctx.module_mgr.materialize_synthetic_modules();
        const winapi::ThunkRegistry& reg = ctx.thunk_registry;

        std::map<std::string, std::set<std::string>> names_by_dll;
        for (const auto& e : reg.enumerate_exports())
            if (!e.function_name.empty()) names_by_dll[e.dll_name].insert(e.function_name);

        std::vector<std::pair<GuestAddr, GuestAddr>> ranges;
        for (const std::string& dll : reg.dll_names()) {
            SCOPED_TRACE(dll);
            std::set<std::string> want = names_by_dll[dll];
            for (const auto& f : reg.export_forwarders(dll)) want.insert(f.name);
            if (want.empty()) continue;
            const GuestAddr base = ctx.module_mgr.load_library(dll);
            ASSERT_NE(base, 0u);
            ASSERT_EQ(memory.read_u16(base).value(), 0x5A4Du);
            const GuestAddr optional = base + memory.read_u32(base + 0x3C).value() + 24;
            const u32 export_rva = memory.read_u32(optional + (is64 ? 0x70 : 0x60)).value();
            ASSERT_NE(export_rva, 0u) << "no export directory";
            const GuestAddr directory = base + export_rva;
            const u32 count = memory.read_u32(directory + 24).value();  // NumberOfNames
            const u32 names = memory.read_u32(directory + 32).value();  // AddressOfNames
            std::set<std::string> got;
            for (u32 i = 0; i < count; ++i)
                got.insert(read_ascii(memory, base + memory.read_u32(base + names + 4 * i).value()));
            for (const std::string& name : want)
                if (!got.contains(name)) ADD_FAILURE() << "export table lacks " << name;

            const auto* info = ctx.module_mgr.get_module_info_by_handle(base);
            ASSERT_NE(info, nullptr);
            const u32 size_of_image = memory.read_u32(optional + 56).value();
            EXPECT_EQ(size_of_image, info->synthetic_size);
            ranges.emplace_back(base, base + info->synthetic_size);
        }
        ASSERT_FALSE(ranges.empty());
        std::sort(ranges.begin(), ranges.end());
        for (usize i = 1; i < ranges.size(); ++i)
            EXPECT_LE(ranges[i - 1].second, ranges[i].first)
                << std::hex << "image at 0x" << ranges[i - 1].first
                << " overlaps the one at 0x" << ranges[i].first;
    }
}
