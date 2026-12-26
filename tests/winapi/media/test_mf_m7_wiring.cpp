// SPDX-License-Identifier: LGPL-2.1-only
//
// Production calls every staged entry point each milestone's design-doc
// section 8 "how Mx keeps the rule" left for M7, in the one assembly
// (mf_modules.cpp) and the one bring-up (mf_bring_up.cpp), and the app layer
// calls those two.
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::string read_source(const char* rel) {
    std::ifstream in(std::filesystem::path(VITREO_SOURCE_DIR) / rel);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool calls(const std::string& text, const std::string& name) { return text.find(name + "(") != std::string::npos; }

TEST(MfM7Wiring, ProductionCallsEveryStagedEntryPoint) {
    const std::string modules = read_source("src/winapi/media/mf_modules.cpp");
    const std::string inproc = read_source("src/winapi/media/mf_inproc_classes.cpp");
    const std::string bring_up = read_source("src/winapi/media/mf_bring_up.cpp");
    ASSERT_FALSE(modules.empty());
    ASSERT_FALSE(bring_up.empty());
    const std::string wired = modules + inproc + bring_up;
    for (const char* f : {"create_mfplat_core_exports", "create_mfplat_transform_exports", "create_mfplat_dxgi_exports",
                          "create_mfplat_source_exports", "create_mfreadwrite_exports", "create_mf_session_exports",
                          "create_mfplat_session_exports", "create_mfplat_inventory_exports", "create_evr_exports", "create_dxva2_exports",
                          "mf_source_class_factory", "mf_evr_dll_get_class_object", "mf_host_transform_class_factory",
                          "register_builtin_decoders", "register_builtin_converters", "seed_inbox_transforms",
                          "unseed_inbox_transforms", "seed_inbox_com_classes", "unseed_inbox_com_classes"})
        EXPECT_TRUE(calls(wired, f)) << f;
    // MFShutdown ends the platform (M2: MfPlatManager::shutdown(Marshaler&)).
    EXPECT_NE(modules.find("mgr.shutdown(m)"), std::string::npos);
    EXPECT_TRUE(calls(read_source("src/app/cli/commands/run_callbacks_media.cpp"), "bring_up_media_foundation"));
    EXPECT_TRUE(calls(read_source("src/app/cli/commands/dll_registry_ui_controls.cpp"), "create_media_foundation_modules"));
}

}  // namespace
