// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_texture_bounds.mm
/// @brief The GPU's own handling of texture accesses past a view
///        (metal_texture_bounds.hpp): the self-test runs, and its answer is
///        kept, read back and asked again when the file is damaged.

#import <Metal/Metal.h>
#include <gtest/gtest.h>

#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_texture_bounds.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <unistd.h>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

std::string contents(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void write(const std::string& path, const char* text) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

TEST(TextureBounds, AppleGpusTreatAccessesPastAViewAsD3DDoes) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const TextureBoundsReport report = test_texture_bounds(device.native_device());
    if (!report.ran) GTEST_SKIP() << report.detail;
    EXPECT_GT(report.cases, 5000u);
    if (![(__bridge id<MTLDevice>)device.native_device() supportsFamily:MTLGPUFamilyApple7]) {
        GTEST_SKIP() << "not an Apple GPU: " << report.detail;
    }
    EXPECT_TRUE(report.matches) << report.detail;
}

TEST(TextureBounds, TheAnswerIsKeptAndADamagedOneIsAskedAgain) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    void* gpu = device.native_device();
    const TextureBoundsReport report = test_texture_bounds(gpu);
    if (!report.ran) GTEST_SKIP() << report.detail;
    namespace fs = std::filesystem;
    const fs::path directory =
        fs::temp_directory_path() / ("vitreo-texture-bounds-" + std::to_string(::getpid()));
    fs::remove_all(directory);
    const std::string path = texture_bounds_answer_path(gpu, directory.string());
    const std::string right = report.matches ? "1\n" : "0\n";
    EXPECT_EQ(ask_texture_bounds(gpu, directory.string()), report.matches);
    EXPECT_EQ(contents(path), right);
    // What the file says is the answer: the GPU is not asked again.
    write(path, report.matches ? "0\n" : "1\n");
    EXPECT_EQ(ask_texture_bounds(gpu, directory.string()), !report.matches);
    for (const char* damaged : {"", "1", "2\n", "1\n\n"}) {
        write(path, damaged);
        EXPECT_EQ(ask_texture_bounds(gpu, directory.string()), report.matches) << damaged;
        EXPECT_EQ(contents(path), right) << damaged;
    }
    // Only the answer is left behind, and no folder is no reason to fail.
    EXPECT_EQ(std::distance(fs::directory_iterator(directory), fs::directory_iterator{}), 1);
    EXPECT_EQ(ask_texture_bounds(gpu, ""), report.matches);
    fs::remove_all(directory);
}

}  // namespace
