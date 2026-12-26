// SPDX-License-Identifier: LGPL-2.1-only
//
// The Media Foundation modules exactly as production registers them
// (create_media_foundation_modules, the same call register_all_dlls makes),
// callable by (dll, export name).
#pragma once

#include "mf_platform_fixture.hpp"

#include "winapi/media/mf_bring_up.hpp"
#include "winapi/media/mf_modules.hpp"

#include <map>
#include <string>

namespace vitreo::winapi::mftest {

class MfM7LiveFixture : public MfPlatformFixture {
protected:
    /// Builds the modules for @p ws8 (gate on or the kill switch) and runs
    /// the per-process bring-up as install_mfplat_services does.
    void load_modules(bool ws8, bool bring_up = true) {
        modules.clear();
        for (auto& mod : create_media_foundation_modules(mgr, ws8)) modules[mod.dll] = std::move(mod.exports);
        if (bring_up) bring_up_media_foundation(mgr, *mgr.services().registry, ws8);
    }
    [[nodiscard]] bool has(const std::string& dll, const std::string& name) {
        auto it = modules.find(dll);
        if (it == modules.end()) return false;
        for (const auto& e : it->second.entries)
            if (e.name == name) return true;
        return false;
    }
    /// Calls @p name of @p dll with @p args; returns RAX / EAX.
    u64 call(const std::string& dll, const std::string& name, const std::vector<u64>& args) {
        auto it = modules.find(dll);
        if (it == modules.end()) {
            ADD_FAILURE() << "no module " << dll;
            return 0xDEADBEEF;
        }
        for (auto& e : it->second.entries) {
            if (e.name != name) continue;
            place_args_on(cpu, args);
            e.handler(marshaler);
            return is64 ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFu);
        }
        ADD_FAILURE() << "no export " << dll << "!" << name;
        return 0xDEADBEEF;
    }
    u32 call32(const std::string& dll, const std::string& name, const std::vector<u64>& args) {
        return static_cast<u32>(call(dll, name, args));
    }

    std::map<std::string, DllExports> modules;
};

}  // namespace vitreo::winapi::mftest
