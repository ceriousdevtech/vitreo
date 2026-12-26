// SPDX-License-Identifier: LGPL-2.1-only

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>

#include "app/cli/commands/dll_registry.hpp"
#include "core/memory/guest_memory.hpp"
#include "runtime/process/runtime_context.hpp"
#include "winapi/core/thunk_registry.hpp"

using namespace vitreo;

namespace {

/// Sets VITREO_WS8 for one scope and restores the previous value.
class Ws8Env {
public:
    explicit Ws8Env(const char* value) {
        if (const char* old = std::getenv("VITREO_WS8")) m_old = old;
        if (value) setenv("VITREO_WS8", value, 1);
        else unsetenv("VITREO_WS8");
    }
    ~Ws8Env() {
        if (m_old) setenv("VITREO_WS8", m_old->c_str(), 1);
        else unsetenv("VITREO_WS8");
    }

private:
    std::optional<std::string> m_old;
};

const char* const kServerDlls[] = {"msvproc.dll", "colorcnv.dll", "resampledmo.dll", "msauddecmft.dll", "mp3dmod.dll"};

}  // namespace

// The Media Session exists, so mf.dll is a built-in module again, with the
// rest of the Media Foundation modules and the in-process codec / converter
// servers (recorded InprocServer32 files, mf_m7_probe).
TEST(MediaFoundationRegistration, MfDllIsAModuleWithTheMediaSession) {
    Ws8Env env(nullptr);
    for (const bool is64 : {false, true}) {
        SCOPED_TRACE(is64 ? "x64" : "x86");
        vitreo::GuestMemory memory;
        cli::RuntimeContext ctx{memory, "mf_registration.exe", "default", is64,
                                false, false, nullptr, false, std::string{},
                                {}, nullptr};
        cli::register_all_dlls(ctx, memory, is64);
        const winapi::ThunkRegistry& reg = ctx.thunk_registry;
        for (const char* dll : {"mf.dll", "mfplat.dll", "mfplay.dll", "mfreadwrite.dll", "evr.dll", "dxva2.dll",
                                "msmpeg2vdec.dll"})
            EXPECT_TRUE(reg.has_dll(dll)) << dll;
        for (const char* dll : kServerDlls) EXPECT_TRUE(reg.has_dll(dll)) << dll;
        EXPECT_TRUE(ctx.media_foundation_enabled);
    }
}

// VITREO_WS8=0: exactly the module set without it (mf.dll absent, so callers
// that need shlwapi/mf/mfplat/mfplay together leave Media Foundation alone).
TEST(MediaFoundationRegistration, KillSwitchRemovesMfDll) {
    Ws8Env env("0");
    for (const bool is64 : {false, true}) {
        SCOPED_TRACE(is64 ? "x64" : "x86");
        vitreo::GuestMemory memory;
        cli::RuntimeContext ctx{memory, "mf_registration.exe", "default", is64,
                                false, false, nullptr, false, std::string{},
                                {}, nullptr};
        cli::register_all_dlls(ctx, memory, is64);
        const winapi::ThunkRegistry& reg = ctx.thunk_registry;
        EXPECT_FALSE(reg.has_dll("mf.dll"));
        for (const char* dll : kServerDlls) EXPECT_FALSE(reg.has_dll(dll)) << dll;
        for (const char* dll : {"mfplat.dll", "mfplay.dll", "mfreadwrite.dll", "evr.dll", "dxva2.dll",
                                "msmpeg2vdec.dll"})
            EXPECT_TRUE(reg.has_dll(dll)) << dll;
        EXPECT_FALSE(ctx.media_foundation_enabled);
    }
}

TEST(MediaFoundationRegistration, OnlyZeroIsTheKillSwitch) {
    {
        Ws8Env env("1");
        EXPECT_TRUE(cli::ws8_enabled_from_environment());
    }
    {
        Ws8Env env("");
        EXPECT_TRUE(cli::ws8_enabled_from_environment());
    }
    {
        Ws8Env env("0");
        EXPECT_FALSE(cli::ws8_enabled_from_environment());
    }
}

// The gate replaced the per-process VITREO_ENABLE_MF_DLL opt-in.
TEST(MediaFoundationRegistration, NoPerProcessOptIn) {
    namespace fs = std::filesystem;
    const fs::path src = fs::path(VITREO_SOURCE_DIR) / "src";
    ASSERT_TRUE(fs::exists(src));
    for (const auto& f : fs::recursive_directory_iterator(src)) {
        if (!f.is_regular_file()) continue;
        const auto ext = f.path().extension().string();
        if (ext != ".cpp" && ext != ".hpp" && ext != ".mm" && ext != ".h") continue;
        std::ifstream in(f.path());
        std::stringstream ss;
        ss << in.rdbuf();
        EXPECT_EQ(ss.str().find("VITREO_ENABLE_MF_DLL"), std::string::npos) << f.path();
    }
}
